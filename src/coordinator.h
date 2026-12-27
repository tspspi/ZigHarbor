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

/*@ predicate zh_hex_digit(integer ch) =
      '0' <= ch <= '9' || 'a' <= ch <= 'f';
    logic integer zh_hex_value(integer ch) =
      ch >= 'a' ? ch - 'a' + 10 : ch - '0';
*/

/*@ requires \valid(out + (0 .. 16));
    requires \valid_read(bytes + (0 .. 7));
    requires \separated(out + (0 .. 16), bytes + (0 .. 7));
    assigns out[0 .. 16];
    ensures out[16] == 0;
    ensures \forall integer i; 0 <= i < 8 ==>
      zh_hex_digit(out[2*i]) && zh_hex_digit(out[2*i+1]);
    ensures \forall integer i; 0 <= i < 8 ==>
      16 * zh_hex_value(out[2*i]) + zh_hex_value(out[2*i+1]) == bytes[7-i];
*/
void zh_ieee_format(char out[17], const uint8_t bytes[8]);

/*@ requires \valid(out + (0 .. 7));
    requires \valid_read(id + (0 .. 15));
    requires \separated(out + (0 .. 7), id + (0 .. 15));
    requires \forall integer i; 0 <= i < 16 ==> zh_hex_digit(id[i]);
    assigns out[0 .. 7];
    ensures \forall integer i; 0 <= i < 8 ==>
      out[7-i] == 16 * zh_hex_value(id[2*i]) + zh_hex_value(id[2*i+1]);
*/
void zh_ieee_encode(uint8_t out[8], const char id[17]);
int zh_network_decode(const cJSON *, struct zh_network_identity *);
int zh_network_load(int dir, const char *name, struct zh_network_identity *);
int zh_network_store(int dir, const char *name, const struct zh_network_identity *);
cJSON *zh_network_json(const struct zh_network_identity *);
int zh_network_matches(const struct zh_network_identity *, const struct zh_network_identity *);
int zh_network_random_key(uint8_t key[16]);

#endif
