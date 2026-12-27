#include "config.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KEYS(object, ...) zh_json_keys(object, (const char *const[]){__VA_ARGS__, NULL})
#define STR(object, key, member) zh_json_string(object, key, member, sizeof(member))

static int concrete_ieee(const char *id)
{
    return zh_ieee_string(id) && strcmp(id, "0000000000000000") &&
        strcmp(id, "ffffffffffffffff");
}

int zh_network_settings(const cJSON *item, struct zh_network_config *cfg)
{
    char mode[16] = "known";
    memset(cfg, 0, sizeof(*cfg));
    if (!KEYS(item, "mode", "coordinator", "extended_pan", "pan_id", "channel") ||
        !STR(item, "mode", mode) || !STR(item, "coordinator", cfg->coordinator) ||
        !STR(item, "extended_pan", cfg->extended_pan) ||
        !zh_json_int(item, "pan_id", &cfg->pan_id, 1, 65534) ||
        !zh_json_int(item, "channel", &cfg->channel, 11, 26))
        return 0;
    if (!strcmp(mode, "known"))
        return !cfg->coordinator[0] && !cfg->extended_pan[0] && !cfg->pan_id && !cfg->channel;
    if (!concrete_ieee(cfg->coordinator) || !concrete_ieee(cfg->extended_pan))
        return 0;
    if (!strcmp(mode, "adopt")) {
        cfg->mode = ZH_NETWORK_ADOPT;
        return !cfg->pan_id && !cfg->channel;
    }
    if (!strcmp(mode, "form")) {
        cfg->mode = ZH_NETWORK_FORM;
        return cfg->pan_id && cfg->channel;
    }
    return 0;
}

static int serial_settings(const cJSON *item, struct zh_serial_config *cfg)
{
    if (!KEYS(item, "mode", "path", "usb_serial", "serial_alias_dir", "baud",
            "data_bits", "stop_bits", "parity", "flow_control", "simulation_period_ms", "network"))
        return 0;
    char mode[16] = "serial";
    if (!STR(item, "mode", mode) ||
        !STR(item, "path", cfg->path) ||
        !STR(item, "usb_serial", cfg->usb_serial) ||
        !STR(item, "serial_alias_dir", cfg->serial_alias_dir) ||
        !STR(item, "parity", cfg->parity) ||
        !zh_json_int(item, "baud", &cfg->baud, 9600, 230400) ||
        !zh_json_int(item, "data_bits", &cfg->data_bits, 7, 8) ||
        !zh_json_int(item, "stop_bits", &cfg->stop_bits, 1, 2) ||
        !zh_json_int(item, "simulation_period_ms", &cfg->simulation_period_ms, 100, 60000) ||
        !zh_json_bool(item, "flow_control", &cfg->flow_control))
        return 0;
    if (cfg->baud != 9600 && cfg->baud != 19200 && cfg->baud != 38400 &&
        cfg->baud != 57600 && cfg->baud != 115200 && cfg->baud != 230400)
        return 0;
    if (strcmp(cfg->parity, "none") && strcmp(cfg->parity, "even") &&
        strcmp(cfg->parity, "odd"))
        return 0;
    const cJSON *network = zh_field(item, "network");
    if (network && !zh_network_settings(network, &cfg->network))
        return 0;
    if (!strcmp(mode, "simulated")) {
        cfg->simulated = 1;
        return !cfg->path[0] && !cfg->usb_serial[0] && cfg->network.mode == ZH_NETWORK_KNOWN;
    }
    if (strcmp(mode, "serial") || (!!cfg->path[0] == !!cfg->usb_serial[0]))
        return 0;
    if (cfg->path[0])
        return cfg->path[0] == '/';
    return cfg->serial_alias_dir[0] == '/' &&
        strspn(cfg->usb_serial,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-:.") ==
        strlen(cfg->usb_serial) && strcmp(cfg->usb_serial, ".") &&
        strcmp(cfg->usb_serial, "..");
}

static int read_secret(const char *path, char *out, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 077) ||
        st.st_size <= 0 || (uintmax_t)st.st_size >= capacity) {
        close(fd);
        return 0;
    }
    size_t used = 0;
    while (used < capacity) {
        ssize_t n = read(fd, out + used, capacity - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            close(fd);
            return 0;
        }
        if (!n)
            break;
        used += (size_t)n;
    }
    close(fd);
    if (!used || used == capacity)
        return 0;
    while (used && (out[used - 1] == '\r' || out[used - 1] == '\n'))
        --used;
    out[used] = '\0';
    if (!used || strlen(out) != used || strpbrk(out, "\r\n"))
        return 0;
    return 1;
}

