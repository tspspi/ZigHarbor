#ifndef ZH_NODES_H
#define ZH_NODES_H

#include <stdbool.h>
#include <stdint.h>
#include "config.h"
#include "json.h"
#include "mt.h"

enum { ZH_MAX_NODES = 128, ZH_TRACE_COUNT = 8 };
enum zh_profile { ZH_UNKNOWN, ZH_CONTACT, ZH_MOTION };
enum zh_admission { ZH_ACCEPTED, ZH_PENDING, ZH_REJECTED, ZH_REMOVED, ZH_PAIR_AGAIN };
enum zh_interview { ZH_DISCOVERED, ZH_ACTIVE_EP, ZH_DESCRIPTOR, ZH_ZONE_TYPE,
    ZH_CIE, ZH_ENROLL, ZH_READY };

struct zh_trace {
    int64_t at_ms;
    uint16_t cluster;
    uint8_t endpoint;
    bool outgoing;
    size_t size;
    uint8_t data[MT_MAX_PAYLOAD];
};

struct zh_node {
    char ieee[17], label[128], location[128], topic[ZH_TOPIC];
    enum zh_profile profile;
    enum zh_interview interview;
    enum zh_admission admission;
    uint16_t short_address, cluster;
    uint8_t endpoint, endpoints[16], endpoint_count, endpoint_index;
    int retain_state, battery_half_percent, battery_decivolts;
    bool joined, simulated, has_state, value, tamper, low_battery, dirty, publish;
    bool trace_enabled, leave_confirmed, power_low_battery;
    int64_t observed_ms, last_seen_ms, battery_observed_ms;
    uint64_t interview_after, leave_after;
    size_t trace_next, trace_used;
    unsigned trace_dropped;
    struct zh_trace trace[ZH_TRACE_COUNT];
};

struct zh_registry {
    struct zh_node nodes[ZH_MAX_NODES];
    size_t count, invalid;
    int root, directory, lock;
    bool storage_error;
};

int zh_registry_open(struct zh_registry *, const char *);
void zh_registry_close(struct zh_registry *);
struct zh_node *zh_node_find(struct zh_registry *, const char *);
/*@ requires \valid_read(registry);
    requires registry->count <= ZH_MAX_NODES;
    assigns \result \from registry, registry->count,
      registry->nodes[0 .. registry->count - 1].joined,
      registry->nodes[0 .. registry->count - 1].short_address, address;
    ensures \result == \null <==> (\forall integer i; 0 <= i < registry->count ==>
      !registry->nodes[i].joined || registry->nodes[i].short_address != address);
    ensures \result != \null ==> (\exists integer i; 0 <= i < registry->count &&
      \result == &registry->nodes[i] &&
      registry->nodes[i].joined && registry->nodes[i].short_address == address &&
      (\forall integer j; 0 <= j < i ==>
        !registry->nodes[j].joined || registry->nodes[j].short_address != address));
*/
struct zh_node *zh_node_address(struct zh_registry *registry, uint16_t address);
struct zh_node *zh_node_join(struct zh_registry *, const char *, uint16_t, bool);
int zh_node_topic_available(const struct zh_registry *, const struct zh_node *, const char *);
int zh_node_decode(const cJSON *, struct zh_node *);
cJSON *zh_node_record(const struct zh_node *);
int zh_node_save(const struct zh_registry *, const struct zh_node *);
void zh_registry_flush(struct zh_registry *);
cJSON *zh_node_json(const struct zh_node *, int64_t now_ms);
cJSON *zh_state_json(const struct zh_node *, int64_t now_ms);
cJSON *zh_trace_json(const struct zh_node *);
void zh_node_trace(struct zh_node *, bool, int64_t, uint8_t, uint16_t,
    const uint8_t *, size_t);
const char *zh_profile_name(enum zh_profile);
static inline bool zh_node_blocked(const struct zh_node *node)
{
    return node->admission == ZH_REJECTED || node->admission == ZH_REMOVED;
}
static inline bool zh_node_low_battery(const struct zh_node *node)
{
    return node->low_battery || node->power_low_battery;
}

#endif
