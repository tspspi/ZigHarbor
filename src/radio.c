#include "radio.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void failure(struct zh_radio *radio, const char *reason)
{
    snprintf(radio->error, sizeof(radio->error), "%s", reason);
    if (radio->fd >= 0)
        close(radio->fd);
    radio->fd = -1;
    radio->stage = ZH_RADIO_DOWN;
    radio->join_state = ZH_JOIN_UNKNOWN;
    radio->join_until = radio->permit_deadline = 0;
    radio->join_closes_at_ms = 0;
    radio->permit_request = -1;
    radio->waiting_until = 0;
    radio->network_wait_until = radio->next_probe = radio->endpoint_deadline = 0;
    radio->initialization_sent = radio->formation_sent = false;
    radio->form_step = 0;
    radio->form_idle_placeholder = false;
    memset(radio->network_key, 0, sizeof(radio->network_key));
    radio->confirm_node = radio->enroll_node = NULL;
    radio->leave_node = NULL;
    radio->outgoing_used = radio->outgoing_offset = 0;
    for (size_t i = 0; i < radio->registry->count; ++i) {
        radio->registry->nodes[i].joined = false;
        radio->registry->nodes[i].publish = true;
    }
    radio->next_open = radio->now + radio->backoff;
    if (radio->backoff < 8000)
        radio->backoff *= 2;
    mt_link_disconnect(&radio->link);
}

static bool send_frame(void *context, const uint8_t *bytes, size_t size)
{
    struct zh_radio *radio = context;
    if (radio->config.simulated)
        return znp_sim_send(&radio->simulator, bytes, size);
    if (radio->fd < 0 || radio->outgoing_used || size > sizeof(radio->outgoing))
        return false;
    memcpy(radio->outgoing, bytes, size);
    radio->outgoing_used = size;
    return true;
}

#define SAVED_NETWORK "network.json"
#define PENDING_FORMATION "network-forming.json"

static void network_mismatch(struct zh_radio *radio, const char *reason)
{
    failure(radio, reason);
    radio->stage = ZH_RADIO_MISMATCH;
}

static struct zh_network_identity observed_network(const struct zh_radio *radio)
{
    struct zh_network_identity current = {
        .pan_id = (int)radio->pan_id, .channel = (int)radio->channel,
        .simulated = radio->config.simulated
    };
    strcpy(current.coordinator, radio->ieee);
    strcpy(current.extended_pan, radio->extended_pan);
    return current;
}

static struct zh_network_identity configured_network(const struct zh_network_config *config)
{
    struct zh_network_identity desired = {
        .pan_id = config->pan_id, .channel = config->channel
    };
    strcpy(desired.coordinator, config->coordinator);
    strcpy(desired.extended_pan, config->extended_pan);
    return desired;
}

static int formation_matches(const struct zh_network_identity *intent,
    const struct zh_network_identity *current)
{
    return zh_network_matches(intent, current) &&
        intent->pan_id == current->pan_id && intent->channel == current->channel;
}

static int empty_id(const char *id)
{
    return !strcmp(id, "0000000000000000") || !strcmp(id, "ffffffffffffffff");
}

static void accept_network(struct zh_radio *radio, const struct zh_network_identity *current,
    int save, int pending)
{
    int dir = radio->registry->root;
    if (save && !zh_network_store(dir, SAVED_NETWORK, current)) {
        failure(radio, "cannot save coordinator network identity");
        return;
    }
    if (pending && !unlinkat(dir, PENDING_FORMATION, 0))
        (void)fsync(dir);
    radio->network_wait_until = 0;
    radio->formation_sent = false;
    radio->stage = ZH_RADIO_REGISTER;
}

