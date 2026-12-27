#include "backup.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RESTORE_FILE "restore.pending.json"

struct restore_plan {
    struct zh_registry staged;
    struct zh_network_identity network;
    char base_topic[ZH_TOPIC];
    int retain_state;
    bool adopt_identity;
};

static const char *const bundle_keys[] = {"version", "network", "mqtt", "nodes", NULL};

cJSON *zh_backup_export(const struct zh_app *app)
{
    struct zh_network_identity network;
    int loaded = zh_network_load(app->registry.root, "network.json", &network);
    if (loaded < 0 || app->registry.invalid || (!loaded && app->registry.count))
        return NULL;

    cJSON *root = cJSON_CreateObject();
    cJSON *identity = loaded ? zh_network_json(&network) : cJSON_CreateNull();
    cJSON *mqtt = root ? cJSON_AddObjectToObject(root, "mqtt") : NULL;
    cJSON *nodes = root ? cJSON_AddArrayToObject(root, "nodes") : NULL;
    if (!root || !identity || !mqtt || !nodes ||
        !cJSON_AddNumberToObject(root, "version", 1) ||
        !cJSON_AddStringToObject(mqtt, "base_topic", app->config.mqtt.base_topic) ||
        !cJSON_AddBoolToObject(mqtt, "retain_state", app->config.mqtt.retain_state) ||
        !cJSON_AddItemToObject(root, "network", identity)) {
        cJSON_Delete(identity);
        cJSON_Delete(root);
        return NULL;
    }
    for (size_t i = 0; i < app->registry.count; ++i) {
        cJSON *entry = zh_node_record(&app->registry.nodes[i]);
        if (!entry || !cJSON_AddItemToArray(nodes, entry)) {
            cJSON_Delete(entry);
            cJSON_Delete(root);
            return NULL;
        }
    }
    return root;
}

static unsigned prepare(struct zh_app *app, const cJSON *bundle, struct restore_plan *plan)
{
    static const char *const mqtt_keys[] = {"base_topic", "retain_state", NULL};
    const cJSON *identity = zh_field(bundle, "network");
    const cJSON *mqtt = zh_field(bundle, "mqtt");
    const cJSON *nodes = zh_field(bundle, "nodes");
    int version = 0;
    if (!zh_json_keys(bundle, bundle_keys) || !zh_json_int(bundle, "version", &version, 1, 1) ||
        version != 1 || !identity || !zh_json_keys(mqtt, mqtt_keys) ||
        !zh_json_string(mqtt, "base_topic", plan->base_topic, sizeof(plan->base_topic)) ||
        !zh_topic_path(plan->base_topic) || !zh_field(mqtt, "retain_state") ||
        !zh_json_bool(mqtt, "retain_state", &plan->retain_state) || !cJSON_IsArray(nodes))
        return 400;

    struct zh_network_identity saved, pending;
    int known = zh_network_load(app->registry.root, "network.json", &saved);
    int forming = zh_network_load(app->registry.root, "network-forming.json", &pending);
    if (known < 0 || forming < 0 || app->registry.invalid || (!known && app->registry.count))
        return 409;
    if (forming || app->radio.formation_sent ||
        (app->radio.stage >= ZH_RADIO_FORM_PREFLIGHT && app->radio.stage <= ZH_RADIO_FORM_START))
        return 409;

    if (!cJSON_IsNull(identity)) {
        if (!zh_network_decode(identity, &plan->network))
            return 400;
        if (plan->network.simulated != (app->config.serial.simulated != 0) ||
            (known && !zh_network_matches(&saved, &plan->network)))
            return 409;
        plan->adopt_identity = !known;
    } else if (nodes->child) {
        return 400;
    }

    plan->staged = app->registry;
    bool seen[ZH_MAX_NODES] = {false};
    const cJSON *entry;
    cJSON_ArrayForEach(entry, nodes) {
        struct zh_node incoming;
        if (!zh_node_decode(entry, &incoming) || incoming.simulated != plan->network.simulated)
            return 400;
        struct zh_node *old = zh_node_find(&plan->staged, incoming.ieee);
        size_t index = old ? (size_t)(old - plan->staged.nodes) : plan->staged.count;
        if (index >= ZH_MAX_NODES)
            return 409;
        if (seen[index])
            return 400;
        seen[index] = true;
        if (!old) {
            plan->staged.nodes[plan->staged.count++] = incoming;
        } else {
            if (old->simulated != incoming.simulated)
                return 409;
            strcpy(old->label, incoming.label);
            strcpy(old->location, incoming.location);
            strcpy(old->topic, incoming.topic);
            old->retain_state = incoming.retain_state;
        }
        plan->staged.nodes[index].publish = true;
        plan->staged.nodes[index].dirty = true;
    }
    for (size_t i = 0; i < plan->staged.count; ++i) {
        struct zh_node *node = &plan->staged.nodes[i];
        if (!zh_node_topic_available(&plan->staged, node, node->topic))
            return 409;
    }
    return 200;
}

