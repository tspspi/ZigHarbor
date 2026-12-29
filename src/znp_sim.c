#include "znp.h"

#include <string.h>

static const uint8_t coordinator[] = {0, 0, 0, 0, 0, 0x4b, 0x12, 0};
static const uint8_t devices[][8] = {
    {1, 0, 0, 0, 0, 0x4b, 0x12, 0},
    {2, 0, 0, 0, 0, 0x4b, 0x12, 0}
};

static void enqueue(struct znp_sim *sim, uint8_t cmd0, uint8_t cmd1,
    const uint8_t *data, size_t size)
{
    if (sim->pending == sizeof(sim->queue) / sizeof(*sim->queue) ||
        size > MT_MAX_PAYLOAD) {
        sim->overflow = true;
        return;
    }
    struct mt_frame frame = {.cmd0 = cmd0, .cmd1 = cmd1, .length = size};
    if (size)
        memcpy(frame.data, data, size);
    size_t i = (sim->first + sim->pending++) % (sizeof(sim->queue) / sizeof(*sim->queue));
    struct znp_sim_frame *queued = &sim->queue[i];
    queued->size = mt_encode(&frame, queued->bytes);
    queued->offset = 0;
}

static void announce(struct znp_sim *sim, unsigned index)
{
    uint8_t event[13] = {0};
    mt_put16(event, (uint16_t)(0x1001 + index));
    mt_put16(event + 2, (uint16_t)(0x1001 + index));
    memcpy(event + 4, devices[index], 8);
    event[12] = 0x80;
    enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_ANNOUNCE, event, sizeof(event));
}

static int device_index(uint16_t address)
{
    return address >= 0x1001 && address <= 0x1002 ? address - 0x1001 : -1;
}

static void incoming(struct znp_sim *sim, unsigned index, uint16_t cluster,
    const uint8_t *zcl, size_t size)
{
    uint8_t message[MT_MAX_PAYLOAD] = {0};
    mt_put16(message + 2, cluster);
    mt_put16(message + 4, (uint16_t)(0x1001 + index));
    message[6] = 1;
    message[7] = ZH_ENDPOINT;
    message[9] = 200;
    message[10] = 1;
    message[15] = sim->sequence++;
    message[16] = (uint8_t)size;
    memcpy(message + 17, zcl, size);
    size_t length = size + 17;
    if (sim->incoming_trailer) {
        mt_put16(message + length, (uint16_t)(0x1001 + index));
        message[length + 2] = 29;
        length += 3;
    }
    enqueue(sim, MT_AREQ | ZNP_AF, ZNP_AF_INCOMING, message, length);
}

