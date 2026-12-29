#ifndef ZH_RADIO_H
#define ZH_RADIO_H

#include "coordinator.h"
#include "nodes.h"
#include "znp.h"

enum zh_radio_stage {
    ZH_RADIO_DOWN, ZH_RADIO_VERSION, ZH_RADIO_ADDRESS, ZH_RADIO_NETWORK,
    ZH_RADIO_INITIALIZE, ZH_RADIO_FORM_PREFLIGHT, ZH_RADIO_FORM_NV,
    ZH_RADIO_FORM_CHANNEL, ZH_RADIO_FORM_START, ZH_RADIO_REGISTER,
    ZH_RADIO_CHECK_ENDPOINT, ZH_RADIO_CLOSE, ZH_RADIO_READY, ZH_RADIO_MISMATCH
};
enum zh_join_state { ZH_JOIN_UNKNOWN, ZH_JOIN_CLOSED, ZH_JOIN_OPENING,
    ZH_JOIN_OPEN, ZH_JOIN_CLOSING, ZH_JOIN_FAILED };

struct zh_radio {
    struct zh_serial_config config;
    struct zh_registry *registry;
    struct mt_link link;
    struct znp_sim simulator;
    int fd;
    enum zh_radio_stage stage;
    enum zh_join_state join_state;
    int permit_request;
    int permit_inflight;
    uint64_t permit_deadline, join_until, next_open, now;
    int64_t wall_ms, join_closes_at_ms;
    unsigned backoff, next_node, sequence, channel, pan_id;
    uint16_t waiting_address;
    uint8_t waiting_cmd;
    uint64_t waiting_until, network_wait_until, next_probe, endpoint_deadline;
    unsigned form_step, firmware_product;
    uint32_t firmware_build;
    bool initialization_sent, formation_sent, form_idle_placeholder;
    uint8_t network_key[16];
    uint8_t ieee_bytes[8];
    char ieee[17], extended_pan[17], version[48], error[128];
    struct zh_node *enroll_node;
    uint8_t enroll_sequence, enroll_transaction;
    struct zh_node *confirm_node;
    struct zh_node *leave_node;
    uint64_t leave_deadline;
    uint16_t leave_address;
    uint8_t outgoing[MT_MAX_FRAME];
    size_t outgoing_used, outgoing_offset;
    void (*observation)(void *, struct zh_node *, bool changed, bool low_warning);
    void *context;
};

void zh_radio_init(struct zh_radio *, const struct zh_serial_config *, struct zh_registry *,
    void (*observation)(void *, struct zh_node *, bool, bool), void *);
void zh_radio_close(struct zh_radio *);
void zh_radio_tick(struct zh_radio *, uint64_t, int64_t);
int zh_radio_network_action(struct zh_radio *, const struct zh_network_config *);
int zh_radio_join(struct zh_radio *, int duration);
const char *zh_radio_status(const struct zh_radio *);
const char *zh_join_status(const struct zh_radio *);

int zh_serial_open(const struct zh_serial_config *);

#endif
