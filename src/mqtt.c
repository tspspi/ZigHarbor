#include "mqtt.h"

#include <mosquitto.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { MQTT_QUEUE = 256, MQTT_PAYLOAD = 1024, MQTT_TOPIC_SIZE = 2 * ZH_TOPIC + 32 };

struct publication {
    char topic[MQTT_TOPIC_SIZE];
    char payload[MQTT_PAYLOAD];
    int qos;
    bool retain;
    uint64_t ticket;
};

struct zh_mqtt {
    struct zh_mqtt_config config;
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    struct zh_mqtt_status status;
    struct publication queue[MQTT_QUEUE];
    size_t first, pending;
    bool paused, stop, done;
    char availability[MQTT_TOPIC_SIZE];
    struct {
        int mid;
        uint64_t ticket;
    } inflight[16];
    size_t inflight_count;
    int last_completion;
};

int zh_mqtt_global_init(void)
{
    return mosquitto_lib_init();
}

void zh_mqtt_global_cleanup(void)
{
    mosquitto_lib_cleanup();
}

static bool stopping(struct zh_mqtt *mqtt)
{
    pthread_mutex_lock(&mqtt->mutex);
    bool stop = mqtt->stop;
    pthread_mutex_unlock(&mqtt->mutex);
    return stop;
}

static void offline(struct zh_mqtt *mqtt, const char *error)
{
    pthread_mutex_lock(&mqtt->mutex);
    mqtt->status.online = false;
    mqtt->status.acknowledged = 0;
    mqtt->status.drops += (unsigned)mqtt->pending;
    mqtt->first = mqtt->pending = 0;
    snprintf(mqtt->status.error, sizeof(mqtt->status.error), "%s", error);
    pthread_mutex_unlock(&mqtt->mutex);
}

static void connected(struct mosquitto *client, void *context, int code)
{
    struct zh_mqtt *mqtt = context;
    if (code) {
        offline(mqtt, mosquitto_connack_string(code));
        return;
    }
    int result = mosquitto_publish(client, NULL, mqtt->availability, 6, "online", 1, true);
    if (result != MOSQ_ERR_SUCCESS) {
        offline(mqtt, mosquitto_strerror(result));
        mosquitto_disconnect(client);
        return;
    }
    pthread_mutex_lock(&mqtt->mutex);
    mqtt->status.online = true;
    ++mqtt->status.generation;
    mqtt->status.error[0] = 0;
    pthread_mutex_unlock(&mqtt->mutex);
}

static void disconnected(struct mosquitto *client, void *context, int code)
{
    (void)client;
    offline(context, code ? mosquitto_strerror(code) : "");
}

static void published(struct mosquitto *client, void *context, int mid)
{
    (void)client;
    struct zh_mqtt *mqtt = context;
    mqtt->last_completion = mid;
    for (size_t i = 0; i < mqtt->inflight_count; ++i) {
        if (mqtt->inflight[i].mid == mid) {
            uint64_t ticket = mqtt->inflight[i].ticket;
            mqtt->inflight[i] = mqtt->inflight[--mqtt->inflight_count];
            if (ticket) {
                pthread_mutex_lock(&mqtt->mutex);
                mqtt->status.acknowledged = ticket;
                pthread_mutex_unlock(&mqtt->mutex);
            }
            break;
        }
    }
}

