#include "backup.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static volatile sig_atomic_t reload_requested;
static volatile sig_atomic_t stop_requested;

static void signal_handler(int signal_number)
{
    if (signal_number == SIGHUP)
        reload_requested = 1;
    else
        stop_requested = 1;
}

static int install_signals(void)
{
    struct sigaction action = {0};
    action.sa_handler = signal_handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGHUP, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
        sigaction(SIGINT, &action, NULL))
        return 0;
    action.sa_handler = SIG_IGN;
    return !sigaction(SIGPIPE, &action, NULL);
}

static uint64_t milliseconds(clockid_t clock)
{
    struct timespec time;
    if (clock_gettime(clock, &time))
        return 0;
    return (uint64_t)time.tv_sec * 1000 + (uint64_t)time.tv_nsec / 1000000;
}

static struct zh_http_server *listen_tcp(struct zh_app *app, const struct zh_config *cfg)
{
    return zh_http_listen(cfg->http.address, (unsigned)cfg->http.port, NULL, 0,
        zh_app_dispatch, app);
}

static struct zh_http_server *listen_local(struct zh_app *app, const struct zh_config *cfg)
{
    return zh_http_listen(NULL, 0, cfg->http.unix_socket, cfg->http.socket_mode,
        zh_app_dispatch, app);
}

static int reload(struct zh_app *app)
{
    struct zh_config candidate;
    char *error = app->reload_error;
    size_t size = sizeof(app->reload_error);
    if (!zh_config_read(app->config_path, &candidate, error, size))
        return 0;
    if (strcmp(candidate.state_dir, app->config.state_dir) ||
        candidate.serial.simulated != app->config.serial.simulated) {
        snprintf(error, size, "state directory and radio mode require a restart");
        return 0;
    }
    bool tcp_changed = candidate.http.port != app->config.http.port ||
        strcmp(candidate.http.address, app->config.http.address);
    bool unix_changed = strcmp(candidate.http.unix_socket, app->config.http.unix_socket);
    bool mqtt_changed = memcmp(&candidate.mqtt, &app->config.mqtt, sizeof(candidate.mqtt)) != 0;
    bool radio_changed = memcmp(&candidate.serial, &app->config.serial, sizeof(candidate.serial)) != 0;
    struct zh_http_server *tcp = NULL, *local = NULL;
    struct zh_mqtt *mqtt = NULL;
    size_t before_cleanup = app->cleanup_count;
    bool changed_mode = false;
    if (mqtt_changed && app->retired) {
        snprintf(error, size, "previous MQTT connection is still stopping");
        return 0;
    }
    if (tcp_changed && candidate.http.port && !(tcp = listen_tcp(app, &candidate))) {
        snprintf(error, size, "cannot replace TCP listener: %s", strerror(errno));
        goto fail;
    }
    if (unix_changed && candidate.http.unix_socket[0] && !(local = listen_local(app, &candidate))) {
        snprintf(error, size, "cannot replace Unix listener: %s", strerror(errno));
        goto fail;
    }
    if (!unix_changed && app->local && candidate.http.socket_mode != app->config.http.socket_mode) {
        if (zh_http_socket_mode(app->local, candidate.http.socket_mode)) {
            snprintf(error, size, "cannot change Unix socket mode: %s", strerror(errno));
            goto fail;
        }
        changed_mode = true;
    }
    if (mqtt_changed) {
        bool moved = strcmp(candidate.mqtt.host, app->config.mqtt.host) ||
            candidate.mqtt.port != app->config.mqtt.port ||
            strcmp(candidate.mqtt.base_topic, app->config.mqtt.base_topic);
        for (size_t i = 0; i < app->registry.count; ++i) {
            const struct zh_node *node = &app->registry.nodes[i];
            if ((moved || (node->retain_state < 0 && !candidate.mqtt.retain_state)) &&
                !zh_app_queue_cleanup(app, &app->config.mqtt, node)) {
                snprintf(error, size, "MQTT retained cleanup queue is full");
                goto fail;
            }
        }
        if (app->cleanup_dirty && !zh_app_save_cleanup(app)) {
            snprintf(error, size, "cannot persist MQTT retained cleanup");
            goto fail;
        }
        if (candidate.mqtt.host[0] && !(mqtt = zh_mqtt_start(&candidate.mqtt, app->mqtt != NULL))) {
            snprintf(error, size, "cannot start MQTT adapter");
            goto fail;
        }
    }

    if (tcp_changed) {
        zh_http_stop(app->tcp);
        app->tcp = tcp;
    }
    if (unix_changed) {
        zh_http_stop(app->local);
        app->local = local;
    }
    if (mqtt_changed) {
        zh_mqtt_retire(app->mqtt);
        app->retired = app->mqtt;
        app->mqtt = mqtt;
        app->mqtt_generation = 0;
        for (size_t i = 0; i < app->registry.count; ++i)
            app->registry.nodes[i].publish = true;
    }
    if (radio_changed) {
        zh_radio_close(&app->radio);
        zh_radio_init(&app->radio, &candidate.serial, &app->registry, zh_app_observe, app);
    }
    app->config = candidate;
    ++app->reload_generation;
    error[0] = 0;
    return 1;

fail:
    if (changed_mode)
        zh_http_socket_mode(app->local, app->config.http.socket_mode);
    if (app->cleanup_count != before_cleanup) {
        app->cleanup_count = before_cleanup;
        app->cleanup_dirty = true;
        zh_app_save_cleanup(app);
    }
    zh_http_stop(tcp);
    zh_http_stop(local);
    return 0;
}

