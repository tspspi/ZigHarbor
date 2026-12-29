#include "backup.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define ARRAY_COUNT(a) (sizeof(a) / sizeof(*(a)))

static int make_topic(char *out, size_t size, const struct zh_mqtt_config *mqtt,
    const struct zh_node *node, const char *suffix)
{
    int n = snprintf(out, size, "%s/%s/%s", mqtt->base_topic, node->topic, suffix);
    return n >= 0 && (size_t)n < size;
}

static int retained(const struct zh_mqtt_config *config, const struct zh_node *node)
{
    return node->retain_state < 0 ? config->retain_state : node->retain_state;
}

void zh_app_load_cleanup(struct zh_app *app)
{
    cJSON *root = zh_json_read_at(app->registry.root, "mqtt-cleanup.json");
    const cJSON *entry;
    cJSON_ArrayForEach(entry, root) {
        size_t i = app->cleanup_count;
        int port = 0;
        if (i == ARRAY_COUNT(app->retained_cleanup))
            break;
        if (cJSON_IsObject(entry) && zh_json_string(entry, "host",
                app->retained_cleanup[i].host, sizeof(app->retained_cleanup[i].host)) &&
            zh_json_string(entry, "topic", app->retained_cleanup[i].topic,
                sizeof(app->retained_cleanup[i].topic)) &&
            zh_json_int(entry, "port", &port, 1, 65535) && port &&
            app->retained_cleanup[i].host[0] && zh_topic_path(app->retained_cleanup[i].topic)) {
            app->retained_cleanup[i].port = (unsigned)port;
            ++app->cleanup_count;
        }
    }
    cJSON_Delete(root);
}

int zh_app_save_cleanup(struct zh_app *app)
{
    cJSON *root = cJSON_CreateArray();
    if (!root)
        return 0;
    for (size_t i = 0; i < app->cleanup_count; ++i) {
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddStringToObject(item, "host", app->retained_cleanup[i].host) ||
            !cJSON_AddStringToObject(item, "topic", app->retained_cleanup[i].topic) ||
            !cJSON_AddNumberToObject(item, "port", app->retained_cleanup[i].port) ||
            !cJSON_AddItemToArray(root, item)) {
            cJSON_Delete(item);
            cJSON_Delete(root);
            return 0;
        }
    }
    int ok = !zh_json_write_at(app->registry.root, "mqtt-cleanup.json", root);
    cJSON_Delete(root);
    app->cleanup_dirty = !ok;
    return ok;
}

int zh_app_queue_cleanup(struct zh_app *app, const struct zh_mqtt_config *cfg,
    const struct zh_node *old)
{
    if (!cfg->host[0] || old->admission != ZH_ACCEPTED || !retained(cfg, old) ||
        (!old->has_state && !old->battery_observed_ms))
        return 1;
    char topic[sizeof(app->retained_cleanup[0].topic)];
    if (!make_topic(topic, sizeof(topic), cfg, old, "state"))
        return 0;
    for (size_t i = 0; i < app->cleanup_count; ++i)
        if (!strcmp(topic, app->retained_cleanup[i].topic) &&
            !strcmp(cfg->host, app->retained_cleanup[i].host) &&
            (unsigned)cfg->port == app->retained_cleanup[i].port)
            return 1;
    if (app->cleanup_count == ARRAY_COUNT(app->retained_cleanup))
        return 0;
    size_t i = app->cleanup_count++;
    strcpy(app->retained_cleanup[i].topic, topic);
    strcpy(app->retained_cleanup[i].host, cfg->host);
    app->retained_cleanup[i].port = (unsigned)cfg->port;
    app->cleanup_dirty = true;
    return 1;
}

static void publish_low_battery(struct zh_app *app, const struct zh_node *node)
{
    cJSON *message = zh_state_json(node, app->wall_ms);
    char *payload = NULL;
    if (message && cJSON_AddStringToObject(message, "event", "low_battery") &&
        cJSON_AddStringToObject(message, "ieee", node->ieee) &&
        cJSON_AddStringToObject(message, "device_topic", node->topic) &&
        cJSON_AddNumberToObject(message, "event_ms", (double)app->wall_ms))
        payload = cJSON_PrintUnformatted(message);
    if (payload) {
        char device[2 * ZH_TOPIC + 32], global[ZH_TOPIC + sizeof("/_daemon/low-battery")];
        if (make_topic(device, sizeof(device), &app->config.mqtt, node, "low-battery"))
            zh_mqtt_publish(app->mqtt, device, payload, 0, false);
        snprintf(global, sizeof(global), "%s/_daemon/low-battery", app->config.mqtt.base_topic);
        zh_mqtt_publish(app->mqtt, global, payload, 0, false);
    }
    cJSON_free(payload);
    cJSON_Delete(message);
}

void zh_app_observe(void *context, struct zh_node *node, bool changed, bool low_warning)
{
    struct zh_app *app = context;
    if (!changed || node->admission != ZH_ACCEPTED || !zh_mqtt_status(app->mqtt).online)
        return;
    if (low_warning)
        publish_low_battery(app, node);
    char topic[2 * ZH_TOPIC + 32];
    cJSON *state = zh_state_json(node, app->wall_ms);
    char *payload = state ? cJSON_PrintUnformatted(state) : NULL;
    if (payload && make_topic(topic, sizeof(topic), &app->config.mqtt, node, "event"))
        zh_mqtt_publish(app->mqtt, topic, payload, 0, false);
    cJSON_free(payload);
    cJSON_Delete(state);
}