static void network_reply(struct zh_radio *radio, const struct mt_frame *frame)
{
    if (frame->length != 24) {
        failure(radio, "invalid coordinator network response");
        return;
    }
    uint8_t state = frame->data[2];
    radio->pan_id = mt_get16(frame->data + 3);
    zh_ieee_format(radio->extended_pan, frame->data + 7);
    radio->channel = frame->data[23];

    struct zh_network_identity saved, pending;
    int recorded = zh_network_load(radio->registry->root, SAVED_NETWORK, &saved);
    int forming = zh_network_load(radio->registry->root, PENDING_FORMATION, &pending);
    if (recorded < 0 || forming < 0) {
        network_mismatch(radio, "network record is invalid or unreadable");
        return;
    }
    if ((recorded && (saved.simulated != radio->config.simulated ||
                     strcmp(saved.coordinator, radio->ieee))) ||
        (forming && (pending.simulated || radio->config.simulated ||
                    strcmp(pending.coordinator, radio->ieee)))) {
        network_mismatch(radio, "radio IEEE address does not match the recorded coordinator");
        return;
    }
    const struct zh_network_config *policy = &radio->config.network;
    if (!recorded && !forming && policy->mode != ZH_NETWORK_KNOWN &&
        strcmp(policy->coordinator, radio->ieee)) {
        network_mismatch(radio, "radio IEEE address does not match the requested coordinator");
        return;
    }

    bool active = state == ZNP_DEV_COORD && !mt_get16(frame->data) &&
        radio->channel >= 11 && radio->channel <= 26 &&
        radio->pan_id != 65535 && !empty_id(radio->extended_pan);
    if (active) {
        struct zh_network_identity current = observed_network(radio);
        if (recorded && zh_network_matches(&saved, &current)) {
            accept_network(radio, &current, 0, forming && formation_matches(&pending, &current));
        } else if (recorded) {
            network_mismatch(radio, "active network differs from the saved identity");
        } else if (forming && formation_matches(&pending, &current)) {
            accept_network(radio, &current, 1, 1);
        } else if (forming) {
            network_mismatch(radio, "active network differs from the pending formation");
        } else if (radio->registry->count || radio->registry->invalid) {
            network_mismatch(radio, "stored devices have no verified network identity");
        } else if (radio->config.simulated ||
            (policy->mode == ZH_NETWORK_ADOPT && !strcmp(policy->extended_pan, radio->extended_pan))) {
            accept_network(radio, &current, 1, 0);
        } else {
            network_mismatch(radio, policy->mode == ZH_NETWORK_FORM ?
                "coordinator already has a network; adopt it explicitly or use a blank radio" :
                "active network is not recognized; use explicit adoption");
        }
        return;
    }

    if (!radio->config.simulated && state == ZNP_DEV_COORD && !mt_get16(frame->data)) {
        if (!radio->network_wait_until)
            radio->network_wait_until = radio->now + 15000;
        if (radio->now < radio->network_wait_until)
            radio->next_probe = radio->now + 250;
        else
            network_mismatch(radio, "coordinator did not report a complete network identity");
        return;
    }
    if (radio->config.simulated ||
        (state != ZNP_DEV_HOLD && state != ZNP_DEV_INIT && state != ZNP_DEV_COORD_STARTING)) {
        network_mismatch(radio, "radio is not a supported coordinator in an idle or starting state");
        return;
    }
    if (!recorded && !forming && policy->mode == ZH_NETWORK_KNOWN) {
        network_mismatch(radio, "physical network is not configured; adopt or form explicitly");
        return;
    }
    if (policy->mode == ZH_NETWORK_ADOPT && !recorded && !forming &&
        !empty_id(radio->extended_pan) && strcmp(policy->extended_pan, radio->extended_pan)) {
        network_mismatch(radio, "stored extended PAN differs from the requested adoption");
        return;
    }

    if (!radio->initialization_sent && state != ZNP_DEV_COORD_STARTING) {
        radio->stage = ZH_RADIO_INITIALIZE;
        return;
    }
    if (!radio->network_wait_until)
        radio->network_wait_until = radio->now + 15000;
    if (radio->now < radio->network_wait_until) {
        radio->next_probe = radio->now + 250;
        return;
    }
    if (forming || radio->formation_sent || recorded || policy->mode != ZH_NETWORK_FORM) {
        network_mismatch(radio, forming ?
            "formation confirmation pending; waiting for the recorded network" :
            "coordinator did not resume an active network");
        return;
    }

    /* Some ZNP builds report the local IEEE address and 0xfffe before formation. */
    radio->form_idle_placeholder = radio->pan_id == 0xfffe &&
        !strcmp(radio->extended_pan, radio->ieee);
    if ((state != ZNP_DEV_HOLD && state != ZNP_DEV_INIT) || radio->channel != 0 ||
        (!radio->form_idle_placeholder && ((radio->pan_id != 65535 && radio->pan_id != 0) ||
            !empty_id(radio->extended_pan))) || radio->registry->count || radio->registry->invalid) {
        network_mismatch(radio, "formation requires a blank coordinator and empty node store");
        return;
    }
    if (!zh_network_random_key(radio->network_key)) {
        failure(radio, "cannot obtain a network key from the operating system");
        return;
    }
    radio->form_step = 0;
    radio->stage = ZH_RADIO_FORM_PREFLIGHT;
}

static void endpoint_ready(struct zh_radio *radio)
{
    radio->endpoint_deadline = 0;
    radio->stage = ZH_RADIO_CLOSE;
    radio->join_state = ZH_JOIN_CLOSING;
    radio->permit_request = 0;
}

static void bootstrap_reply(void *context, const struct mt_frame *frame)
{
    struct zh_radio *radio = context;
    if (!frame)
        return;

    bool success = frame->length == 1 && !frame->data[0];
    switch (radio->stage) {
    case ZH_RADIO_VERSION:
        if (frame->length >= 5) {
            snprintf(radio->version, sizeof(radio->version), "%u.%u.%u",
                frame->data[2], frame->data[3], frame->data[4]);
            radio->firmware_product = frame->data[1];
            radio->firmware_build = frame->length >= 9 ?
                (uint32_t)mt_get16(frame->data + 5) |
                (uint32_t)mt_get16(frame->data + 7) << 16 : 0;
            radio->stage = ZH_RADIO_ADDRESS;
            return;
        }
        break;
    case ZH_RADIO_ADDRESS:
        if (frame->length == 8) {
            memcpy(radio->ieee_bytes, frame->data, 8);
            zh_ieee_format(radio->ieee, frame->data);
            radio->stage = ZH_RADIO_NETWORK;
            return;
        }
        break;
    case ZH_RADIO_NETWORK:
        network_reply(radio, frame);
        return;
    case ZH_RADIO_INITIALIZE:
        if (success) {
            radio->initialization_sent = true;
            radio->network_wait_until = radio->now +
                (radio->config.network.mode == ZH_NETWORK_FORM ? 4000 : 15000);
            radio->stage = ZH_RADIO_NETWORK;
            return;
        }
        break;
    case ZH_RADIO_FORM_PREFLIGHT: {
        /* Verify coordinator role and safe defaults before writing any NV items. */
        static const uint8_t sizes[] = {1, 1, 2, 8};
        unsigned step = radio->form_step;
        size_t size = sizes[step];
        const uint8_t *value = frame->data + 2;
        if (frame->length == size + 2 && !frame->data[0] && frame->data[1] == size &&
            (step < 2 ? !value[0] : step == 2 ? mt_get16(value) == 0xffff :
                !memcmp(value, (uint8_t[8]){0}, 8))) {
            if (++radio->form_step == (radio->form_idle_placeholder ? 4u : 2u)) {
                radio->form_step = 0;
                radio->stage = ZH_RADIO_FORM_NV;
            }
            return;
        }
        network_mismatch(radio, step < 2 ?
            "formation requires coordinator role and a clear startup-option byte" :
            "idle radio has a configured PAN or APS extended PAN; formation refused");
        return;
    }
    case ZH_RADIO_FORM_NV:
        if (success) {
            if (++radio->form_step == 7) {
                radio->form_step = 0;
                radio->stage = ZH_RADIO_FORM_CHANNEL;
                memset(radio->network_key, 0, sizeof(radio->network_key));
            }
            return;
        }
        break;
    case ZH_RADIO_FORM_CHANNEL:
        if (success) {
            if (++radio->form_step == 2)
                radio->stage = ZH_RADIO_FORM_START;
            return;
        }
        break;
    case ZH_RADIO_FORM_START:
        if (success) {
            radio->formation_sent = true;
            radio->network_wait_until = radio->now + 120000;
            radio->stage = ZH_RADIO_NETWORK;
            return;
        }
        break;
    case ZH_RADIO_REGISTER:
        if (success)
            endpoint_ready(radio);
        else if (frame->length == 1)
            radio->stage = ZH_RADIO_CHECK_ENDPOINT;
        else
            break;
        return;
    case ZH_RADIO_CHECK_ENDPOINT:
        if (success)
            return;
        break;
    default:
        break;
    }
    failure(radio, "coordinator rejected a startup command or returned a malformed response");
}