static struct mosquitto *client_new(struct zh_mqtt *mqtt, int *error)
{
    struct mosquitto *client = mosquitto_new(mqtt->config.client_id, true, mqtt);
    if (!client) {
        *error = MOSQ_ERR_NOMEM;
        return NULL;
    }
    *error = mosquitto_int_option(client, MOSQ_OPT_PROTOCOL_VERSION, MQTT_PROTOCOL_V311);
    /* Bound publish work while waiting for acknowledgements. */
    if (!*error)
        *error = mosquitto_max_inflight_messages_set(client, 16);
    if (!*error)
        *error = mosquitto_will_set(client, mqtt->availability, 7, "offline", 1, true);
    if (!*error && mqtt->config.username[0])
        *error = mosquitto_username_pw_set(client, mqtt->config.username,
            mqtt->config.password[0] ? mqtt->config.password : NULL);
    if (!*error && mqtt->config.cafile[0])
        *error = mosquitto_tls_set(client, mqtt->config.cafile, NULL, NULL, NULL, NULL);
    if (*error) {
        mosquitto_destroy(client);
        return NULL;
    }
    mosquitto_connect_callback_set(client, connected);
    mosquitto_disconnect_callback_set(client, disconnected);
    mosquitto_publish_callback_set(client, published);
    return client;
}

static bool dequeue(struct zh_mqtt *mqtt, struct publication *item)
{
    pthread_mutex_lock(&mqtt->mutex);
    bool ready = mqtt->status.online && mqtt->pending && !mqtt->stop;
    if (ready) {
        *item = mqtt->queue[mqtt->first];
        mqtt->first = (mqtt->first + 1) % MQTT_QUEUE;
        --mqtt->pending;
    }
    pthread_mutex_unlock(&mqtt->mutex);
    return ready;
}

static void *network(void *context)
{
    struct zh_mqtt *mqtt = context;
    pthread_mutex_lock(&mqtt->mutex);
    while (mqtt->paused && !mqtt->stop)
        pthread_cond_wait(&mqtt->ready, &mqtt->mutex);
    pthread_mutex_unlock(&mqtt->mutex);
    unsigned retry = 5;
    while (!stopping(mqtt)) {
        int error;
        struct mosquitto *client = client_new(mqtt, &error);
        if (client) {
            /*
             * DNS/TCP connection happen on this thread. Discard the client on
             * loss so its former inflight publications cannot cross sessions.
             */
            mqtt->inflight_count = 0;
            error = mosquitto_connect(client, mqtt->config.host, mqtt->config.port, 10);
            while (!error && !stopping(mqtt)) {
                struct publication item;
                for (unsigned i = 0; i < 16 && !error && mqtt->inflight_count < 16 &&
                    dequeue(mqtt, &item); ++i) {
                    int mid = 0;
                    mqtt->last_completion = 0;
                    error = mosquitto_publish(client, &mid, item.topic,
                        (int)strlen(item.payload), item.payload, item.qos, item.retain);
                    if (!error && mid != mqtt->last_completion) {
                        size_t position = mqtt->inflight_count++;
                        mqtt->inflight[position].mid = mid;
                        mqtt->inflight[position].ticket = item.ticket;
                    }
                }
                if (!error)
                    error = mosquitto_loop(client, 100, 1);
            }
            if (stopping(mqtt) && zh_mqtt_status(mqtt).online) {
                mosquitto_publish(client, NULL, mqtt->availability, 7, "offline", 1, true);
                mosquitto_loop(client, 50, 1);
                mosquitto_disconnect(client);
            }
            mosquitto_destroy(client);
        }
        bool was_online = zh_mqtt_status(mqtt).online;
        if (error)
            offline(mqtt, mosquitto_strerror(error));
        if (was_online)
            retry = 5;
        for (unsigned i = 0; i < retry && !stopping(mqtt); ++i) {
            struct timespec delay = {0, 100000000};
            nanosleep(&delay, NULL);
        }
        if (retry < 80)
            retry *= 2;
    }
    pthread_mutex_lock(&mqtt->mutex);
    mqtt->done = true;
    mqtt->status.online = false;
    pthread_mutex_unlock(&mqtt->mutex);
    return NULL;
}