static int apply(struct zh_app *app, struct restore_plan *plan)
{
    bool namespace_changed = strcmp(app->config.mqtt.base_topic, plan->base_topic) != 0;
    bool retention_changed = app->config.mqtt.retain_state != plan->retain_state;
    if (namespace_changed && app->retired)
        return 0;
    for (size_t i = 0; i < app->registry.count; ++i) {
        struct zh_node *old = &app->registry.nodes[i], *next = &plan->staged.nodes[i];
        int keep_retained = next->retain_state < 0 ? plan->retain_state : next->retain_state;
        if ((namespace_changed || strcmp(old->topic, next->topic) || !keep_retained) &&
            !zh_app_queue_cleanup(app, &app->config.mqtt, old))
            return 0;
    }
    if (app->cleanup_dirty && !zh_app_save_cleanup(app))
        return 0;
    if (plan->adopt_identity &&
        !zh_network_store(app->registry.root, "network.json", &plan->network))
        return 0;
    for (size_t i = 0; i < plan->staged.count; ++i) {
        struct zh_node *node = &plan->staged.nodes[i];
        if (node->dirty) {
            if (zh_node_save(&plan->staged, node))
                return 0;
            node->dirty = false;
        }
        if (namespace_changed || retention_changed)
            node->publish = true;
    }
    if ((namespace_changed || retention_changed) &&
        !zh_config_write_mqtt_prefs(app->config_path, plan->base_topic, plan->retain_state))
        return 0;
    struct zh_mqtt_config mqtt = app->config.mqtt;
    strcpy(mqtt.base_topic, plan->base_topic);
    mqtt.retain_state = plan->retain_state;
    if (namespace_changed && app->mqtt) {
        struct zh_mqtt *replacement = zh_mqtt_start(&mqtt, true);
        if (!replacement)
            return 0;
        zh_mqtt_retire(app->mqtt);
        app->retired = app->mqtt;
        app->mqtt = replacement;
        app->mqtt_generation = 0;
    }
    app->config.mqtt = mqtt;
    app->registry = plan->staged;
    return 1;
}

void zh_backup_resume(struct zh_app *app)
{
    struct stat status;
    app->restore_pending = !fstatat(app->registry.root, RESTORE_FILE, &status, AT_SYMLINK_NOFOLLOW) ||
        errno != ENOENT;
}

unsigned zh_backup_request(struct zh_app *app, const cJSON *bundle)
{
    if (app->restore_pending ||
        (app->radio.join_state != ZH_JOIN_CLOSED && app->radio.join_state != ZH_JOIN_UNKNOWN))
        return 409;
    struct restore_plan *plan = calloc(1, sizeof(*plan));
    if (!plan)
        return 503;
    unsigned status = prepare(app, bundle, plan);
    free(plan);
    if (status != 200)
        return status;
    if (zh_json_write_bundle_at(app->registry.root, RESTORE_FILE, bundle)) {
        zh_backup_resume(app);
        return 503;
    }
    app->restore_pending = true;
    app->restore_error[0] = 0;
    app->next_restore = 0;
    return 202;
}

void zh_backup_tick(struct zh_app *app, uint64_t now)
{
    if (!app->restore_pending || now < app->next_restore)
        return;
    app->next_restore = now + 2000;
    cJSON *bundle = zh_json_read_bundle_at(app->registry.root, RESTORE_FILE);
    struct restore_plan *plan = calloc(1, sizeof(*plan));
    unsigned status = bundle && plan ? prepare(app, bundle, plan) : 503;
    if (status == 200 && apply(app, plan)) {
        if (!unlinkat(app->registry.root, RESTORE_FILE, 0) || errno == ENOENT) {
            (void)fsync(app->registry.root);
            app->restore_pending = false;
            app->restore_error[0] = 0;
        } else {
            snprintf(app->restore_error, sizeof(app->restore_error), "%s",
                "restore is waiting to remove the pending bundle");
        }
    } else {
        snprintf(app->restore_error, sizeof(app->restore_error), "%s",
            status == 400 || status == 409 ? "pending bundle is invalid or conflicts with local state" :
                "restore is waiting for local storage or MQTT reload");
    }
    free(plan);
    cJSON_Delete(bundle);
}