static int request(struct zh_radio *radio, const struct mt_frame *frame, mt_reply_fn reply)
{
    uint64_t timeout = frame->cmd0 == (MT_SREQ | ZNP_APP_CNF) &&
        frame->cmd1 == ZNP_BDB_START ? 20000 : 1200;
    if (mt_link_request(&radio->link, frame, radio->now + timeout, reply, radio))
        return 1;
    failure(radio, "could not queue radio request");
    return 0;
}

static void formation_nv(struct zh_radio *radio, struct mt_frame *frame)
{
    static const uint16_t ids[] = {
        ZNP_NV_DIRECT_CALLBACK, ZNP_NV_CHANNEL_LIST, ZNP_NV_PAN_ID,
        ZNP_NV_EXTENDED_PAN, ZNP_NV_APS_EXTENDED_PAN,
        ZNP_NV_PRECONFIGURED_KEYS, ZNP_NV_NETWORK_KEY
    };
    static const uint8_t sizes[] = {1, 4, 2, 8, 8, 1, 16};
    unsigned step = radio->form_step;
    frame->cmd1 = ZNP_OSAL_NV_WRITE;
    frame->length = 4 + sizes[step];
    mt_put16(frame->data, ids[step]);
    frame->data[3] = sizes[step];
    uint8_t *value = frame->data + 4;
    switch (ids[step]) {
    case ZNP_NV_DIRECT_CALLBACK:
        value[0] = 1;
        break;
    case ZNP_NV_PRECONFIGURED_KEYS:
        /* The coordinator's Trust Center distributes the network key. */
        value[0] = 0;
        break;
    case ZNP_NV_CHANNEL_LIST: {
        uint32_t mask = UINT32_C(1) << radio->config.network.channel;
        mt_put16(value, (uint16_t)mask);
        mt_put16(value + 2, (uint16_t)(mask >> 16));
        break;
    }
    case ZNP_NV_PAN_ID:
        mt_put16(value, (uint16_t)radio->config.network.pan_id);
        break;
    case ZNP_NV_EXTENDED_PAN:
    case ZNP_NV_APS_EXTENDED_PAN:
        zh_ieee_encode(value, radio->config.network.extended_pan);
        break;
    case ZNP_NV_NETWORK_KEY:
        memcpy(value, radio->network_key, 16);
        break;
    }
}

static void bootstrap(struct zh_radio *radio)
{
    struct mt_frame frame = {.cmd0 = MT_SREQ | ZNP_SYS};
    switch (radio->stage) {
    case ZH_RADIO_VERSION: frame.cmd1 = ZNP_VERSION; break;
    case ZH_RADIO_ADDRESS: frame.cmd1 = ZNP_GET_EXTADDR; break;
    case ZH_RADIO_NETWORK:
        if (radio->now < radio->next_probe)
            return;
        frame.cmd0 = MT_SREQ | ZNP_ZDO;
        frame.cmd1 = ZNP_NWK_INFO;
        break;
    case ZH_RADIO_INITIALIZE:
    case ZH_RADIO_FORM_START:
        frame.cmd0 = MT_SREQ | ZNP_APP_CNF;
        frame.cmd1 = ZNP_BDB_START;
        frame.length = 1;
        if (radio->stage == ZH_RADIO_FORM_START) {
            struct zh_network_identity desired = configured_network(&radio->config.network);
            /* Persist the intent before the first potentially irreversible command. */
            if (!zh_network_store(radio->registry->root, PENDING_FORMATION, &desired)) {
                failure(radio, "cannot save formation intent");
                return;
            }
            frame.data[0] = ZNP_BDB_FORMATION;
        } else {
            frame.data[0] = ZNP_BDB_INITIALIZE;
        }
        break;
    case ZH_RADIO_FORM_PREFLIGHT: {
        static const uint16_t ids[] = {ZNP_NV_LOGICAL_TYPE, ZNP_NV_STARTUP_OPTION,
            ZNP_NV_PAN_ID, ZNP_NV_APS_EXTENDED_PAN};
        frame.cmd1 = ZNP_OSAL_NV_READ;
        frame.length = 3;
        mt_put16(frame.data, ids[radio->form_step]);
        break;
    }
    case ZH_RADIO_FORM_NV:
        formation_nv(radio, &frame);
        break;
    case ZH_RADIO_FORM_CHANNEL: {
        uint32_t mask = radio->form_step ? 0 : UINT32_C(1) << radio->config.network.channel;
        frame.cmd0 = MT_SREQ | ZNP_APP_CNF;
        frame.cmd1 = ZNP_BDB_CHANNEL;
        frame.length = 5;
        frame.data[0] = radio->form_step ? 0 : 1;
        mt_put16(frame.data + 1, (uint16_t)mask);
        mt_put16(frame.data + 3, (uint16_t)(mask >> 16));
        break;
    }
    case ZH_RADIO_CHECK_ENDPOINT:
        if (radio->endpoint_deadline)
            return;
        frame.cmd0 = MT_SREQ | ZNP_ZDO;
        frame.cmd1 = ZNP_SIMPLE_DESC;
        frame.length = 5;
        frame.data[4] = ZH_ENDPOINT;
        radio->endpoint_deadline = radio->now + 3000;
        break;
    case ZH_RADIO_REGISTER: {
        const uint8_t endpoint[] = {ZH_ENDPOINT, 4, 1, 0, 0, 0, 0,
            2, 0, 5, 6, 4, 2, 0, 5, 6, 4};
        frame.cmd0 = MT_SREQ | ZNP_AF;
        frame.cmd1 = ZNP_AF_REGISTER;
        frame.length = sizeof(endpoint);
        memcpy(frame.data, endpoint, sizeof(endpoint));
        break;
    }
    default: return;
    }
    request(radio, &frame, bootstrap_reply);
}