struct zh_mqtt *zh_mqtt_start(const struct zh_mqtt_config *config, bool paused)
{
    struct zh_mqtt *mqtt = calloc(1, sizeof(*mqtt));
    if (!mqtt)
        return NULL;
    mqtt->config = *config;
    mqtt->paused = paused;
    if (!mqtt->config.client_id[0])
        snprintf(mqtt->config.client_id, sizeof(mqtt->config.client_id), "zigharbor-%ld", (long)getpid());
    snprintf(mqtt->availability, sizeof(mqtt->availability), "%s/_daemon/availability",
        mqtt->config.base_topic);
    if (pthread_mutex_init(&mqtt->mutex, NULL)) {
        free(mqtt);
        return NULL;
    }
    if (pthread_cond_init(&mqtt->ready, NULL)) {
        pthread_mutex_destroy(&mqtt->mutex);
        free(mqtt);
        return NULL;
    }
    if (pthread_create(&mqtt->thread, NULL, network, mqtt)) {
        pthread_cond_destroy(&mqtt->ready);
        pthread_mutex_destroy(&mqtt->mutex);
        free(mqtt);
        return NULL;
    }
    return mqtt;
}

void zh_mqtt_resume(struct zh_mqtt *mqtt)
{
    if (!mqtt)
        return;
    pthread_mutex_lock(&mqtt->mutex);
    mqtt->paused = false;
    pthread_cond_signal(&mqtt->ready);
    pthread_mutex_unlock(&mqtt->mutex);
}

void zh_mqtt_retire(struct zh_mqtt *mqtt)
{
    if (!mqtt)
        return;
    pthread_mutex_lock(&mqtt->mutex);
    mqtt->stop = true;
    pthread_cond_signal(&mqtt->ready);
    pthread_mutex_unlock(&mqtt->mutex);
}

bool zh_mqtt_done(struct zh_mqtt *mqtt)
{
    if (!mqtt)
        return true;
    pthread_mutex_lock(&mqtt->mutex);
    bool done = mqtt->done;
    pthread_mutex_unlock(&mqtt->mutex);
    return done;
}

void zh_mqtt_free(struct zh_mqtt *mqtt)
{
    if (!mqtt)
        return;
    zh_mqtt_retire(mqtt);
    pthread_join(mqtt->thread, NULL);
    pthread_cond_destroy(&mqtt->ready);
    pthread_mutex_destroy(&mqtt->mutex);
    free(mqtt);
}

struct zh_mqtt_status zh_mqtt_status(struct zh_mqtt *mqtt)
{
    struct zh_mqtt_status status = {0};
    if (mqtt) {
        pthread_mutex_lock(&mqtt->mutex);
        status = mqtt->status;
        pthread_mutex_unlock(&mqtt->mutex);
    }
    return status;
}

static bool queue_publication(struct zh_mqtt *mqtt, const char *topic, const char *text, int qos,
    bool retain, uint64_t ticket)
{
    if (!mqtt || strlen(topic) >= MQTT_TOPIC_SIZE || strlen(text) >= MQTT_PAYLOAD)
        return false;
    pthread_mutex_lock(&mqtt->mutex);
    bool accepted = mqtt->status.online && !mqtt->stop && mqtt->pending < MQTT_QUEUE;
    if (accepted) {
        size_t pos = (mqtt->first + mqtt->pending++) % MQTT_QUEUE;
        struct publication *item = &mqtt->queue[pos];
        strcpy(item->topic, topic);
        strcpy(item->payload, text);
        item->qos = qos;
        item->retain = retain;
        item->ticket = ticket;
    } else if (mqtt->status.online) {
        ++mqtt->status.drops;
    }
    pthread_mutex_unlock(&mqtt->mutex);
    return accepted;
}

bool zh_mqtt_publish(struct zh_mqtt *mqtt, const char *topic, const char *text, int qos,
    bool retain)
{
    return queue_publication(mqtt, topic, text, qos, retain, 0);
}

bool zh_mqtt_clear_retained(struct zh_mqtt *mqtt, const char *topic, uint64_t ticket)
{
    return queue_publication(mqtt, topic, "", 1, true, ticket);
}