static void zdo(struct znp_sim *sim, const struct mt_frame *request)
{
    uint8_t cmd = request->cmd1;
    uint8_t status = 0;
    if (cmd == ZNP_NWK_INFO && !request->length) {
        uint8_t network[24] = {0};
        network[2] = sim->network_active ? ZNP_DEV_COORD : ZNP_DEV_INIT;
        bool identity_ready = sim->network_active && sim->now >= sim->identity_ready_at;
        bool placeholder = !sim->network_saved && sim->idle_ieee_placeholder;
        mt_put16(network + 3, identity_ready ? sim->pan_id : placeholder ? 65534 : 65535);
        if (placeholder)
            memcpy(network + 7, coordinator, 8);
        if (identity_ready) {
            memcpy(network + 7, sim->extended_pan, 8);
            network[23] = (uint8_t)sim->channel;
        }
        enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, network, sizeof(network));
        return;
    }
    if (cmd == ZNP_PERMIT_JOIN && request->length == 5 && sim->registered && sim->network_active) {
        enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, &status, 1);
        uint8_t response[3] = {0};
        enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_PERMIT_JOIN_RSP, response, sizeof(response));
        unsigned duration = request->data[3];
        sim->join_until = duration ? sim->now + duration * UINT64_C(1000) : 0;
        if (duration) {
            for (unsigned i = 0; i < 2; ++i) {
                if (!(sim->joined & (1u << i))) {
                    sim->joined |= 1u << i;
                    announce(sim, i);
                }
            }
        } else if (sim->announce_again) {
            for (unsigned i = 0; i < 2; ++i)
                if (sim->joined & (1u << i))
                    announce(sim, i);
            sim->announce_again = false;
        }
        return;
    }
    if (cmd == ZNP_LEAVE && request->length == 11) {
        int index = device_index(mt_get16(request->data));
        if (index < 0 || !(sim->joined & (1u << index)) ||
            memcmp(request->data + 2, devices[index], 8) || request->data[10]) {
            status = 2;
        } else {
            sim->joined &= ~(1u << index);
            if (index)
                sim->configured = 0;
            else
                sim->enrolled = 0;
        }
        enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, &status, 1);
        if (!status) {
            uint8_t response[3] = {request->data[0], request->data[1], 0};
            enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_LEAVE_RSP, response, sizeof(response));
        }
        return;
    }
    if (cmd == ZNP_SIMPLE_DESC && request->length == 5 &&
        !mt_get16(request->data) && !mt_get16(request->data + 2) &&
        request->data[4] == ZH_ENDPOINT && sim->registered) {
        const uint8_t descriptor[] = {
            0, 0, 0, 0, 0, 16, ZH_ENDPOINT, 4, 1, 0, 0, 0,
            2, 0, 5, 6, 4, 2, 0, 5, 6, 4
        };
        enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, &status, 1);
        enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_SIMPLE_DESC_RSP, descriptor, sizeof(descriptor));
        return;
    }
    if ((cmd == ZNP_ACTIVE_EP || cmd == ZNP_SIMPLE_DESC) && request->length >= 4) {
        uint16_t address = mt_get16(request->data);
        int device = device_index(address);
        if (device >= 0 && (sim->joined & (1u << (unsigned)device))) {
            uint8_t indication[16] = {0};
            mt_put16(indication, address);
            mt_put16(indication + 3, address);
            enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, &status, 1);
            if (cmd == ZNP_ACTIVE_EP) {
                indication[5] = 1;
                indication[6] = 1;
                enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_ACTIVE_EP_RSP, indication, 7);
            } else if (request->length == 5 && request->data[4] == 1) {
                indication[5] = 10;
                indication[6] = 1;
                mt_put16(indication + 7, 0x0104);
                mt_put16(indication + 9, device ? 0x0107 : 0x0402);
                indication[12] = 1;
                mt_put16(indication + 13, device ? ZH_OCCUPANCY : ZH_IAS);
                enqueue(sim, MT_AREQ | ZNP_ZDO, ZNP_SIMPLE_DESC_RSP, indication, 16);
            }
            return;
        }
    }
    status = 2;
    enqueue(sim, MT_SRSP | ZNP_ZDO, cmd, &status, 1);
}

static void af(struct znp_sim *sim, const struct mt_frame *request)
{
    uint8_t status = 2;
    if (request->cmd1 == ZNP_AF_REGISTER && request->length >= 9 && !sim->registered) {
        sim->registered = true;
        status = 0;
    }
    if (request->cmd1 != ZNP_AF_DATA || request->length < 10 ||
        request->length != (size_t)request->data[9] + 10) {
        enqueue(sim, MT_SRSP | ZNP_AF, request->cmd1, &status, 1);
        return;
    }
    int index = device_index(mt_get16(request->data));
    if (index >= 0 && request->data[9] >= 3 && (sim->joined & (1u << (unsigned)index)))
        status = 0;
    enqueue(sim, MT_SRSP | ZNP_AF, request->cmd1, &status, 1);
    if (status)
        return;

    uint16_t cluster = mt_get16(request->data + 4);
    const uint8_t *data = request->data + 10;
    uint8_t confirm[3] = {0, request->data[3], request->data[6]};
    enqueue(sim, MT_AREQ | ZNP_AF, ZNP_AF_CONFIRM, confirm, sizeof(confirm));
    if (index == 0 && cluster == ZH_IAS && data[2] == 0x00 && data[0] == 0x10) {
        uint8_t reply[] = {0x18, data[1], 0x01, 1, 0, 0, 0x31, 0x15, 0};
        incoming(sim, 0, cluster, reply, sizeof(reply));
    } else if (index == 0 && cluster == ZH_IAS && data[2] == 0x02) {
        uint8_t reply[] = {0x18, data[1], 0x04, 0};
        uint8_t enroll[] = {0x19, sim->sequence++, 1, 0x15, 0, 0x4b, 0};
        incoming(sim, 0, cluster, reply, sizeof(reply));
        incoming(sim, 0, cluster, enroll, sizeof(enroll));
    } else if (index == 0 && cluster == ZH_IAS && data[0] == 0x11 &&
        data[2] == 0 && request->data[9] == 5 && data[3] == 0) {
        sim->enrolled |= 1u;
    } else if (index == 1 && cluster == ZH_OCCUPANCY && data[2] == 0x06) {
        sim->configured |= 2u;
        uint8_t reply[] = {0x18, data[1], 0x07, 0};
        incoming(sim, 1, cluster, reply, sizeof(reply));
    }
}