static void permit_reply(void *context, const struct mt_frame *frame)
{
    struct zh_radio *radio = context;
    if (!frame)
        return;
    if (frame->length != 1 || frame->data[0]) {
        if (radio->stage == ZH_RADIO_CLOSE)
            failure(radio, "cannot close joining on the coordinator");
        else
            radio->join_state = ZH_JOIN_FAILED;
        radio->permit_deadline = 0;
    }
}

static void permit_send(struct zh_radio *radio)
{
    radio->permit_inflight = radio->permit_request;
    radio->permit_request = -1;
    radio->permit_deadline = radio->now + 2500;
    struct mt_frame frame = {.cmd0 = MT_SREQ | ZNP_ZDO, .cmd1 = ZNP_PERMIT_JOIN,
        .length = 5, .data = {2, 0, 0, (uint8_t)radio->permit_inflight, 1}};
    request(radio, &frame, permit_reply);
}

int zh_radio_network_action(struct zh_radio *radio, const struct zh_network_config *policy)
{
    if (radio->stage != ZH_RADIO_READY && radio->stage != ZH_RADIO_DOWN &&
        radio->stage != ZH_RADIO_MISMATCH)
        return 0;
    if (policy->mode != ZH_NETWORK_KNOWN) {
        struct zh_network_identity identity;
        if (radio->config.simulated || strcmp(policy->coordinator, radio->ieee) ||
            zh_network_load(radio->registry->root, SAVED_NETWORK, &identity) != 0 ||
            radio->registry->count || radio->registry->invalid ||
            (policy->mode == ZH_NETWORK_FORM &&
                zh_network_load(radio->registry->root, PENDING_FORMATION, &identity) != 0))
            return 0;
    }
    radio->config.network = *policy;
    failure(radio, "coordinator restart requested");
    radio->next_open = radio->now;
    return 1;
}

int zh_radio_join(struct zh_radio *radio, int duration)
{
    if (radio->stage != ZH_RADIO_READY || (duration && radio->registry->storage_error))
        return 0;
    if (duration && (radio->join_state == ZH_JOIN_OPENING || radio->join_state == ZH_JOIN_CLOSING ||
        radio->permit_deadline))
        return 0;
    radio->permit_request = duration;
    radio->join_state = duration ? ZH_JOIN_OPENING : ZH_JOIN_CLOSING;
    return 1;
}

static void permit_response(struct zh_radio *radio, const struct mt_frame *frame)
{
    if (!radio->permit_deadline || frame->length != 3 || mt_get16(frame->data))
        return;
    radio->permit_deadline = 0;
    if (frame->data[2]) {
        if (radio->stage == ZH_RADIO_CLOSE)
            failure(radio, "coordinator rejected close-join request");
        else
            radio->join_state = ZH_JOIN_FAILED;
        return;
    }
    if (radio->permit_request < 0)
        radio->join_state = radio->permit_inflight ? ZH_JOIN_OPEN : ZH_JOIN_CLOSED;
    int64_t duration = (int64_t)radio->permit_inflight * 1000;
    radio->join_until = duration ? radio->now + (uint64_t)duration : 0;
    radio->join_closes_at_ms = duration ? radio->wall_ms + duration : 0;
    if (radio->stage == ZH_RADIO_CLOSE) {
        radio->stage = ZH_RADIO_READY;
        radio->error[0] = 0;
        radio->backoff = 250;
    }
}

static void generic_reply(void *context, const struct mt_frame *frame)
{
    struct zh_radio *radio = context;
    if (frame && (frame->length != 1 || frame->data[0])) {
        radio->waiting_until = 0;
        radio->confirm_node = NULL;
    }
}

static void leave_reply(void *context, const struct mt_frame *frame)
{
    struct zh_radio *radio = context;
    if (!frame || frame->length != 1 || frame->data[0])
        radio->leave_node = NULL;
}

static void request_leave(struct zh_radio *radio, struct zh_node *node)
{
    struct mt_frame leave = {.cmd0 = MT_SREQ | ZNP_ZDO, .cmd1 = ZNP_LEAVE, .length = 11};
    mt_put16(leave.data, node->short_address);
    zh_ieee_encode(leave.data + 2, node->ieee);
    /* The final option byte leaves rejoin and removal of children disabled. */
    node->leave_after = radio->now + 30000;
    if (request(radio, &leave, leave_reply)) {
        radio->leave_node = node;
        radio->leave_address = node->short_address;
        radio->leave_deadline = radio->now + 10000;
    }
}

