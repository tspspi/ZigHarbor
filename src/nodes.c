#include "nodes.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *zh_profile_name(enum zh_profile profile)
{
    switch (profile) {
    case ZH_CONTACT: return "contact";
    case ZH_MOTION: return "motion";
    default: return "unknown";
    }
}

static const char *const admission_names[] = {"accepted", "pending", "rejected", "removed", "pair_again"};

static int overlaps(const char *first, const char *second)
{
    size_t a = strlen(first), b = strlen(second);
    size_t common = a < b ? a : b;
    return !memcmp(first, second, common) &&
        (a == b || (a < b ? second[a] : first[b]) == '/');
}

int zh_node_topic_available(const struct zh_registry *registry, const struct zh_node *self,
    const char *topic)
{
    if (!zh_topic_path(topic) || overlaps(topic, "_daemon"))
        return 0;
    for (size_t i = 0; i < registry->count; ++i)
        if (&registry->nodes[i] != self && overlaps(registry->nodes[i].topic, topic))
            return 0;
    return 1;
}

struct zh_node *zh_node_find(struct zh_registry *registry, const char *ieee)
{
    for (size_t i = 0; i < registry->count; ++i)
        if (!strcmp(registry->nodes[i].ieee, ieee))
            return &registry->nodes[i];
    return NULL;
}

struct zh_node *zh_node_address(struct zh_registry *registry, uint16_t address)
{
    /*@ loop invariant 0 <= i <= registry->count;
        loop invariant \forall integer j; 0 <= j < i ==>
          !registry->nodes[j].joined || registry->nodes[j].short_address != address;
        loop assigns i;
        loop variant registry->count - i;
    */
    for (size_t i = 0; i < registry->count; ++i)
        if (registry->nodes[i].joined && registry->nodes[i].short_address == address)
            return &registry->nodes[i];
    return NULL;
}

static int path_exists(int dir, const char *ieee)
{
    char path[24];
    struct stat st;
    snprintf(path, sizeof(path), "%s.json", ieee);
    return !fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT;
}

struct zh_node *zh_node_join(struct zh_registry *registry, const char *ieee,
    uint16_t address, bool simulated)
{
    struct zh_node *node = zh_node_find(registry, ieee);
    if (!node) {
        if (registry->count == ZH_MAX_NODES || path_exists(registry->directory, ieee) ||
            !zh_node_topic_available(registry, NULL, ieee))
            return NULL;
        node = &registry->nodes[registry->count++];
        memset(node, 0, sizeof(*node));
        strcpy(node->ieee, ieee);
        strcpy(node->topic, ieee);
        node->retain_state = -1;
        node->battery_half_percent = node->battery_decivolts = -1;
        node->admission = ZH_PENDING;
        node->simulated = simulated;
        node->dirty = true;
    } else if (node->simulated != simulated) {
        return NULL;
    }
    if (node->admission == ZH_PAIR_AGAIN)
        node->admission = ZH_PENDING;
    struct zh_node *previous = zh_node_address(registry, address);
    if (previous && previous != node)
        previous->joined = false;
    bool reinterview = !node->joined || node->short_address != address;
    node->short_address = address;
    node->joined = true;
    if (zh_node_blocked(node)) {
        node->leave_confirmed = false;
        node->leave_after = 0;
        return node;
    }
    if (reinterview) {
        node->interview = ZH_DISCOVERED;
        node->interview_after = 0;
        node->endpoint_count = 0;
        node->endpoint_index = 0;
    }
    return node;
}

static int timestamp(const cJSON *root, const char *name, int64_t *value)
{
    const cJSON *field = zh_field(root, name);
    if (!cJSON_IsNumber(field) || field->valuedouble < 0 ||
        field->valuedouble > 9007199254740991.0)
        return 0;
    *value = (int64_t)field->valuedouble;
    return (double)*value == field->valuedouble;
}

