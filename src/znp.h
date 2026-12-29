#ifndef ZH_ZNP_H
#define ZH_ZNP_H

#include <stdint.h>
#include "mt.h"

enum {
    ZNP_SYS = 1, ZNP_AF = 4, ZNP_ZDO = 5, ZNP_APP_CNF = 15,
    ZNP_OSAL_NV_READ = 8, ZNP_OSAL_NV_WRITE = 9,
    ZNP_BDB_START = 5, ZNP_BDB_CHANNEL = 8,
    ZNP_BDB_INITIALIZE = 0, ZNP_BDB_FORMATION = 4,
    ZNP_NV_STARTUP_OPTION = 3, ZNP_NV_EXTENDED_PAN = 45,
    ZNP_NV_APS_EXTENDED_PAN = 71, ZNP_NV_NETWORK_KEY = 98,
    ZNP_NV_PRECONFIGURED_KEYS = 99, ZNP_NV_PAN_ID = 131, ZNP_NV_CHANNEL_LIST = 132,
    ZNP_NV_LOGICAL_TYPE = 135, ZNP_NV_DIRECT_CALLBACK = 143,
    ZNP_DEV_HOLD = 0, ZNP_DEV_INIT = 1, ZNP_DEV_COORD_STARTING = 8,
    ZNP_DEV_COORD = 9,
    ZNP_VERSION = 2, ZNP_GET_EXTADDR = 4, ZNP_RESET_IND = 0x80,
    ZNP_AF_REGISTER = 0, ZNP_AF_DATA = 1, ZNP_AF_CONFIRM = 0x80,
    ZNP_AF_INCOMING = 0x81,
    ZNP_ACTIVE_EP = 5, ZNP_SIMPLE_DESC = 4, ZNP_PERMIT_JOIN = 0x36,
    ZNP_LEAVE = 0x34, ZNP_LEAVE_RSP = 0xb4, ZNP_LEAVE_IND = 0xc9,
    ZNP_NWK_INFO = 0x50, ZNP_ACTIVE_EP_RSP = 0x85, ZNP_SIMPLE_DESC_RSP = 0x84,
    ZNP_PERMIT_JOIN_RSP = 0xb6, ZNP_ANNOUNCE = 0xc1,
    ZH_ENDPOINT = 1, ZH_POWER = 0x0001, ZH_IAS = 0x0500, ZH_OCCUPANCY = 0x0406
};

struct znp_sim_frame {
    uint8_t bytes[MT_MAX_FRAME];
    size_t size, offset;
};

struct znp_sim {
    struct mt_parser parser;
    struct znp_sim_frame queue[32];
    size_t first, pending;
    unsigned joined, enrolled, configured;
    uint64_t now, next_report[2], join_until, identity_ready_at;
    unsigned period, cycle[2];
    uint8_t sequence;
    uint8_t extended_pan[8], configured_pan[8], aps_pan[8];
    uint16_t pan_id, configured_pan_id;
    uint32_t primary_mask, secondary_mask, configured_mask;
    unsigned channel, formation_requests, nv_writes;
    bool registered, announce_again, overflow;
    bool network_active, network_saved, direct_callbacks, distribution, new_key;
    bool idle_ieee_placeholder, incoming_trailer;
};

void znp_sim_connect(struct znp_sim *, unsigned period, unsigned known_devices);
void znp_sim_blank(struct znp_sim *);
void znp_sim_power_cycle(struct znp_sim *);
bool znp_sim_send(struct znp_sim *, const uint8_t *, size_t);
size_t znp_sim_read(struct znp_sim *, uint8_t *, size_t);
void znp_sim_tick(struct znp_sim *, uint64_t now);

#endif