static void leave_confirmed(struct zh_radio *radio, struct zh_node *node)
{
    node->joined = false;
    if (zh_node_blocked(node)) {
        node->leave_confirmed = true;
        node->dirty = true;
    }
    if (radio->leave_node == node)
        radio->leave_node = NULL;
}

static int zcl_send(struct zh_radio *radio, struct zh_node *node, uint16_t cluster,
    const uint8_t *zcl, size_t size)
{
    struct mt_frame frame = {.cmd0 = MT_SREQ | ZNP_AF, .cmd1 = ZNP_AF_DATA, .length = size + 10};
    mt_put16(frame.data, node->short_address);
    frame.data[2] = node->endpoint;
    frame.data[3] = ZH_ENDPOINT;
    mt_put16(frame.data + 4, cluster);
    frame.data[6] = (uint8_t)radio->sequence++;
    frame.data[7] = 0x10;
    frame.data[8] = 30;
    frame.data[9] = (uint8_t)size;
    memcpy(frame.data + 10, zcl, size);
    if (!request(radio, &frame, generic_reply))
        return -1;
    zh_node_trace(node, true, radio->wall_ms, node->endpoint, cluster, zcl, size);
    return frame.data[6];
}

static void interview_request(struct zh_radio *radio, struct zh_node *node)
{
    node->interview_after = radio->now + 4000;
    switch (node->interview) {
    case ZH_DISCOVERED:
    case ZH_ACTIVE_EP:
    case ZH_DESCRIPTOR: {
        bool descriptor = node->interview == ZH_DESCRIPTOR;
        struct mt_frame frame = {.cmd0 = MT_SREQ | ZNP_ZDO,
            .cmd1 = descriptor ? ZNP_SIMPLE_DESC : ZNP_ACTIVE_EP,
            .length = descriptor ? 5 : 4};
        mt_put16(frame.data, node->short_address);
        mt_put16(frame.data + 2, node->short_address);
        if (descriptor)
            frame.data[4] = node->endpoints[node->endpoint_index];
        else
            node->interview = ZH_ACTIVE_EP;
        if (request(radio, &frame, generic_reply)) {
            zh_node_trace(node, true, radio->wall_ms, 0, frame.cmd1, frame.data, frame.length);
            radio->waiting_address = node->short_address;
            radio->waiting_until = radio->now + 900;
            radio->waiting_cmd = descriptor ? ZNP_SIMPLE_DESC_RSP : ZNP_ACTIVE_EP_RSP;
        }
        break;
    }
    case ZH_ZONE_TYPE: {
        uint8_t read[] = {0x10, (uint8_t)radio->sequence++, 0, 1, 0};
        zcl_send(radio, node, ZH_IAS, read, sizeof(read));
        break;
    }
    case ZH_CIE:
    case ZH_ENROLL:
        if (node->cluster == ZH_OCCUPANCY && node->interview == ZH_CIE) {
            uint8_t configure[] = {0x10, (uint8_t)radio->sequence++, 6, 0, 0, 0, 0x18,
                0, 0, 0x2c, 1};
            zcl_send(radio, node, ZH_OCCUPANCY, configure, sizeof(configure));
        } else {
            uint8_t write[] = {0x10, (uint8_t)radio->sequence++, 2, 0x10, 0, 0xf0,
                0, 0, 0, 0, 0, 0, 0, 0};
            memcpy(write + 6, radio->ieee_bytes, 8);
            zcl_send(radio, node, ZH_IAS, write, sizeof(write));
        }
        break;
    case ZH_READY:
        break;
    }
}

static void zdo_interview(struct zh_radio *radio, const struct mt_frame *frame)
{
    if (frame->length < 6 || !radio->waiting_until ||
        radio->waiting_cmd != frame->cmd1 || mt_get16(frame->data) != radio->waiting_address)
        return;
    radio->waiting_until = 0;
    if (frame->data[2] || mt_get16(frame->data + 3) != radio->waiting_address)
        return;
    struct zh_node *node = zh_node_address(radio->registry, radio->waiting_address);
    if (!node || zh_node_blocked(node))
        return;
    zh_node_trace(node, false, radio->wall_ms, 0, frame->cmd1, frame->data, frame->length);
    if (frame->cmd1 == ZNP_ACTIVE_EP_RSP) {
        unsigned count = frame->data[5];
        if (!count || count > sizeof(node->endpoints) || frame->length != 6 + count)
            return;
        for (size_t i = 0; i < count; ++i)
            if (!frame->data[6 + i] || frame->data[6 + i] > 240)
                return;
        memcpy(node->endpoints, frame->data + 6, count);
        node->endpoint_index = 0;
        node->endpoint_count = (uint8_t)count;
        node->interview = ZH_DESCRIPTOR;
        node->interview_after = 0;
        return;
    }
    if (frame->length < 14 || frame->length != (size_t)frame->data[5] + 6 ||
        frame->data[6] != node->endpoints[node->endpoint_index] ||
        mt_get16(frame->data + 7) != 0x0104)
        return;
    unsigned in_count = frame->data[12];
    size_t output = 13 + in_count * 2;
    if (output >= frame->length || output + 1 + frame->data[output] * 2 != frame->length)
        return;
    uint16_t candidate = 0;
    for (unsigned i = 0; i < in_count; ++i) {
        uint16_t cluster = mt_get16(frame->data + 13 + i * 2);
        if (cluster == ZH_IAS || cluster == ZH_OCCUPANCY) {
            candidate = cluster;
            if (cluster == ZH_OCCUPANCY)
                break;
        }
    }
    if (candidate) {
        node->endpoint = frame->data[6];
        node->cluster = candidate;
        node->interview = candidate == ZH_IAS ? ZH_ZONE_TYPE : ZH_CIE;
        if (candidate == ZH_OCCUPANCY)
            node->profile = ZH_MOTION;
    } else if (++node->endpoint_index >= node->endpoint_count) {
        node->endpoint_index = 0;
        node->profile = ZH_UNKNOWN;
        node->interview = ZH_READY;
    }
    node->dirty = true;
    node->interview_after = 0;
}