int zh_node_decode(const cJSON *root, struct zh_node *node)
{
    static const char *const keys[] = {
        "version", "ieee", "label", "location", "device_topic", "retain_state",
        "profile", "endpoint", "cluster", "simulated", "has_state", "value", "low_battery",
        "tamper", "observed_ms", "last_seen_ms", "admission", "leave_confirmed",
        "battery_half_percent", "battery_decivolts", "battery_observed_ms", "power_low_battery", NULL
    };
    if (!zh_json_keys(root, keys))
        return 0;
    memset(node, 0, sizeof(*node));
    node->retain_state = -1;
    node->battery_half_percent = node->battery_decivolts = -1;
    int version = 0, simulated = 0, has_state = 0;
    int value = 0, low_battery = 0, tamper = 0, endpoint = 0, cluster = 0;
    char profile[24] = "", admission[16] = "accepted";
    int leave_confirmed = 0, power_low_battery = 0;
    int ok = zh_json_int(root, "version", &version, 1, 1) && version == 1 &&
        zh_json_string(root, "ieee", node->ieee, sizeof(node->ieee)) &&
        zh_ieee_string(node->ieee) &&
        zh_json_string(root, "label", node->label, sizeof(node->label)) &&
        zh_json_string(root, "location", node->location, sizeof(node->location)) &&
        zh_json_string(root, "device_topic", node->topic, sizeof(node->topic)) &&
        zh_topic_path(node->topic) &&
        zh_json_string(root, "profile", profile, sizeof(profile)) &&
        zh_json_string(root, "admission", admission, sizeof(admission)) &&
        zh_json_bool(root, "leave_confirmed", &leave_confirmed) &&
        zh_json_bool(root, "power_low_battery", &power_low_battery) &&
        zh_json_int(root, "battery_half_percent", &node->battery_half_percent, -1, 200) &&
        zh_json_int(root, "battery_decivolts", &node->battery_decivolts, -1, 254) &&
        (!zh_field(root, "battery_observed_ms") ||
            timestamp(root, "battery_observed_ms", &node->battery_observed_ms)) &&
        zh_json_int(root, "endpoint", &endpoint, 0, 240) &&
        zh_json_int(root, "cluster", &cluster, 0, 65535) &&
        zh_json_int(root, "retain_state", &node->retain_state, -1, 1) &&
        zh_json_bool(root, "simulated", &simulated) &&
        zh_json_bool(root, "has_state", &has_state) &&
        zh_json_bool(root, "value", &value) &&
        zh_json_bool(root, "low_battery", &low_battery) &&
        zh_json_bool(root, "tamper", &tamper) &&
        timestamp(root, "observed_ms", &node->observed_ms) &&
        timestamp(root, "last_seen_ms", &node->last_seen_ms);
    if (!strcmp(profile, "contact"))
        node->profile = ZH_CONTACT;
    else if (!strcmp(profile, "motion"))
        node->profile = ZH_MOTION;
    else if (strcmp(profile, "unknown"))
        ok = 0;
    if (!strcmp(admission, "pending"))
        node->admission = ZH_PENDING;
    else if (!strcmp(admission, "rejected"))
        node->admission = ZH_REJECTED;
    else if (!strcmp(admission, "removed"))
        node->admission = ZH_REMOVED;
    else if (!strcmp(admission, "pair_again"))
        node->admission = ZH_PAIR_AGAIN;
    else if (strcmp(admission, "accepted"))
        ok = 0;
    node->leave_confirmed = leave_confirmed;
    if (node->leave_confirmed && !zh_node_blocked(node))
        ok = 0;
    node->simulated = simulated;
    node->endpoint = (uint8_t)endpoint;
    node->cluster = (uint16_t)cluster;
    node->has_state = has_state;
    node->value = value;
    node->low_battery = low_battery;
    node->power_low_battery = power_low_battery;
    node->tamper = tamper;
    if (has_state && (!node->observed_ms || node->profile == ZH_UNKNOWN))
        ok = 0;
    return ok;
}