static int mqtt_settings(const cJSON *item, struct zh_mqtt_config *cfg)
{
    char secret_file[ZH_PATH] = "";
    if (!KEYS(item, "host", "port", "client_id", "base_topic", "retain_state",
            "username", "password_file", "cafile") ||
        !STR(item, "host", cfg->host) || !STR(item, "client_id", cfg->client_id) ||
        !STR(item, "base_topic", cfg->base_topic) ||
        !STR(item, "username", cfg->username) || !STR(item, "cafile", cfg->cafile) ||
        !STR(item, "password_file", secret_file) ||
        !zh_json_bool(item, "retain_state", &cfg->retain_state) ||
        !zh_json_int(item, "port", &cfg->port, 1, 65535))
        return 0;
    return zh_topic_path(cfg->base_topic) &&
        (!secret_file[0] || (cfg->username[0] &&
            read_secret(secret_file, cfg->password, sizeof(cfg->password))));
}

static unsigned permission(const char *name)
{
    static const char *const names[] = {
        "config.read", "config.write", "device.read", "device.write"
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i)
        if (!strcmp(name, names[i]))
            return 1u << i;
    return 0;
}

static int mcp_settings(const cJSON *item, struct zh_http_config *cfg)
{
    if (!KEYS(item, "enabled", "keys") || !zh_json_bool(item, "enabled", &cfg->mcp_enabled))
        return 0;
    const cJSON *keys = zh_field(item, "keys");
    if (keys && !cJSON_IsArray(keys))
        return 0;
    const cJSON *entry;
    cJSON_ArrayForEach(entry, keys) {
        if (cfg->key_count == ZH_MAX_KEYS || !KEYS(entry, "name", "file", "permissions"))
            return 0;
        struct zh_key *key = &cfg->keys[cfg->key_count];
        char path[ZH_PATH] = "";
        if (!STR(entry, "name", key->name) || !key->name[0] ||
            !STR(entry, "file", path) || !read_secret(path, key->secret, sizeof(key->secret)) ||
            strspn(key->secret, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                "0123456789-._~") != strlen(key->secret))
            return 0;
        memset(key->secret + strlen(key->secret), 0,
            sizeof(key->secret) - strlen(key->secret));
        const cJSON *grants = zh_field(entry, "permissions");
        if (!cJSON_IsArray(grants))
            return 0;
        const cJSON *grant;
        cJSON_ArrayForEach(grant, grants) {
            unsigned bit = cJSON_IsString(grant) ? permission(grant->valuestring) : 0;
            if (!bit || (key->grants & bit))
                return 0;
            key->grants |= bit;
        }
        if (!key->grants)
            return 0;
        for (size_t i = 0; i < cfg->key_count; ++i) {
            if (!strcmp(key->name, cfg->keys[i].name) ||
                !strcmp(key->secret, cfg->keys[i].secret))
                return 0;
        }
        ++cfg->key_count;
    }
    return !cfg->mcp_enabled || cfg->key_count;
}