static void observe(struct zh_radio *radio, struct zh_node *node, bool value,
    bool tamper, bool low_battery)
{
    bool was_low = zh_node_low_battery(node);
    bool changed = !node->has_state || node->value != value ||
        node->tamper != tamper;
    node->has_state = true;
    node->value = value;
    node->tamper = tamper;
    node->low_battery = low_battery;
    node->observed_ms = radio->wall_ms;
    node->dirty = node->publish = true;
    bool low = zh_node_low_battery(node);
    if (radio->observation)
        radio->observation(radio->context, node, changed || low != was_low, low && !was_low);
}

static size_t report_width(uint8_t type)
{
    if ((type >= 0x08 && type <= 0x0f) || (type >= 0x18 && type <= 0x2f))
        return (type & 7) + 1;
    if (type == 0x10 || type == 0x30)
        return 1;
    if (type == 0x31)
        return 2;
    return 0;
}

static void power_report(struct zh_radio *radio, struct zh_node *node, const uint8_t *zcl,
    size_t length)
{
    size_t header = zcl[0] & 4 ? 5 : 3;
    if (length < header || (zcl[0] & 0x0b) != 8 || zcl[header - 1] != 0x0a)
        return;
    int half_percent = node->battery_half_percent, decivolts = node->battery_decivolts;
    bool alarm = node->power_low_battery, recognized = false;
    for (size_t offset = header; offset < length;) {
        if (length - offset < 3)
            return;
        uint16_t attribute = mt_get16(zcl + offset);
        uint8_t type = zcl[offset + 2];
        size_t width = report_width(type);
        offset += 3;
        if (!width || width > length - offset)
            return;
        const uint8_t *value = zcl + offset;
        if (type == 0x20 && attribute == 0x0020) {
            decivolts = value[0] == 255 ? -1 : value[0];
            recognized = true;
        } else if (type == 0x20 && attribute == 0x0021 && (value[0] <= 200 || value[0] == 255)) {
            half_percent = value[0] == 255 ? -1 : value[0];
            recognized = true;
        } else if (type == 0x1b && attribute == 0x003e) {
            /* Four threshold bits for each of the three defined battery sources. */
            alarm = (value[0] & 0x0f) || (value[1] & 0x3c) || (value[2] & 0xf0);
            recognized = true;
        }
        offset += width;
    }
    if (!recognized)
        return;
    bool was_low = zh_node_low_battery(node);
    node->battery_half_percent = half_percent;
    node->battery_decivolts = decivolts;
    node->power_low_battery = alarm;
    node->battery_observed_ms = radio->wall_ms;
    node->dirty = node->publish = true;
    bool low = zh_node_low_battery(node);
    if (radio->observation && low != was_low)
        radio->observation(radio->context, node, true, low);
}

static void af_incoming(struct zh_radio *radio, const struct mt_frame *frame)
{
    if (frame->length < 20 || frame->data[16] < 3 || frame->data[7] != ZH_ENDPOINT)
        return;
    size_t payload_end = 17 + (size_t)frame->data[16];
    /* ZNP build 20210708 appends a three-byte trailer outside the ZCL length. */
    if (frame->length != payload_end && frame->length != payload_end + 3)
        return;
    struct zh_node *node = zh_node_address(radio->registry, mt_get16(frame->data + 4));
    if (!node || zh_node_blocked(node))
        return;
    node->last_seen_ms = radio->wall_ms;
    uint16_t cluster = mt_get16(frame->data + 2);
    const uint8_t *zcl = frame->data + 17;
    size_t length = frame->data[16];
    zh_node_trace(node, false, radio->wall_ms, frame->data[6], cluster, zcl, length);
    if (cluster == ZH_POWER) {
        power_report(radio, node, zcl, length);
        return;
    }
    if (node->endpoint != frame->data[6] || node->cluster != cluster || (zcl[0] & 0x0c) != 8)
        return;
    uint8_t kind = zcl[0] & 3;
    uint8_t command = zcl[2];
    if (cluster == ZH_IAS) {
        if (node->interview == ZH_ZONE_TYPE && kind == 0 && command == 1 &&
            length == 9 && mt_get16(zcl + 3) == 1 && zcl[5] == 0 && zcl[6] == 0x31) {
            uint16_t type = mt_get16(zcl + 7);
            node->profile = type == 0x15 ? ZH_CONTACT :
                type == 0x0d ? ZH_MOTION : ZH_UNKNOWN;
            node->interview = node->profile == ZH_UNKNOWN ? ZH_READY : ZH_CIE;
            node->interview_after = 0;
            node->dirty = true;
        } else if ((node->interview == ZH_CIE || node->interview == ZH_ENROLL) &&
            kind == 0 && command == 4 && length == 4 && !zcl[3]) {
            node->interview = ZH_ENROLL;
            node->interview_after = radio->now + 4000;
        } else if (kind == 1 && command == 1 && length == 7 &&
            node->profile != ZH_UNKNOWN && !radio->enroll_node) {
            radio->enroll_node = node;
            radio->enroll_sequence = zcl[1];
        } else if (kind == 1 && command == 0 && length == 9 &&
            node->interview == ZH_READY && node->profile != ZH_UNKNOWN) {
            observe(radio, node, (zcl[3] & 1) != 0, (zcl[3] & 4) != 0, (zcl[3] & 8) != 0);
        }
    } else if (cluster == ZH_OCCUPANCY && node->profile == ZH_MOTION && kind == 0) {
        if (command == 7 && length == 4 && !zcl[3])
            node->interview = ZH_READY;
        if (command == 0x0a && length == 7 && mt_get16(zcl + 3) == 0 && zcl[5] == 0x18) {
            node->interview = ZH_READY;
            observe(radio, node, (zcl[6] & 1) != 0, false, false);
        }
    }
}