static int load_node(struct zh_registry *registry, const char *name, bool restoring)
{
    if (registry->count == ZH_MAX_NODES)
        return 0;
    cJSON *root = zh_json_read_at(registry->directory, name);
    struct zh_node *node = &registry->nodes[registry->count];
    int ok = zh_node_decode(root, node) && !memcmp(node->ieee, name, 16) &&
        (restoring ? !overlaps(node->topic, "_daemon") :
            zh_node_topic_available(registry, NULL, node->topic));
    if (ok)
        ++registry->count;
    cJSON_Delete(root);
    return ok;
}

int zh_registry_open(struct zh_registry *registry, const char *path)
{
    registry->root = registry->directory = registry->lock = -1;
    if (mkdir(path, 0700) && errno != EEXIST)
        return -1;
    int root = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0)
        return -1;
    struct stat status;
    if (fstat(root, &status) || status.st_uid != geteuid() || (status.st_mode & 022)) {
        close(root);
        errno = EACCES;
        return -1;
    }
    registry->lock = openat(root, ".lock",
        O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (registry->lock < 0 || fcntl(registry->lock, F_SETLK, &lock) ||
        (mkdirat(root, "nodes", 0700) && errno != EEXIST)) {
        close(root);
        zh_registry_close(registry);
        return -1;
    }
    registry->directory = openat(root, "nodes", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    registry->root = root;
    if (registry->directory < 0 || fstat(registry->directory, &status) ||
        status.st_uid != geteuid() || (status.st_mode & 022)) {
        zh_registry_close(registry);
        return -1;
    }
    int copy = dup(registry->directory);
    DIR *dir = copy >= 0 ? fdopendir(copy) : NULL;
    if (!dir) {
        if (copy >= 0)
            close(copy);
        zh_registry_close(registry);
        return -1;
    }
    /* Restore validates the merged namespace before the radio starts. Node
     * files already replaced by an interrupted restore can overlap the old
     * names of files still waiting to be written. */
    bool restoring = !fstatat(root, "restore.pending.json", &status, AT_SYMLINK_NOFOLLOW);
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) {
                closedir(dir);
                zh_registry_close(registry);
                return -1;
            }
            break;
        }
        const char *name = entry->d_name;
        if (strlen(name) == 21 && !strcmp(name + 16, ".json") &&
            !load_node(registry, name, restoring))
            ++registry->invalid;
    }
    closedir(dir);
    return 0;
}

void zh_registry_close(struct zh_registry *registry)
{
    if (registry->directory >= 0)
        close(registry->directory);
    if (registry->root >= 0)
        close(registry->root);
    if (registry->lock >= 0)
        close(registry->lock);
    registry->root = registry->directory = registry->lock = -1;
}

