#ifndef ZH_COORDINATOR_H
#define ZH_COORDINATOR_H

#include <stdbool.h>
#include <stdint.h>
#include "json.h"

struct zh_network_identity {
    char coordinator[17], extended_pan[17];
    int pan_id, channel;
    bool simulated;
};

void zh_ieee_format(char out[17], const uint8_t bytes[8]);
void zh_ieee_encode(uint8_t out[8], const char id[17]);
int zh_network_decode(const cJSON *, struct zh_network_identity *);
int zh_network_load(int dir, const char *name, struct zh_network_identity *);
int zh_network_store(int dir, const char *name, const struct zh_network_identity *);
cJSON *zh_network_json(const struct zh_network_identity *);
int zh_network_matches(const struct zh_network_identity *, const struct zh_network_identity *);
int zh_network_random_key(uint8_t key[16]);

#endif