void zh_app_mqtt_tick(struct zh_app *app)
{
    struct zh_mqtt_status status = zh_mqtt_status(app->mqtt);
    if (!status.online)
        return;
    if (status.generation != app->mqtt_generation) {
        app->mqtt_generation = status.generation;
        app->cleanup_ticket = 0;
        for (size_t i = 0; i < app->registry.count; ++i)
            app->registry.nodes[i].publish = true;
    }
    if (app->cleanup_ticket) {
        if (status.acknowledged != app->cleanup_ticket)
            return;
        size_t i = app->cleanup_pending;
        memmove(&app->retained_cleanup[i], &app->retained_cleanup[i + 1],
            (--app->cleanup_count - i) * sizeof(app->retained_cleanup[i]));
        app->cleanup_ticket = 0;
        app->cleanup_dirty = true;
    }
    for (size_t i = 0; i < app->cleanup_count; ++i) {
        if (strcmp(app->retained_cleanup[i].host, app->config.mqtt.host) ||
            app->retained_cleanup[i].port != (unsigned)app->config.mqtt.port)
            continue;
        uint64_t ticket = ++app->next_ticket;
        if (zh_mqtt_clear_retained(app->mqtt, app->retained_cleanup[i].topic, ticket)) {
            app->cleanup_ticket = ticket;
            app->cleanup_pending = i;
        }
        return;
    }
    for (size_t i = 0; i < app->registry.count; ++i) {
        struct zh_node *node = &app->registry.nodes[i];
        if (node->admission != ZH_ACCEPTED || (!node->has_state && !node->battery_observed_ms) ||
            !node->publish)
            continue;
        char topic[2 * ZH_TOPIC + 32];
        cJSON *state = zh_state_json(node, app->wall_ms);
        char *payload = state ? cJSON_PrintUnformatted(state) : NULL;
        bool sent = payload && make_topic(topic, sizeof(topic), &app->config.mqtt, node, "state") &&
            zh_mqtt_publish(app->mqtt, topic, payload, 1, retained(&app->config.mqtt, node));
        cJSON_free(payload);
        cJSON_Delete(state);
        if (!sent)
            break;
        node->publish = false;
    }
}

static void json_reply(struct zh_http_response *reply, unsigned status, cJSON *value)
{
    char *text = value ? cJSON_PrintUnformatted(value) : NULL;
    cJSON_Delete(value);
    if (!text) {
        zh_http_text(reply, 500, "{\"error\":\"response allocation failed\"}");
        return;
    }
    reply->status = status;
    reply->content_type = "application/json";
    reply->body = text;
    reply->size = strlen(text);
}