static int run(struct zh_app *app)
{
    while (!stop_requested) {
        if (app->retired && zh_mqtt_done(app->retired)) {
            zh_mqtt_free(app->retired);
            app->retired = NULL;
            zh_mqtt_resume(app->mqtt);
        }
        if (reload_requested && !app->restore_pending) {
            reload_requested = 0;
            if (!reload(app))
                fprintf(stderr, "SIGHUP rejected: %s\n", app->reload_error);
        }
        uint64_t now = milliseconds(CLOCK_MONOTONIC);
        app->wall_ms = (int64_t)milliseconds(CLOCK_REALTIME);
        if (!app->restore_pending)
            zh_radio_tick(&app->radio, now, app->wall_ms);
        zh_http_run(app->tcp);
        zh_http_run(app->local);
        zh_backup_tick(app, now);
        if (app->restore_pending) {
            struct timespec wait = {0, 10000000};
            nanosleep(&wait, NULL);
            continue;
        }
        if (now >= app->next_publish) {
            zh_app_mqtt_tick(app);
            app->next_publish = now + 100;
        }
        if (now >= app->next_flush) {
            zh_registry_flush(&app->registry);
            if (app->cleanup_dirty && !zh_app_save_cleanup(app))
                app->registry.storage_error = true;
            app->next_flush = now + 500;
        }
        struct timespec wait = {0, 10000000};
        nanosleep(&wait, NULL);
    }
    if (app->restore_pending)
        return 0; /* The durable journal will be retried on the next launch. */
    zh_registry_flush(&app->registry);
    if (app->cleanup_dirty && !zh_app_save_cleanup(app))
        app->registry.storage_error = true;
    return app->registry.storage_error ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc != 3 || strcmp(argv[1], "-c")) {
        fprintf(stderr, "usage: zigharbord -c CONFIG.json\n");
        return 2;
    }
    struct zh_app *app = calloc(1, sizeof(*app));
    if (!app)
        return 1;
    app->config_path = argv[2];
    int result = 1;
    if (!zh_config_read(app->config_path, &app->config,
            app->reload_error, sizeof(app->reload_error))) {
        fprintf(stderr, "%s\n", app->reload_error);
        goto finished;
    }
    if (!install_signals() || zh_mqtt_global_init()) {
        fprintf(stderr, "initialization failed\n");
        goto finished;
    }
    if (zh_registry_open(&app->registry, app->config.state_dir)) {
        fprintf(stderr, "cannot open node store: %s\n", strerror(errno));
        goto mqtt_cleanup;
    }
    zh_app_load_cleanup(app);
    zh_backup_resume(app);
    zh_radio_init(&app->radio, &app->config.serial, &app->registry, zh_app_observe, app);
    if ((app->config.http.port && !(app->tcp = listen_tcp(app, &app->config))) ||
        (app->config.http.unix_socket[0] && !(app->local = listen_local(app, &app->config)))) {
        fprintf(stderr, "cannot start HTTP listener: %s\n", strerror(errno));
    } else if (app->config.mqtt.host[0] && !(app->mqtt = zh_mqtt_start(&app->config.mqtt, false))) {
        fprintf(stderr, "cannot start MQTT adapter\n");
    } else {
        result = run(app);
    }
    zh_http_stop(app->tcp);
    zh_http_stop(app->local);
    zh_radio_close(&app->radio);
    zh_mqtt_free(app->mqtt);
    zh_mqtt_free(app->retired);
    zh_registry_close(&app->registry);
mqtt_cleanup:
    zh_mqtt_global_cleanup();
finished:
    free(app);
    return result;
}