cJSON *zh_node_record(const struct zh_node *node)
{
    cJSON *root = cJSON_CreateObject();
    int ok = root && cJSON_AddNumberToObject(root, "version", 1) &&
        cJSON_AddStringToObject(root, "ieee", node->ieee) &&
        cJSON_AddStringToObject(root, "label", node->label) &&
        cJSON_AddStringToObject(root, "location", node->location) &&
        cJSON_AddStringToObject(root, "device_topic", node->topic) &&
        cJSON_AddStringToObject(root, "profile", zh_profile_name(node->profile)) &&
        cJSON_AddStringToObject(root, "admission", admission_names[node->admission]) &&
        cJSON_AddBoolToObject(root, "leave_confirmed", node->leave_confirmed) &&
        cJSON_AddBoolToObject(root, "power_low_battery", node->power_low_battery) &&
        cJSON_AddNumberToObject(root, "battery_half_percent", node->battery_half_percent) &&
        cJSON_AddNumberToObject(root, "battery_decivolts", node->battery_decivolts) &&
        cJSON_AddNumberToObject(root, "battery_observed_ms", (double)node->battery_observed_ms) &&
        cJSON_AddNumberToObject(root, "endpoint", node->endpoint) &&
        cJSON_AddNumberToObject(root, "cluster", node->cluster) &&
        cJSON_AddNumberToObject(root, "retain_state", node->retain_state) &&
        cJSON_AddBoolToObject(root, "simulated", node->simulated) &&
        cJSON_AddBoolToObject(root, "has_state", node->has_state) &&
        cJSON_AddBoolToObject(root, "value", node->value) &&
        cJSON_AddBoolToObject(root, "tamper", node->tamper) &&
        cJSON_AddBoolToObject(root, "low_battery", node->low_battery) &&
        cJSON_AddNumberToObject(root, "observed_ms", (double)node->observed_ms) &&
        cJSON_AddNumberToObject(root, "last_seen_ms", (double)node->last_seen_ms);
    if (!ok) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

int zh_node_save(const struct zh_registry *registry, const struct zh_node *node)
{
    cJSON *root = zh_node_record(node);
    char path[24];
    snprintf(path, sizeof(path), "%s.json", node->ieee);
    int result = root ? zh_json_write_at(registry->directory, path, root) : -1;
    cJSON_Delete(root);
    return result;
}

void zh_registry_flush(struct zh_registry *registry)
{
    registry->storage_error = false;
    for (size_t i = 0; i < registry->count; ++i) {
        struct zh_node *node = &registry->nodes[i];
        if (node->dirty) {
            if (zh_node_save(registry, node))
                registry->storage_error = true;
            else
                node->dirty = false;
        }
    }
}

cJSON *zh_state_json(const struct zh_node *node, int64_t now_ms)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;
    const char *freshness = "unknown";
    if (node->has_state)
        freshness = node->joined && node->interview == ZH_READY ?
            (now_ms - node->observed_ms < 3600000 ? "current" : "stale") : "stale";
    int ok = cJSON_AddStringToObject(root, "profile", zh_profile_name(node->profile)) &&
        cJSON_AddStringToObject(root, "freshness", freshness) &&
        cJSON_AddBoolToObject(root, "simulated", node->simulated);
    if (ok && node->has_state)
        ok = cJSON_AddBoolToObject(root, node->profile == ZH_CONTACT ? "open" : "motion",
                node->value) &&
            cJSON_AddNumberToObject(root, "observed_ms", (double)node->observed_ms) &&
            cJSON_AddBoolToObject(root, "tamper", node->tamper);
    if (ok && (node->has_state || node->battery_observed_ms))
        ok = cJSON_AddBoolToObject(root, "low_battery", zh_node_low_battery(node)) != NULL;
    if (ok && node->battery_observed_ms) {
        ok = cJSON_AddNumberToObject(root, "battery_observed_ms", (double)node->battery_observed_ms) &&
            (node->battery_half_percent < 0 ||
                cJSON_AddNumberToObject(root, "battery_percent", node->battery_half_percent / 2.0)) &&
            (node->battery_decivolts < 0 ||
                cJSON_AddNumberToObject(root, "battery_voltage_v", node->battery_decivolts / 10.0));
    }
    if (!ok) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

cJSON *zh_node_json(const struct zh_node *node, int64_t now_ms)
{
    static const char *const interview[] = {
        "discovered", "endpoints", "descriptor", "zone_type", "cie", "enrolling", "ready"
    };
    cJSON *root = cJSON_CreateObject();
    cJSON *state = zh_state_json(node, now_ms);
    if (!root || !state ||
        !cJSON_AddStringToObject(root, "ieee", node->ieee) ||
        !cJSON_AddStringToObject(root, "label", node->label) ||
        !cJSON_AddStringToObject(root, "location", node->location) ||
        !cJSON_AddStringToObject(root, "device_topic", node->topic) ||
        !cJSON_AddStringToObject(root, "interview", interview[node->interview]) ||
        !cJSON_AddStringToObject(root, "admission", admission_names[node->admission]) ||
        !cJSON_AddStringToObject(root, "leave", !zh_node_blocked(node) ? "none" :
            node->leave_confirmed ? "confirmed" : "pending") ||
        !cJSON_AddNumberToObject(root, "endpoint", node->endpoint) ||
        !cJSON_AddNumberToObject(root, "retain_state", node->retain_state) ||
        !cJSON_AddNumberToObject(root, "last_seen_ms", (double)node->last_seen_ms) ||
        !cJSON_AddBoolToObject(root, "joined", node->joined) ||
        !cJSON_AddBoolToObject(root, "trace_enabled", node->trace_enabled) ||
        !cJSON_AddItemToObject(root, "state", state)) {
        cJSON_Delete(state);
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

void zh_node_trace(struct zh_node *node, bool outgoing, int64_t now_ms,
    uint8_t endpoint, uint16_t cluster, const uint8_t *data, size_t size)
{
    if (!node->trace_enabled || size > MT_MAX_PAYLOAD)
        return;
    struct zh_trace *entry = &node->trace[node->trace_next];
    entry->at_ms = now_ms;
    entry->endpoint = endpoint;
    entry->cluster = cluster;
    entry->outgoing = outgoing;
    entry->size = size;
    memcpy(entry->data, data, size);
    node->trace_next = (node->trace_next + 1) % ZH_TRACE_COUNT;
    if (node->trace_used < ZH_TRACE_COUNT)
        ++node->trace_used;
    else
        ++node->trace_dropped;
}

cJSON *zh_trace_json(const struct zh_node *node)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;
    cJSON *entries = cJSON_AddArrayToObject(root, "entries");
    if (!entries || !cJSON_AddBoolToObject(root, "enabled", node->trace_enabled) ||
        !cJSON_AddNumberToObject(root, "dropped", node->trace_dropped)) {
        cJSON_Delete(root);
        return NULL;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < node->trace_used; ++i) {
        size_t pos = (node->trace_next + ZH_TRACE_COUNT - node->trace_used + i) % ZH_TRACE_COUNT;
        const struct zh_trace *entry = &node->trace[pos];
        char payload[2 * MT_MAX_PAYLOAD + 1];
        for (size_t j = 0; j < entry->size; ++j) {
            payload[2 * j] = hex[entry->data[j] >> 4];
            payload[2 * j + 1] = hex[entry->data[j] & 15];
        }
        payload[2 * entry->size] = 0;
        cJSON *item = cJSON_CreateObject();
        if (!item ||
            !cJSON_AddStringToObject(item, "layer", entry->endpoint ? "ZCL" : "ZDO") ||
            !cJSON_AddNumberToObject(item, "at_ms", (double)entry->at_ms) ||
            !cJSON_AddNumberToObject(item, "cluster", entry->cluster) ||
            !cJSON_AddNumberToObject(item, "endpoint", entry->endpoint) ||
            !cJSON_AddStringToObject(item, "direction", entry->outgoing ? "out" : "in") ||
            !cJSON_AddStringToObject(item, "payload_hex", payload)) {
            cJSON_Delete(item);
            cJSON_Delete(root);
            return NULL;
        }
        size_t zcl_header = (entry->data[0] & 4) ? 5 : 3;
        if (entry->endpoint && entry->size >= zcl_header) {
            if (!cJSON_AddNumberToObject(item, "frame_control", entry->data[0]) ||
                !cJSON_AddNumberToObject(item, "sequence", entry->data[zcl_header - 2]) ||
                !cJSON_AddNumberToObject(item, "command", entry->data[zcl_header - 1])) {
                cJSON_Delete(item);
                cJSON_Delete(root);
                return NULL;
            }
        }
        if (!cJSON_AddItemToArray(entries, item)) {
            cJSON_Delete(item);
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}