static uint32_t get32(const uint8_t *bytes)
{
    return (uint32_t)mt_get16(bytes) | (uint32_t)mt_get16(bytes + 2) << 16;
}

static int nv_write(struct znp_sim *sim, const struct mt_frame *request)
{
    const uint8_t *data = request->data;
    if (request->length < 4 || data[2] || (size_t)data[3] + 4 != request->length ||
        sim->network_saved)
        return 0;
    uint8_t size = data[3];
    switch (mt_get16(data)) {
    case ZNP_NV_DIRECT_CALLBACK:
        if (size != 1 || data[4] != 1) return 0;
        sim->direct_callbacks = true;
        break;
    case ZNP_NV_CHANNEL_LIST:
        if (size != 4) return 0;
        sim->configured_mask = get32(data + 4);
        break;
    case ZNP_NV_PAN_ID:
        if (size != 2) return 0;
        sim->configured_pan_id = mt_get16(data + 4);
        break;
    case ZNP_NV_EXTENDED_PAN:
        if (size != 8) return 0;
        memcpy(sim->configured_pan, data + 4, 8);
        break;
    case ZNP_NV_APS_EXTENDED_PAN:
        if (size != 8) return 0;
        memcpy(sim->aps_pan, data + 4, 8);
        break;
    case ZNP_NV_PRECONFIGURED_KEYS:
        if (size != 1 || data[4] != 0) return 0;
        sim->distribution = true;
        break;
    case ZNP_NV_NETWORK_KEY: {
        static const uint8_t zero[16] = {0};
        if (size != 16 || !memcmp(data + 4, zero, sizeof(zero))) return 0;
        sim->new_key = true;
        break;
    }
    default:
        return 0;
    }
    ++sim->nv_writes;
    return 1;
}

static void app_config(struct znp_sim *sim, const struct mt_frame *request)
{
    uint8_t status = 2;
    if (request->cmd1 == ZNP_BDB_CHANNEL && request->length == 5 && !sim->network_saved) {
        if (request->data[0])
            sim->primary_mask = get32(request->data + 1);
        else
            sim->secondary_mask = get32(request->data + 1);
        status = 0;
    } else if (request->cmd1 == ZNP_BDB_START && request->length == 1) {
        if (request->data[0] == ZNP_BDB_INITIALIZE) {
            sim->network_active = sim->network_saved;
            status = 0;
        } else if (request->data[0] == ZNP_BDB_FORMATION) {
            ++sim->formation_requests;
            unsigned channel = 11;
            while (channel <= 26 && sim->primary_mask != (UINT32_C(1) << channel))
                ++channel;
            if (!sim->network_saved && !sim->secondary_mask && channel <= 26 &&
                sim->configured_mask == sim->primary_mask && sim->configured_pan_id &&
                sim->configured_pan_id != 65535 && sim->direct_callbacks &&
                !memcmp(sim->configured_pan, sim->aps_pan, 8) && sim->distribution &&
                sim->new_key) {
                memcpy(sim->extended_pan, sim->configured_pan, 8);
                sim->pan_id = sim->configured_pan_id;
                sim->channel = channel;
                sim->network_saved = sim->network_active = true;
                sim->identity_ready_at = sim->now + 500;
                status = 0;
            }
        }
    }
    enqueue(sim, MT_SRSP | ZNP_APP_CNF, request->cmd1, &status, 1);
}