static int http_settings(const cJSON *item, struct zh_http_config *cfg)
{
    int mode = 0660;
    char auth[16] = "none";
    if (!KEYS(item, "address", "port", "unix_socket", "socket_mode", "allowed_host", "auth", "mcp") ||
        !STR(item, "address", cfg->address) || !STR(item, "unix_socket", cfg->unix_socket) ||
        !STR(item, "allowed_host", cfg->allowed_host) ||
        (cfg->allowed_host[0] && strspn(cfg->allowed_host,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:[]") !=
            strlen(cfg->allowed_host)) ||
        !STR(item, "auth", auth) || strcmp(auth, "none") ||
        !zh_json_int(item, "port", &cfg->port, 0, 65535) ||
        !zh_json_int(item, "socket_mode", &mode, 0, 0777) ||
        (!cfg->port && !cfg->unix_socket[0]) ||
        (cfg->unix_socket[0] && cfg->unix_socket[0] != '/'))
        return 0;
    cfg->socket_mode = (unsigned)mode;
    const cJSON *mcp = zh_field(item, "mcp");
    return !mcp || mcp_settings(mcp, cfg);
}

int zh_config_read(const char *path, struct zh_config *cfg, char *error, size_t size)
{
    cJSON *root = zh_json_read_at(AT_FDCWD, path);
    if (!root) {
        snprintf(error, size, "configuration file: %s", strerror(errno));
        return 0;
    }
    memset(cfg, 0, sizeof(*cfg));
    strcpy(cfg->state_dir, "state");
    strcpy(cfg->web_dir, ZH_WEB_DIR);
    strcpy(cfg->serial.serial_alias_dir, "/dev/zigharbor/by-serial");
    strcpy(cfg->serial.parity, "none");
    cfg->serial.baud = 115200;
    cfg->serial.data_bits = 8;
    cfg->serial.stop_bits = 1;
    cfg->serial.simulation_period_ms = 1000;
    strcpy(cfg->mqtt.base_topic, "zigharbor");
    cfg->mqtt.port = 1883;
    strcpy(cfg->http.address, "127.0.0.1");
    cfg->http.port = 8080;
    int version = 0;
    const char *problem = NULL;
    if (!KEYS(root, "version", "state_dir", "web_dir", "serial", "mqtt", "http") ||
        !zh_json_int(root, "version", &version, 1, 1) || version != 1 ||
        !STR(root, "state_dir", cfg->state_dir) || !cfg->state_dir[0] ||
        !STR(root, "web_dir", cfg->web_dir) || !cfg->web_dir[0])
        problem = "invalid daemon configuration or schema version";
    else if (!serial_settings(zh_field(root, "serial"), &cfg->serial))
        problem = "invalid serial configuration";
    else if (zh_field(root, "mqtt") && !mqtt_settings(zh_field(root, "mqtt"), &cfg->mqtt))
        problem = "invalid MQTT configuration";
    else if (!http_settings(zh_field(root, "http"), &cfg->http))
        problem = "invalid HTTP or MCP configuration";
    cJSON_Delete(root);
    if (problem)
        snprintf(error, size, "%s", problem);
    return problem == NULL;
}

int zh_config_write_mqtt_prefs(const char *path, const char *base_topic, int retain)
{
    char *filename = strdup(path);
    if (!filename)
        return 0;
    char *slash = strrchr(filename, '/');
    const char *parent = ".";
    const char *name = filename;
    if (slash) {
        *slash = 0;
        parent = slash == filename ? "/" : filename;
        name = slash + 1;
    }
    int dir = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    cJSON *root = dir >= 0 ? zh_json_read_at(dir, name) : NULL;
    cJSON *mqtt = cJSON_GetObjectItemCaseSensitive(root, "mqtt");
    if (cJSON_IsObject(root) && !mqtt)
        mqtt = cJSON_AddObjectToObject(root, "mqtt");
    int ok = 0;
    if (cJSON_IsObject(mqtt)) {
        cJSON_DeleteItemFromObjectCaseSensitive(mqtt, "retain_state");
        if (base_topic)
            cJSON_DeleteItemFromObjectCaseSensitive(mqtt, "base_topic");
        ok = cJSON_AddBoolToObject(mqtt, "retain_state", retain) &&
            (!base_topic || cJSON_AddStringToObject(mqtt, "base_topic", base_topic)) &&
            !zh_json_write_at(dir, name, root);
    }
    cJSON_Delete(root);
    if (dir >= 0)
        close(dir);
    free(filename);
    return ok;
}

unsigned zh_key_grants(const struct zh_http_config *cfg, const char *secret)
{
    char candidate[sizeof(cfg->keys[0].secret)] = {0};
    if (!secret || strlen(secret) >= sizeof(candidate))
        return 0;
    strcpy(candidate, secret);
    unsigned grants = 0;
    for (size_t i = 0; i < cfg->key_count; ++i) {
        unsigned difference = 0;
        for (size_t j = 0; j < sizeof(candidate); ++j)
            difference |= (unsigned char)candidate[j] ^ (unsigned char)cfg->keys[i].secret[j];
        if (!difference)
            grants = cfg->keys[i].grants;
    }
    return grants;
}