static void endpoint_descriptor(struct zh_radio *radio, const struct mt_frame *frame)
{
    const uint8_t *data = frame->data;
    if (frame->length < 6 || mt_get16(data) || mt_get16(data + 3))
        return;
    if (frame->length == 22 && !data[2] && data[5] == 16 &&
        data[6] == ZH_ENDPOINT && mt_get16(data + 7) == 0x0104 &&
        data[12] == 2 && data[17] == 2) {
        uint16_t in_a = mt_get16(data + 13), in_b = mt_get16(data + 15);
        uint16_t out_a = mt_get16(data + 18), out_b = mt_get16(data + 20);
        if (((in_a == ZH_IAS && in_b == ZH_OCCUPANCY) ||
             (in_b == ZH_IAS && in_a == ZH_OCCUPANCY)) &&
            ((out_a == ZH_IAS && out_b == ZH_OCCUPANCY) ||
             (out_b == ZH_IAS && out_a == ZH_OCCUPANCY))) {
            endpoint_ready(radio);
            return;
        }
    }
    network_mismatch(radio, "coordinator endpoint is already in use with a different descriptor");
}

static void indication(void *context, const struct mt_frame *frame)
{
    struct zh_radio *radio = context;
    if (frame->cmd0 == (MT_AREQ | ZNP_SYS) && frame->cmd1 == ZNP_RESET_IND) {
        failure(radio, "radio reset");
        return;
    }
    if (frame->cmd0 == (MT_AREQ | ZNP_ZDO) && frame->cmd1 == ZNP_PERMIT_JOIN_RSP) {
        permit_response(radio, frame);
        return;
    }
    if (radio->stage == ZH_RADIO_CHECK_ENDPOINT && radio->endpoint_deadline &&
        frame->cmd0 == (MT_AREQ | ZNP_ZDO) && frame->cmd1 == ZNP_SIMPLE_DESC_RSP) {
        endpoint_descriptor(radio, frame);
        return;
    }
    if (radio->stage != ZH_RADIO_READY)
        return;
    if (frame->cmd0 == (MT_AREQ | ZNP_ZDO)) {
        if (frame->cmd1 == ZNP_ANNOUNCE && frame->length == 13) {
            char ieee[17];
            zh_ieee_format(ieee, frame->data + 4);
            uint16_t address = mt_get16(frame->data + 2);
            struct zh_node *known = zh_node_find(radio->registry, ieee);
            if (!address || address >= 0xfff8 ||
                (radio->join_state != ZH_JOIN_OPEN && (!known || known->admission == ZH_PAIR_AGAIN)))
                return;
            struct zh_node *node = zh_node_join(radio->registry, ieee, address,
                radio->config.simulated);
            if (node) {
                if (radio->leave_node == node && radio->leave_address != address)
                    radio->leave_node = NULL;
                node->last_seen_ms = radio->wall_ms;
                node->dirty = true;
            }
        } else if (frame->cmd1 == ZNP_LEAVE_RSP && frame->length == 3 && radio->leave_node &&
            mt_get16(frame->data) == radio->leave_address) {
            struct zh_node *node = radio->leave_node;
            radio->leave_node = NULL;
            if (!frame->data[2] && zh_node_address(radio->registry, radio->leave_address) == node)
                leave_confirmed(radio, node);
        } else if (frame->cmd1 == ZNP_LEAVE_IND && frame->length == 13 && !frame->data[12]) {
            char ieee[17];
            zh_ieee_format(ieee, frame->data + 2);
            struct zh_node *node = zh_node_find(radio->registry, ieee);
            if (node && node->short_address == mt_get16(frame->data))
                leave_confirmed(radio, node);
        } else if (frame->cmd1 == ZNP_ACTIVE_EP_RSP || frame->cmd1 == ZNP_SIMPLE_DESC_RSP) {
            zdo_interview(radio, frame);
        }
    } else if (frame->cmd0 == (MT_AREQ | ZNP_AF)) {
        if (frame->cmd1 == ZNP_AF_INCOMING)
            af_incoming(radio, frame);
        else if (frame->cmd1 == ZNP_AF_CONFIRM && frame->length == 3 &&
            frame->data[1] == ZH_ENDPOINT && radio->confirm_node &&
            frame->data[2] == radio->enroll_transaction) {
            if (!frame->data[0] && !zh_node_blocked(radio->confirm_node)) {
                radio->confirm_node->interview = ZH_READY;
                radio->confirm_node->dirty = true;
            }
            radio->confirm_node = NULL;
        }
    }
}

static void drive_serial(struct zh_radio *radio)
{
    if (radio->outgoing_used) {
        ssize_t sent = write(radio->fd, radio->outgoing + radio->outgoing_offset,
            radio->outgoing_used - radio->outgoing_offset);
        if (sent > 0) {
            radio->outgoing_offset += (size_t)sent;
            if (radio->outgoing_offset == radio->outgoing_used)
                radio->outgoing_used = radio->outgoing_offset = 0;
        } else if (sent < 0 && errno != EAGAIN && errno != EINTR) {
            failure(radio, "serial write failed");
            return;
        }
    }
    for (unsigned i = 0; i < 16 && radio->link.online; ++i) {
        uint8_t input[512];
        ssize_t count = read(radio->fd, input, sizeof(input));
        if (count > 0)
            mt_link_feed(&radio->link, input, (size_t)count);
        else {
            if (!count || (errno != EAGAIN && errno != EINTR))
                failure(radio, "serial link lost");
            break;
        }
    }
}