static cJSON *join_json(const struct zh_app *app)
{
    cJSON *result = cJSON_CreateObject();
    int64_t remaining = app->radio.join_until > app->radio.now ?
        (int64_t)(app->radio.join_until - app->radio.now) : 0;
    if (!result || !cJSON_AddStringToObject(result, "state", zh_join_status(&app->radio)) ||
        !cJSON_AddNumberToObject(result, "remaining_ms", (double)remaining) ||
        (remaining && !cJSON_AddNumberToObject(result, "closes_at_ms",
            (double)app->radio.join_closes_at_ms))) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

static cJSON *status_json(const struct zh_app *app)
{
    struct zh_mqtt_status mqtt = zh_mqtt_status(app->mqtt);
    cJSON *result = cJSON_CreateObject();
    cJSON *join = join_json(app);
    if (!result || !join ||
        !cJSON_AddStringToObject(result, "radio", zh_radio_status(&app->radio)) ||
        !cJSON_AddStringToObject(result, "radio_error", app->radio.error) ||
        !cJSON_AddStringToObject(result, "mqtt", !app->mqtt ? "disabled" :
            mqtt.online ? "online" : "disconnected") ||
        !cJSON_AddStringToObject(result, "mqtt_error", mqtt.error) ||
        !cJSON_AddStringToObject(result, "firmware", app->radio.version) ||
        !cJSON_AddNumberToObject(result, "firmware_product", app->radio.firmware_product) ||
        !cJSON_AddNumberToObject(result, "firmware_build", app->radio.firmware_build) ||
        !cJSON_AddBoolToObject(result, "restore_pending", app->restore_pending) ||
        !cJSON_AddStringToObject(result, "restore_error", app->restore_error) ||
        !cJSON_AddStringToObject(result, "coordinator", app->radio.ieee) ||
        !cJSON_AddStringToObject(result, "extended_pan", app->radio.extended_pan) ||
        !cJSON_AddNumberToObject(result, "pan", app->radio.pan_id) ||
        !cJSON_AddNumberToObject(result, "channel", app->radio.channel) ||
        !cJSON_AddBoolToObject(result, "simulated", app->config.serial.simulated) ||
        !cJSON_AddNumberToObject(result, "nodes", (double)app->registry.count) ||
        !cJSON_AddBoolToObject(result, "device_admission", true) ||
        !cJSON_AddBoolToObject(result, "device_pair_again", true) ||
        !cJSON_AddNumberToObject(result, "invalid_node_files", (double)app->registry.invalid) ||
        !cJSON_AddBoolToObject(result, "storage_error", app->registry.storage_error) ||
        !cJSON_AddStringToObject(result, "reload_error", app->reload_error) ||
        !cJSON_AddNumberToObject(result, "reload_generation", (double)app->reload_generation) ||
        !cJSON_AddItemToObject(result, "joining", join)) {
        cJSON_Delete(join);
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

static cJSON *inventory(const struct zh_app *app)
{
    cJSON *result = cJSON_CreateArray();
    if (!result)
        return NULL;
    for (size_t i = 0; i < app->registry.count; ++i) {
        cJSON *node = zh_node_json(&app->registry.nodes[i], app->wall_ms);
        if (!node || !cJSON_AddItemToArray(result, node)) {
            cJSON_Delete(node);
            cJSON_Delete(result);
            return NULL;
        }
    }
    return result;
}

static cJSON *configuration(const struct zh_app *app)
{
    const struct zh_config *cfg = &app->config;
    cJSON *root = cJSON_CreateObject();
    cJSON *serial = cJSON_AddObjectToObject(root, "serial");
    cJSON *mqtt = cJSON_AddObjectToObject(root, "mqtt");
    cJSON *http = cJSON_AddObjectToObject(root, "http");
    if (!serial || !mqtt || !http ||
        !cJSON_AddStringToObject(root, "state_dir", cfg->state_dir) ||
        !cJSON_AddStringToObject(serial, "mode", cfg->serial.simulated ? "simulated" : "serial") ||
        !cJSON_AddStringToObject(serial, "path", cfg->serial.path) ||
        !cJSON_AddStringToObject(serial, "usb_serial", cfg->serial.usb_serial) ||
        !cJSON_AddNumberToObject(serial, "baud", cfg->serial.baud) ||
        !cJSON_AddStringToObject(mqtt, "host", cfg->mqtt.host) ||
        !cJSON_AddNumberToObject(mqtt, "port", cfg->mqtt.port) ||
        !cJSON_AddStringToObject(mqtt, "base_topic", cfg->mqtt.base_topic) ||
        !cJSON_AddBoolToObject(mqtt, "retain_state", cfg->mqtt.retain_state) ||
        !cJSON_AddStringToObject(http, "address", cfg->http.address) ||
        !cJSON_AddNumberToObject(http, "port", cfg->http.port) ||
        !cJSON_AddStringToObject(http, "unix_socket", cfg->http.unix_socket) ||
        !cJSON_AddBoolToObject(http, "mcp_enabled", cfg->http.mcp_enabled)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static unsigned update_node(struct zh_app *app, struct zh_node *node, const cJSON *patch)
{
    if (zh_node_blocked(node))
        return 409;
    static const char *const keys[] = {"ieee", "label", "location", "device_topic", "retain_state", NULL};
    struct zh_node next = *node;
    if (!zh_json_keys(patch, keys) ||
        !zh_json_string(patch, "label", next.label, sizeof(next.label)) ||
        !zh_json_string(patch, "location", next.location, sizeof(next.location)) ||
        !zh_json_string(patch, "device_topic", next.topic, sizeof(next.topic)) ||
        !zh_json_int(patch, "retain_state", &next.retain_state, -1, 1) ||
        !zh_node_topic_available(&app->registry, node, next.topic))
        return 400;
    const cJSON *ieee = zh_field(patch, "ieee");
    if (ieee && (!cJSON_IsString(ieee) || strcmp(ieee->valuestring, node->ieee)))
        return 400;
    if ((strcmp(node->topic, next.topic) ||
        (retained(&app->config.mqtt, node) && !retained(&app->config.mqtt, &next))) &&
        (!zh_app_queue_cleanup(app, &app->config.mqtt, node) ||
        (app->cleanup_dirty && !zh_app_save_cleanup(app))))
        return 503;
    if (zh_node_save(&app->registry, &next))
        return 503;
    next.dirty = false;
    next.publish = true;
    *node = next;
    return 200;
}

static unsigned update_admission(struct zh_app *app, struct zh_node *node, const cJSON *body)
{
    static const char *const keys[] = {"action", "confirm", NULL};
    char action[12] = "", confirm[12] = "";
    if (!zh_json_keys(body, keys) || !zh_json_string(body, "action", action, sizeof(action)) ||
        !zh_json_string(body, "confirm", confirm, sizeof(confirm)))
        return 400;

    struct zh_node next = *node;
    enum zh_admission required = ZH_PENDING;
    if (!strcmp(action, "accept") && !confirm[0]) {
        next.admission = ZH_ACCEPTED;
    } else if (!strcmp(action, "reject") && !strcmp(confirm, "REJECT")) {
        next.admission = ZH_REJECTED;
    } else if (!strcmp(action, "remove") && !strcmp(confirm, "REMOVE")) {
        next.admission = ZH_REMOVED;
        required = ZH_ACCEPTED;
    } else if (!strcmp(action, "pair_again") && !confirm[0]) {
        if (!zh_node_blocked(node))
            return 409;
        required = node->admission;
        next.admission = ZH_PAIR_AGAIN;
        next.joined = next.leave_confirmed = next.has_state = false;
        next.interview = ZH_DISCOVERED;
        next.profile = ZH_UNKNOWN;
        next.observed_ms = next.battery_observed_ms = 0;
        next.battery_half_percent = next.battery_decivolts = -1;
        next.low_battery = next.power_low_battery = next.tamper = false;
    } else {
        return 400;
    }
    if (node->admission != required)
        return 409;

    if (next.admission == ZH_REMOVED &&
        (!zh_app_queue_cleanup(app, &app->config.mqtt, node) ||
        (app->cleanup_dirty && !zh_app_save_cleanup(app))))
        return 503;
    next.publish = next.admission == ZH_ACCEPTED;
    next.leave_after = 0;
    if (zh_node_save(&app->registry, &next)) {
        /* Restore the live retained snapshot if its cleanup was queued. */
        node->publish = true;
        return 503;
    }
    next.dirty = false;
    *node = next;
    if (next.admission == ZH_PAIR_AGAIN && app->radio.leave_node == node)
        app->radio.leave_node = NULL;
    if (next.admission == ZH_ACCEPTED && node->publish && zh_node_low_battery(node) &&
        zh_mqtt_status(app->mqtt).online)
        publish_low_battery(app, node);
    return 200;
}

static unsigned set_default_retention(struct zh_app *app, const cJSON *args)
{
    static const char *const keys[] = {"mqtt_retain_state", NULL};
    const cJSON *retain = zh_field(args, "mqtt_retain_state");
    if (!zh_json_keys(args, keys) || !cJSON_IsBool(retain))
        return 400;

    unsigned status = 503;
    size_t before_cleanup = app->cleanup_count;
    int enabled = cJSON_IsTrue(retain);
    if (!enabled && app->config.mqtt.retain_state) {
        for (size_t i = 0; i < app->registry.count; ++i) {
            const struct zh_node *node = &app->registry.nodes[i];
            if (node->retain_state < 0 && !zh_app_queue_cleanup(app, &app->config.mqtt, node))
                goto rollback;
        }
        if (app->cleanup_dirty && !zh_app_save_cleanup(app))
            goto rollback;
    }
    if (!zh_config_write_mqtt_prefs(app->config_path, NULL, enabled))
        goto rollback;
    app->config.mqtt.retain_state = enabled;
    for (size_t i = 0; i < app->registry.count; ++i)
        if (app->registry.nodes[i].retain_state < 0)
            app->registry.nodes[i].publish = true;
    status = 200;
    return status;

rollback:
    if (app->cleanup_count != before_cleanup) {
        app->cleanup_count = before_cleanup;
        app->cleanup_dirty = true;
        zh_app_save_cleanup(app);
    }
    return status;
}

static bool media_json(const char *type)
{
    return type && !strncasecmp(type, "application/json", 16) &&
        (!type[16] || type[16] == ';');
}

static bool equal_host(const char *actual, const char *expected)
{
    size_t n = strlen(expected);
    if (!n || strncasecmp(actual, expected, n))
        return false;
    if (!actual[n])
        return true;
    return actual[n] == ':' && actual[n + 1] &&
        strspn(actual + n + 1, "0123456789") == strlen(actual + n + 1);
}

static bool valid_host(const struct zh_app *app, const struct zh_http_request *request)
{
    const char *host = request->host;
    if (!host || !*host || strlen(host) >= 256)
        return false;
    if (equal_host(host, app->config.http.allowed_host))
        return true;
    if (request->unix_listener)
        return equal_host(host, "localhost");
    const char *address = app->config.http.address;
    if (strchr(address, ':')) {
        char bracketed[68];
        snprintf(bracketed, sizeof(bracketed), "[%s]", address);
        return equal_host(host, bracketed) ||
            (!strcmp(address, "::1") && equal_host(host, "localhost"));
    }
    return equal_host(host, address) || (!strcmp(address, "127.0.0.1") &&
        equal_host(host, "localhost"));
}

static bool valid_origin(const struct zh_http_request *request)
{
    if (!request->origin)
        return true;
    if (!strncmp(request->origin, "http://", 7))
        return !strcasecmp(request->origin + 7, request->host);
    if (!strncmp(request->origin, "https://", 8))
        return !strcasecmp(request->origin + 8, request->host);
    return false;
}

static void serve_asset(const struct zh_app *app, const char *file, const char *content,
    struct zh_http_response *reply)
{
    char path[ZH_PATH + 32];
    snprintf(path, sizeof(path), "%s/%s", app->config.web_dir, file);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 ||
        st.st_size > 65536) {
        if (fd >= 0)
            close(fd);
        zh_http_text(reply, 404, "{\"error\":\"UI asset unavailable\"}");
        return;
    }
    size_t size = (size_t)st.st_size;
    char *body = malloc(size);
    size_t used = 0;
    while (body && used < size) {
        ssize_t n = read(fd, body + used, size - used);
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    close(fd);
    if (!body || used != size) {
        free(body);
        zh_http_text(reply, 500, "{\"error\":\"cannot read UI asset\"}");
        return;
    }
    reply->status = 200;
    reply->content_type = content;
    reply->body = body;
    reply->size = size;
}

enum tool_action {
    TOOL_CONFIG, TOOL_CONFIG_SET, TOOL_UPDATE, TOOL_STATUS, TOOL_NODES, TOOL_NODE, TOOL_JOIN_OPEN,
    TOOL_JOIN_CLOSE, TOOL_TRACE, TOOL_SET_TRACE
};

struct tool {
    const char *name, *description, *schema;
    unsigned permissions;
    enum tool_action action;
};

#define EMPTY_SCHEMA "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}"
#define NODE_SCHEMA "{\"type\":\"object\",\"properties\":{\"ieee\":{\"type\":\"string\"}},\"required\":[\"ieee\"],\"additionalProperties\":false}"

static const struct tool tools[] = {
    {"config_get", "Read non-secret daemon configuration", EMPTY_SCHEMA, ZH_CONFIG_READ, TOOL_CONFIG},
    {"config_set", "Change the daemon's default MQTT state retention",
        "{\"type\":\"object\",\"properties\":{\"mqtt_retain_state\":{\"type\":\"boolean\"}},"
        "\"required\":[\"mqtt_retain_state\"],\"additionalProperties\":false}",
        ZH_CONFIG_WRITE, TOOL_CONFIG_SET},
    {"node_configure", "Change a device label, location, MQTT prefix or retention",
        "{\"type\":\"object\",\"properties\":{\"ieee\":{\"type\":\"string\"},"
        "\"label\":{\"type\":\"string\"},\"location\":{\"type\":\"string\"},"
        "\"device_topic\":{\"type\":\"string\"},\"retain_state\":{\"type\":\"integer\",\"minimum\":-1,\"maximum\":1}},"
        "\"required\":[\"ieee\"],\"additionalProperties\":false}", ZH_CONFIG_WRITE, TOOL_UPDATE},
    {"status", "Read network, radio, broker and provisioning status", EMPTY_SCHEMA, ZH_DEVICE_READ, TOOL_STATUS},
    {"nodes_list", "List devices and their last state", EMPTY_SCHEMA, ZH_DEVICE_READ, TOOL_NODES},
    {"node_get", "Read one device", NODE_SCHEMA, ZH_DEVICE_READ, TOOL_NODE},
    {"join_open", "Open the 60-second commissioning window", EMPTY_SCHEMA, ZH_DEVICE_WRITE, TOOL_JOIN_OPEN},
    {"join_close", "Close the commissioning window", EMPTY_SCHEMA, ZH_DEVICE_WRITE, TOOL_JOIN_CLOSE},
    {"node_trace", "Read a device's bounded application message trace", NODE_SCHEMA, ZH_DEVICE_READ, TOOL_TRACE},
    {"node_trace_set", "Enable or disable device message tracing",
        "{\"type\":\"object\",\"properties\":{\"ieee\":{\"type\":\"string\"},"
        "\"enabled\":{\"type\":\"boolean\"}},\"required\":[\"ieee\",\"enabled\"],"
        "\"additionalProperties\":false}", ZH_DEVICE_WRITE, TOOL_SET_TRACE}
};

static cJSON *ack(void)
{
    cJSON *result = cJSON_CreateObject();
    if (!result || !cJSON_AddBoolToObject(result, "accepted", 1)) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

static cJSON *mcp_tools(unsigned grants)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(result, "tools");
    if (!list) {
        cJSON_Delete(result);
        return NULL;
    }
    for (size_t i = 0; i < ARRAY_COUNT(tools); ++i) {
        const struct tool *tool = &tools[i];
        if ((grants & tool->permissions) != tool->permissions)
            continue;
        cJSON *item = cJSON_CreateObject();
        cJSON *schema = zh_json_parse(tool->schema, strlen(tool->schema));
        if (!item || !schema || !cJSON_AddStringToObject(item, "name", tool->name) ||
            !cJSON_AddStringToObject(item, "description", tool->description) ||
            !cJSON_AddItemToObject(item, "inputSchema", schema)) {
            cJSON_Delete(schema);
            cJSON_Delete(item);
            cJSON_Delete(result);
            return NULL;
        }
        if (!cJSON_AddItemToArray(list, item)) {
            cJSON_Delete(item);
            cJSON_Delete(result);
            return NULL;
        }
    }
    return result;
}

static cJSON *mcp_result(cJSON *details, const char *error)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(result, "content");
    cJSON *item = cJSON_CreateObject();
    char *text = details ? cJSON_PrintUnformatted(details) : NULL;
    if (!list || !item || (!error && !text) ||
        !cJSON_AddStringToObject(item, "type", "text") ||
        !cJSON_AddStringToObject(item, "text", error ? error : text) ||
        !cJSON_AddItemToArray(list, item)) {
        cJSON_free(text);
        cJSON_Delete(item);
        cJSON_Delete(details);
        cJSON_Delete(result);
        return NULL;
    }
    cJSON_free(text);
    if (details) {
        if (!cJSON_AddItemToObject(result, "structuredContent", details)) {
            cJSON_Delete(details);
            cJSON_Delete(result);
            return NULL;
        }
    } else if (!cJSON_AddBoolToObject(result, "isError", 1)) {
        cJSON_Delete(result);
        return NULL;
    }
    return result;
}

static cJSON *mcp_call(struct zh_app *app, const struct tool *tool, const cJSON *arguments)
{
    if (app->restore_pending && (tool->permissions & (ZH_CONFIG_WRITE | ZH_DEVICE_WRITE)))
        return mcp_result(NULL, "configuration restore is pending");
    static const char *const no_keys[] = {NULL};
    static const char *const lookup_keys[] = {"ieee", NULL};
    static const char *const trace_keys[] = {"ieee", "enabled", NULL};
    struct zh_node *node = NULL;
    cJSON *value = NULL;
    if (tool->action == TOOL_UPDATE || tool->action == TOOL_NODE ||
        tool->action == TOOL_TRACE || tool->action == TOOL_SET_TRACE) {
        const cJSON *ieee = zh_field(arguments, "ieee");
        if (!cJSON_IsString(ieee) || !zh_ieee_string(ieee->valuestring))
            return mcp_result(NULL, "A hexadecimal IEEE address is required");
        node = zh_node_find(&app->registry, ieee->valuestring);
        if (!node)
            return mcp_result(NULL, "Unknown device");
        if (tool->action != TOOL_UPDATE && !zh_json_keys(arguments,
                tool->action == TOOL_SET_TRACE ? trace_keys : lookup_keys))
            return mcp_result(NULL, "Invalid tool arguments");
    } else if (tool->action != TOOL_CONFIG_SET && arguments && !zh_json_keys(arguments, no_keys)) {
        return mcp_result(NULL, "Invalid tool arguments");
    }
    switch (tool->action) {
    case TOOL_CONFIG: value = configuration(app); break;
    case TOOL_CONFIG_SET: {
        unsigned result = set_default_retention(app, arguments);
        if (result != 200)
            return mcp_result(NULL, result == 400 ? "Invalid daemon settings" :
                "Configuration storage unavailable");
        value = ack();
        break;
    }
    case TOOL_STATUS: value = status_json(app); break;
    case TOOL_NODES: {
        value = cJSON_CreateObject();
        cJSON *list = inventory(app);
        if (!value || !list || !cJSON_AddItemToObject(value, "nodes", list)) {
            cJSON_Delete(list);
            cJSON_Delete(value);
            value = NULL;
        }
        break;
    }
    case TOOL_NODE: value = zh_node_json(node, app->wall_ms); break;
    case TOOL_UPDATE: {
        unsigned result = update_node(app, node, arguments);
        if (result != 200)
            return mcp_result(NULL, result == 400 ? "Invalid node settings" : "State storage unavailable");
        value = ack();
        break;
    }
    case TOOL_JOIN_OPEN:
    case TOOL_JOIN_CLOSE:
        if (!zh_radio_join(&app->radio, tool->action == TOOL_JOIN_OPEN ? 60 : 0))
            return mcp_result(NULL, "Commissioning unavailable or already changing");
        value = ack();
        break;
    case TOOL_TRACE: value = zh_trace_json(node); break;
    case TOOL_SET_TRACE: {
        const cJSON *enabled = zh_field(arguments, "enabled");
        if (!cJSON_IsBool(enabled))
            return mcp_result(NULL, "Enabled must be a boolean");
        node->trace_enabled = cJSON_IsTrue(enabled);
        value = ack();
        break;
    }
    }
    return mcp_result(value, value ? NULL : "Response allocation failed");
}

static cJSON *rpc_reply(const cJSON *id, cJSON *result, int code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *copy = id ? cJSON_Duplicate(id, 1) : cJSON_CreateNull();
    if (!root || !copy || !cJSON_AddStringToObject(root, "jsonrpc", "2.0") ||
        !cJSON_AddItemToObject(root, "id", copy)) {
        cJSON_Delete(copy);
        cJSON_Delete(result);
        cJSON_Delete(root);
        return NULL;
    }
    if (!code && result && cJSON_AddItemToObject(root, "result", result))
        return root;
    cJSON_Delete(result);
    cJSON *error = cJSON_AddObjectToObject(root, "error");
    if (!error || !cJSON_AddNumberToObject(error, "code", code ? code : -32603) ||
        !cJSON_AddStringToObject(error, "message", message ? message : "Internal error")) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static int supported_mcp(const char *version)
{
    return !strcmp(version, "2025-11-25") || !strcmp(version, "2025-06-18") ||
        !strcmp(version, "2025-03-26");
}

static cJSON *initialize(const cJSON *params)
{
    const cJSON *requested = zh_field(params, "protocolVersion");
    const char *version = cJSON_IsString(requested) && supported_mcp(requested->valuestring) ?
        requested->valuestring : "2025-11-25";
    cJSON *root = cJSON_CreateObject();
    cJSON *server = cJSON_AddObjectToObject(root, "serverInfo");
    cJSON *capabilities = cJSON_AddObjectToObject(root, "capabilities");
    if (!server || !capabilities || !cJSON_AddStringToObject(root, "protocolVersion", version) ||
        !cJSON_AddStringToObject(server, "name", "ZigHarbor") ||
        !cJSON_AddStringToObject(server, "version", "0.1.0") ||
        !cJSON_AddObjectToObject(capabilities, "tools")) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static void mcp(struct zh_app *app, const struct zh_http_request *request,
    struct zh_http_response *reply)
{
    if (!app->config.http.mcp_enabled) {
        zh_http_text(reply, 404, "{\"error\":\"MCP disabled\"}");
        return;
    }
    unsigned grants = zh_key_grants(&app->config.http, request->api_key);
    if (!grants) {
        zh_http_text(reply, 401, "{\"error\":\"invalid MCP key\"}");
        return;
    }
    if (strcmp(request->method, "POST")) {
        zh_http_text(reply, 405, "{\"error\":\"MCP requires POST\"}");
        reply->allow = "POST";
        return;
    }
    if (!media_json(request->content_type)) {
        zh_http_text(reply, 415, "{\"error\":\"expected JSON\"}");
        return;
    }
    if (request->protocol && !supported_mcp(request->protocol)) {
        zh_http_text(reply, 400, "{\"error\":\"unsupported MCP protocol version\"}");
        return;
    }
    cJSON *body = zh_json_parse(request->body, request->body_size);
    const cJSON *id = zh_field(body, "id");
    const cJSON *version = zh_field(body, "jsonrpc");
    const cJSON *method = zh_field(body, "method");
    const cJSON *params = zh_field(body, "params");
    bool valid_id = id && (cJSON_IsString(id) || cJSON_IsNumber(id));
    cJSON *result = NULL;
    int code = 0;
    const char *error = NULL;
    if (!body) {
        code = -32700;
        error = "Parse error";
    } else if (!cJSON_IsObject(body) || !cJSON_IsString(version) ||
        strcmp(version->valuestring, "2.0") || !cJSON_IsString(method) ||
        (id && !valid_id)) {
        code = -32600;
        error = "Invalid request";
    } else if (!id) {
        cJSON_Delete(body);
        reply->status = 202;
        return;
    } else if (!strcmp(method->valuestring, "initialize")) {
        if (!cJSON_IsString(zh_field(params, "protocolVersion"))) {
            code = -32602;
            error = "Protocol version required";
        } else {
            result = initialize(params);
        }
    } else if (!strcmp(method->valuestring, "ping")) {
        result = cJSON_CreateObject();
    } else if (!strcmp(method->valuestring, "tools/list")) {
        result = mcp_tools(grants);
    } else if (!strcmp(method->valuestring, "tools/call")) {
        const cJSON *name = zh_field(params, "name");
        const struct tool *tool = NULL;
        for (size_t i = 0; cJSON_IsString(name) && i < ARRAY_COUNT(tools); ++i)
            if (!strcmp(name->valuestring, tools[i].name))
                tool = &tools[i];
        if (!tool || (grants & tool->permissions) != tool->permissions) {
            code = -32602;
            error = "Unknown or unauthorized tool";
        } else {
            result = mcp_call(app, tool, zh_field(params, "arguments"));
        }
    } else {
        code = -32601;
        error = "Method not found";
    }
    json_reply(reply, 200, rpc_reply(valid_id ? id : NULL, result, code, error));
    cJSON_Delete(body);
}

static void coordinator_request(struct zh_app *app, const struct zh_http_request *request,
    struct zh_http_response *reply)
{
    static const char *const keys[] = {
        "mode", "coordinator", "extended_pan", "pan_id", "channel", "confirm", NULL
    };
    cJSON *body = media_json(request->content_type) ?
        zh_json_parse(request->body, request->body_size) : NULL;
    const cJSON *mode = zh_field(body, "mode");
    const cJSON *confirm = zh_field(body, "confirm");
    unsigned status = 400;
    struct zh_network_config config = {0};
    if (zh_json_keys(body, keys) && cJSON_IsString(mode) && cJSON_IsString(confirm)) {
        if (!strcmp(mode->valuestring, "resume")) {
            if (!strcmp(confirm->valuestring, "RESUME") && !zh_field(body, "coordinator") &&
                !zh_field(body, "extended_pan") && !zh_field(body, "pan_id") &&
                !zh_field(body, "channel"))
                status = zh_radio_network_action(&app->radio, &config) ? 202 : 409;
        } else if (!strcmp(mode->valuestring, "adopt") || !strcmp(mode->valuestring, "form")) {
            char phrase[32], supplied[40] = "";
            if (zh_json_string(body, "confirm", supplied, sizeof(supplied))) {
                cJSON_DeleteItemFromObjectCaseSensitive(body, "confirm");
                if (zh_network_settings(body, &config)) {
                    snprintf(phrase, sizeof(phrase), "%s %s",
                        config.mode == ZH_NETWORK_FORM ? "FORM" : "ADOPT", config.coordinator);
                    if (!strcmp(phrase, supplied))
                        status = zh_radio_network_action(&app->radio, &config) ? 202 : 409;
                }
            }
        }
    }
    cJSON_Delete(body);
    if (status == 202)
        json_reply(reply, status, status_json(app));
    else
        zh_http_text(reply, status, status == 409 ?
            "{\"error\":\"coordinator action conflicts with the active startup or saved network\"}" :
            "{\"error\":\"invalid coordinator action or confirmation phrase\"}");
}

static void restore_request(struct zh_app *app, const struct zh_http_request *request,
    struct zh_http_response *reply)
{
    static const char *const keys[] = {"confirm", "bundle", NULL};
    cJSON *body = media_json(request->content_type) ?
        zh_json_parse_bundle(request->body, request->body_size) : NULL;
    const cJSON *confirm = zh_field(body, "confirm");
    unsigned status = zh_json_keys(body, keys) && cJSON_IsString(confirm) &&
        !strcmp(confirm->valuestring, "RESTORE") ?
        zh_backup_request(app, zh_field(body, "bundle")) : 400;
    cJSON_Delete(body);
    if (status == 202)
        json_reply(reply, status, status_json(app));
    else
        zh_http_text(reply, status, status == 409 ?
            "{\"error\":\"bundle conflicts with the local network or device inventory\"}" :
            status == 503 ? "{\"error\":\"cannot stage configuration restore\"}" :
            "{\"error\":\"invalid configuration bundle or confirmation phrase\"}");
}

void zh_app_dispatch(void *context, const struct zh_http_request *request,
    struct zh_http_response *reply)
{
    struct zh_app *app = context;
    const char *path = request->path;
    bool get = !strcmp(request->method, "GET");
    bool post = !strcmp(request->method, "POST");
    bool del = !strcmp(request->method, "DELETE");
    bool patch = !strcmp(request->method, "PATCH");
    bool put = !strcmp(request->method, "PUT");
    if (!valid_host(app, request) || !valid_origin(request)) {
        zh_http_text(reply, 403, "{\"error\":\"host or origin refused\"}");
        return;
    }
    if (!strcmp(path, "/mcp") || !strcmp(path, "/mcp/")) {
        mcp(app, request, reply);
        return;
    }
    bool maintenance = (!get && !strcmp(path, "/api/v1/coordinator")) ||
        !strcmp(path, "/api/v1/backup") || !strcmp(path, "/api/v1/restore");
    if (maintenance && !request->unix_listener && !request->loopback_peer) {
        zh_http_text(reply, 403, "{\"error\":\"maintenance requires a local connection or protected Unix socket\"}");
        return;
    }
    if (!get && app->restore_pending) {
        zh_http_text(reply, 409, "{\"error\":\"configuration restore is pending\"}");
        return;
    }
    if (get && !strcmp(path, "/")) {
        serve_asset(app, "index.html", "text/html; charset=utf-8", reply);
    } else if (get && !strcmp(path, "/app.js")) {
        serve_asset(app, "app.js", "text/javascript; charset=utf-8", reply);
    } else if (get && !strcmp(path, "/style.css")) {
        serve_asset(app, "style.css", "text/css; charset=utf-8", reply);
    } else if (get && !strcmp(path, "/api/v1/status")) {
        json_reply(reply, 200, status_json(app));
    } else if (!strcmp(path, "/api/v1/coordinator") && (get || post)) {
        if (get)
            json_reply(reply, 200, status_json(app));
        else
            coordinator_request(app, request, reply);
    } else if (get && !strcmp(path, "/api/v1/backup")) {
        cJSON *bundle = app->restore_pending ? NULL : zh_backup_export(app);
        if (!bundle)
            zh_http_text(reply, 409, "{\"error\":\"configuration backup currently unavailable\"}");
        else {
            json_reply(reply, 200, bundle);
            reply->disposition = "attachment; filename=\"zigharbor-backup.json\"";
        }
    } else if (post && !strcmp(path, "/api/v1/restore")) {
        restore_request(app, request, reply);
    } else if (get && !strcmp(path, "/api/v1/nodes")) {
        json_reply(reply, 200, inventory(app));
    } else if (!strcmp(path, "/api/v1/join-window")) {
        if (get) {
            json_reply(reply, 200, join_json(app));
        } else if (post || del) {
            cJSON *body = post && media_json(request->content_type) ?
                zh_json_parse(request->body, request->body_size) : NULL;
            static const char *const no_keys[] = {NULL};
            bool valid = del || zh_json_keys(body, no_keys);
            cJSON_Delete(body);
            if (!valid)
                zh_http_text(reply, 400, "{\"error\":\"expected a JSON object with no arguments\"}");
            else if (!zh_radio_join(&app->radio, post ? 60 : 0))
                zh_http_text(reply, 409, "{\"error\":\"commissioning unavailable or already changing\"}");
            else
                json_reply(reply, 202, join_json(app));
        } else {
            zh_http_text(reply, 405, "{\"error\":\"method not allowed\"}");
            reply->allow = "GET, POST, DELETE";
        }
    } else if (!strncmp(path, "/api/v1/nodes/", 14) && strlen(path + 14) >= 16) {
        char ieee[17];
        memcpy(ieee, path + 14, 16);
        ieee[16] = 0;
        struct zh_node *node = zh_ieee_string(ieee) ? zh_node_find(&app->registry, ieee) : NULL;
        const char *suffix = path + 30;
        if (!node || (*suffix && strcmp(suffix, "/trace") && strcmp(suffix, "/admission"))) {
            zh_http_text(reply, 404, "{\"error\":\"unknown device or route\"}");
        } else if (!strcmp(suffix, "/admission")) {
            if (!post) {
                zh_http_text(reply, 405, "{\"error\":\"method not allowed\"}");
                reply->allow = "POST";
                return;
            }
            cJSON *body = media_json(request->content_type) ?
                zh_json_parse(request->body, request->body_size) : NULL;
            unsigned result = update_admission(app, node, body);
            cJSON_Delete(body);
            if (result == 200)
                json_reply(reply, result, zh_node_json(node, app->wall_ms));
            else
                zh_http_text(reply, result, result == 400 ?
                    "{\"error\":\"invalid action or confirmation\"}" : result == 409 ?
                    "{\"error\":\"device admission status changed\"}" :
                    "{\"error\":\"state storage unavailable\"}");
        } else if (!*suffix && get) {
            json_reply(reply, 200, zh_node_json(node, app->wall_ms));
        } else if (!*suffix && patch) {
            cJSON *body = media_json(request->content_type) ?
                zh_json_parse(request->body, request->body_size) : NULL;
            unsigned result = update_node(app, node, body);
            cJSON_Delete(body);
            if (result == 200)
                json_reply(reply, result, zh_node_json(node, app->wall_ms));
            else
                zh_http_text(reply, result, result == 400 ?
                    "{\"error\":\"invalid node settings\"}" : result == 409 ?
                    "{\"error\":\"device has been rejected or removed\"}" :
                    "{\"error\":\"state storage unavailable\"}");
        } else if (*suffix && get) {
            json_reply(reply, 200, zh_trace_json(node));
        } else if (*suffix && (put || del)) {
            if (put && !media_json(request->content_type)) {
                zh_http_text(reply, 415, "{\"error\":\"expected JSON\"}");
            } else {
                node->trace_enabled = put;
                json_reply(reply, 200, zh_trace_json(node));
            }
        } else {
            zh_http_text(reply, 405, "{\"error\":\"method not allowed\"}");
            reply->allow = *suffix ? "GET, PUT, DELETE" : "GET, PATCH";
        }
    } else {
        zh_http_text(reply, 404, "{\"error\":\"route not found\"}");
    }
}
