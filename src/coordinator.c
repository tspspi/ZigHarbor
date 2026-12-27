#include "coordinator.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/*@ requires 0 <= value <= 15;
    assigns \nothing;
    ensures zh_hex_digit(\result) && zh_hex_value(\result) == value;
*/
static char hex_digit(unsigned value)
{
    return (char)(value < 10 ? '0' + value : 'a' + value - 10);
}

void zh_ieee_format(char out[17], const uint8_t bytes[8])
{
    /*@ loop invariant 0 <= i <= 8;
        loop invariant \forall integer j; 0 <= j < i ==>
          zh_hex_digit(out[2*j]) && zh_hex_digit(out[2*j+1]);
        loop invariant \forall integer j; 0 <= j < i ==>
          16 * zh_hex_value(out[2*j]) + zh_hex_value(out[2*j+1]) == bytes[7-j];
        loop assigns i, out[0 .. 15];
        loop variant 8 - i;
    */
    for (unsigned i = 0; i < 8; ++i) {
        uint8_t value = bytes[7 - i];
        out[2 * i] = hex_digit(value / 16);
        out[2 * i + 1] = hex_digit(value % 16);
    }
    out[16] = 0;
}

/*@ requires zh_hex_digit(ch);
    assigns \nothing;
    ensures \result == zh_hex_value(ch);
    ensures 0 <= \result <= 15;
*/
static unsigned nibble(char ch)
{
    return ch >= 'a' ? (unsigned)(ch - 'a') + 10 : (unsigned)(ch - '0');
}

void zh_ieee_encode(uint8_t out[8], const char id[17])
{
    /*@ loop invariant 0 <= i <= 8;
        loop invariant \forall integer j; 0 <= j < i ==>
          out[7-j] == 16 * zh_hex_value(id[2*j]) + zh_hex_value(id[2*j+1]);
        loop assigns i, out[0 .. 7];
        loop variant 8 - i;
    */
    for (unsigned i = 0; i < 8; ++i)
        out[7 - i] = (uint8_t)(16 * nibble(id[2 * i]) + nibble(id[2 * i + 1]));
}

int zh_network_decode(const cJSON *root, struct zh_network_identity *identity)
{
    static const char *const keys[] = {
        "version", "coordinator", "extended_pan", "pan_id", "channel", "simulated", NULL
    };
    memset(identity, 0, sizeof(*identity));
    int version = 0, simulated = 0;
    if (!zh_json_keys(root, keys) ||
        !zh_json_int(root, "version", &version, 1, 1) || version != 1 ||
        !zh_json_string(root, "coordinator", identity->coordinator, sizeof(identity->coordinator)) ||
        !zh_json_string(root, "extended_pan", identity->extended_pan, sizeof(identity->extended_pan)) ||
        !zh_ieee_string(identity->coordinator) || !zh_ieee_string(identity->extended_pan) ||
        !zh_json_int(root, "pan_id", &identity->pan_id, 0, 65534) ||
        !zh_json_int(root, "channel", &identity->channel, 11, 26) ||
        !zh_field(root, "simulated") || !zh_json_bool(root, "simulated", &simulated))
        return 0;
    identity->simulated = simulated != 0;
    return 1;
}

int zh_network_load(int dir, const char *name, struct zh_network_identity *identity)
{
    cJSON *root = zh_json_read_at(dir, name);
    if (!root)
        return errno == ENOENT ? 0 : -1;
    int valid = zh_network_decode(root, identity);
    cJSON_Delete(root);
    return valid ? 1 : -1;
}

cJSON *zh_network_json(const struct zh_network_identity *identity)
{
    cJSON *root = cJSON_CreateObject();
    if (!root || !cJSON_AddNumberToObject(root, "version", 1) ||
        !cJSON_AddStringToObject(root, "coordinator", identity->coordinator) ||
        !cJSON_AddStringToObject(root, "extended_pan", identity->extended_pan) ||
        !cJSON_AddBoolToObject(root, "simulated", identity->simulated) ||
        (identity->channel &&
            (!cJSON_AddNumberToObject(root, "pan_id", identity->pan_id) ||
             !cJSON_AddNumberToObject(root, "channel", identity->channel)))) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

int zh_network_store(int dir, const char *name, const struct zh_network_identity *identity)
{
    cJSON *root = zh_network_json(identity);
    int ok = root && !zh_json_write_at(dir, name, root);
    cJSON_Delete(root);
    return ok;
}

int zh_network_matches(const struct zh_network_identity *expected,
    const struct zh_network_identity *current)
{
    return expected->simulated == current->simulated &&
        !strcmp(expected->coordinator, current->coordinator) &&
        !strcmp(expected->extended_pan, current->extended_pan);
}

int zh_network_random_key(uint8_t key[16])
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    size_t used = 0;
    while (used < 16) {
        ssize_t size = read(fd, key + used, 16 - used);
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            break;
        used += (size_t)size;
    }
    close(fd);
    return used == 16;
}