void zh_radio_init(struct zh_radio *radio, const struct zh_serial_config *cfg,
    struct zh_registry *registry, void (*observation)(void *, struct zh_node *, bool, bool),
    void *context)
{
    memset(radio, 0, sizeof(*radio));
    radio->config = *cfg;
    radio->registry = registry;
    radio->fd = -1;
    radio->permit_request = -1;
    radio->backoff = 250;
    radio->observation = observation;
    radio->context = context;
    radio->link.context = radio;
    radio->link.send = send_frame;
    radio->link.indication = indication;
    radio->link.indication_context = radio;
}

void zh_radio_close(struct zh_radio *radio)
{
    failure(radio, "radio stopped");
}

void zh_radio_tick(struct zh_radio *radio, uint64_t now, int64_t wall)
{
    radio->now = now;
    radio->wall_ms = wall;
    if (!radio->link.online) {
        if (now < radio->next_open)
            return;
        if (radio->config.simulated) {
            const struct zh_node *contact = zh_node_find(radio->registry, "00124b0000000001");
            const struct zh_node *motion = zh_node_find(radio->registry, "00124b0000000002");
            unsigned known = contact && contact->admission != ZH_PAIR_AGAIN && !contact->leave_confirmed ? 1u : 0u;
            if (motion && motion->admission != ZH_PAIR_AGAIN && !motion->leave_confirmed)
                known |= 2u;
            znp_sim_connect(&radio->simulator, (unsigned)radio->config.simulation_period_ms, known);
        } else {
            radio->fd = zh_serial_open(&radio->config);
            if (radio->fd < 0) {
                failure(radio, strerror(errno));
                return;
            }
        }
        mt_link_connect(&radio->link);
        radio->stage = ZH_RADIO_VERSION;
    }
    if (radio->config.simulated) {
        znp_sim_tick(&radio->simulator, now);
        for (unsigned i = 0; i < 128 && radio->link.online; ++i) {
            uint8_t input[32];
            size_t count = znp_sim_read(&radio->simulator, input, sizeof(input));
            if (!count)
                break;
            mt_link_feed(&radio->link, input, count);
        }
    } else {
        drive_serial(radio);
    }
    if (!radio->link.online)
        return;
    mt_link_tick(&radio->link, now);
    if (!radio->link.online) {
        failure(radio, "radio request timed out");
        return;
    }
    if (radio->endpoint_deadline && now >= radio->endpoint_deadline) {
        failure(radio, "coordinator endpoint check timed out");
        return;
    }
    if (radio->permit_deadline && now >= radio->permit_deadline) {
        failure(radio, "permit-join confirmation timed out");
        return;
    }
    if (radio->join_until && now >= radio->join_until && radio->join_state == ZH_JOIN_OPEN) {
        radio->permit_request = 0;
        radio->join_state = ZH_JOIN_CLOSING;
    }
    if (radio->link.reply)
        return;
    if (radio->stage < ZH_RADIO_CLOSE) {
        bootstrap(radio);
        return;
    }
    if (radio->permit_request >= 0 && !radio->permit_deadline) {
        permit_send(radio);
        return;
    }
    if (radio->stage != ZH_RADIO_READY || radio->waiting_until > now)
        return;
    if (radio->waiting_until)
        radio->waiting_until = 0;
    if (radio->leave_node && now >= radio->leave_deadline)
        radio->leave_node = NULL;
    if (radio->enroll_node) {
        struct zh_node *node = radio->enroll_node;
        radio->enroll_node = NULL;
        unsigned zone = (unsigned)(node - radio->registry->nodes);
        uint8_t response[] = {0x11, radio->enroll_sequence, 0, 0, (uint8_t)zone};
        int transaction = zh_node_blocked(node) ? -1 :
            zcl_send(radio, node, ZH_IAS, response, sizeof(response));
        if (transaction >= 0) {
            radio->confirm_node = node;
            radio->enroll_transaction = (uint8_t)transaction;
        }
        return;
    }
    for (size_t i = 0; i < radio->registry->count; ++i) {
        size_t index = radio->next_node++ % radio->registry->count;
        struct zh_node *node = &radio->registry->nodes[index];
        if (!node->joined)
            continue;
        if (zh_node_blocked(node)) {
            if (!radio->leave_node && now >= node->leave_after) {
                request_leave(radio, node);
                return;
            }
        } else if (node->interview != ZH_READY && now >= node->interview_after) {
            interview_request(radio, node);
            return;
        }
    }
}

const char *zh_radio_status(const struct zh_radio *radio)
{
    switch (radio->stage) {
    case ZH_RADIO_READY: return "ready";
    case ZH_RADIO_DOWN: return "disconnected";
    case ZH_RADIO_MISMATCH: return "network_mismatch";
    case ZH_RADIO_FORM_PREFLIGHT:
    case ZH_RADIO_FORM_NV:
    case ZH_RADIO_FORM_CHANNEL:
    case ZH_RADIO_FORM_START: return "forming";
    default: return radio->formation_sent ? "forming" :
        radio->initialization_sent && radio->stage == ZH_RADIO_NETWORK ? "resuming" :
        "initializing";
    }
}

const char *zh_join_status(const struct zh_radio *radio)
{
    static const char *const names[] = {"unknown", "closed", "opening", "open", "closing", "failed"};
    return names[radio->join_state];
}