static void receive(void *context, const struct mt_frame *request)
{
    struct znp_sim *sim = context;
    if (request->cmd0 == (MT_SREQ | ZNP_SYS)) {
        const uint8_t version[] = {2, 1, 3, 0, 0, 0, 0, 0, 0};
        if (request->cmd1 == ZNP_VERSION)
            enqueue(sim, MT_SRSP | ZNP_SYS, request->cmd1, version, sizeof(version));
        else if (request->cmd1 == ZNP_GET_EXTADDR)
            enqueue(sim, MT_SRSP | ZNP_SYS, request->cmd1, coordinator, sizeof(coordinator));
        else if (request->cmd1 == ZNP_OSAL_NV_READ && request->length == 3) {
            uint16_t id = mt_get16(request->data);
            uint8_t reply[10] = {2, 0};
            if (id == ZNP_NV_LOGICAL_TYPE || id == ZNP_NV_STARTUP_OPTION) {
                reply[0] = 0;
                reply[1] = 1;
            } else if (id == ZNP_NV_PAN_ID) {
                reply[0] = 0;
                reply[1] = 2;
                mt_put16(reply + 2, sim->configured_pan_id ? sim->configured_pan_id : 0xffff);
            } else if (id == ZNP_NV_APS_EXTENDED_PAN) {
                reply[0] = 0;
                reply[1] = 8;
                memcpy(reply + 2, sim->aps_pan, 8);
            }
            enqueue(sim, MT_SRSP | ZNP_SYS, request->cmd1, reply, (size_t)reply[1] + 2);
        } else if (request->cmd1 == ZNP_OSAL_NV_WRITE) {
            uint8_t status = nv_write(sim, request) ? 0 : 2;
            enqueue(sim, MT_SRSP | ZNP_SYS, request->cmd1, &status, 1);
        }
    } else if (request->cmd0 == (MT_SREQ | ZNP_APP_CNF)) {
        app_config(sim, request);
    } else if (request->cmd0 == (MT_SREQ | ZNP_ZDO)) {
        zdo(sim, request);
    } else if (request->cmd0 == (MT_SREQ | ZNP_AF)) {
        af(sim, request);
    }
}

void znp_sim_connect(struct znp_sim *sim, unsigned period, unsigned known_devices)
{
    memset(sim, 0, sizeof(*sim));
    sim->period = period;
    sim->joined = known_devices;
    sim->announce_again = true;
    sim->network_active = sim->network_saved = true;
    sim->channel = 15;
    sim->pan_id = 0x5a48;
    memcpy(sim->extended_pan, coordinator, 8);
}

void znp_sim_blank(struct znp_sim *sim)
{
    sim->network_active = sim->network_saved = false;
}

void znp_sim_power_cycle(struct znp_sim *sim)
{
    sim->network_active = sim->registered = false;
    sim->first = sim->pending = sim->join_until = 0;
    sim->parser = (struct mt_parser){0};
    sim->announce_again = true;
}

bool znp_sim_send(struct znp_sim *sim, const uint8_t *data, size_t size)
{
    mt_feed(&sim->parser, data, size, receive, sim);
    return !sim->overflow;
}

size_t znp_sim_read(struct znp_sim *sim, uint8_t *data, size_t size)
{
    if (!sim->pending)
        return 0;
    struct znp_sim_frame *queued = &sim->queue[sim->first];
    if (size > 7)
        size = 7; /* Exercise the same incremental framing used by the UART. */
    if (size > queued->size - queued->offset)
        size = queued->size - queued->offset;
    memcpy(data, queued->bytes + queued->offset, size);
    queued->offset += size;
    if (queued->offset == queued->size) {
        --sim->pending;
        sim->first = (sim->first + 1) % (sizeof(sim->queue) / sizeof(*sim->queue));
    }
    return size;
}

void znp_sim_tick(struct znp_sim *sim, uint64_t now)
{
    sim->now = now;
    if (sim->join_until && now >= sim->join_until)
        sim->join_until = 0;
    if (sim->enrolled && now >= sim->next_report[0]) {
        sim->next_report[0] = now + sim->period;
        ++sim->cycle[0];
        uint8_t zone_status = (uint8_t)(sim->cycle[0] & 1);
        if (sim->cycle[0] == 2)
            zone_status |= 8;
        uint8_t zcl[] = {0x19, sim->sequence++, 0, zone_status, 0, 0, 1, 0, 0};
        incoming(sim, 0, ZH_IAS, zcl, sizeof(zcl));
        if (sim->cycle[0] <= 2) {
            uint8_t battery[] = {0x18, sim->sequence++, 0x0a, 0x20, 0, 0x20, 30,
                0x21, 0, 0x20, 69};
            incoming(sim, 0, ZH_POWER, battery, sizeof(battery));
        }
    }
    if (sim->configured && now >= sim->next_report[1]) {
        sim->next_report[1] = now + sim->period;
        ++sim->cycle[1];
        uint8_t zcl[] = {0x18, sim->sequence++, 0x0a, 0, 0, 0x18, (uint8_t)(sim->cycle[1] & 1)};
        incoming(sim, 1, ZH_OCCUPANCY, zcl, sizeof(zcl));
        if (sim->cycle[1] == 2 || sim->cycle[1] == 3) {
            uint8_t battery[] = {0x18, sim->sequence++, 0x0a, 0x3e, 0, 0x1b,
                (uint8_t)(sim->cycle[1] == 2), 0, 0, 0};
            incoming(sim, 1, ZH_POWER, battery, sizeof(battery));
        }
    }
}
