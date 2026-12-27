#ifndef ZH_MT_H
#define ZH_MT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { MT_MAX_PAYLOAD = 250, MT_MAX_FRAME = MT_MAX_PAYLOAD + 5 };
enum { MT_SREQ = 0x20, MT_AREQ = 0x40, MT_SRSP = 0x60 };

struct mt_frame {
    uint8_t cmd0;
    uint8_t cmd1;
    size_t length;
    uint8_t data[MT_MAX_PAYLOAD];
};

struct mt_parser {
    uint8_t bytes[MT_MAX_FRAME];
    size_t used;
    unsigned invalid;
};

typedef void (*mt_receive_fn)(void *, const struct mt_frame *);
typedef bool (*mt_send_fn)(void *, const uint8_t *, size_t);
typedef void (*mt_reply_fn)(void *, const struct mt_frame *);

struct mt_link {
    struct mt_parser parser;
    void *context;
    mt_send_fn send;
    mt_receive_fn indication;
    void *indication_context;
    mt_reply_fn reply;
    void *reply_context;
    uint64_t deadline;
    uint8_t expected_cmd0;
    uint8_t expected_cmd1;
    bool online;
};

size_t mt_encode(const struct mt_frame *, uint8_t bytes[MT_MAX_FRAME]);
void mt_feed(struct mt_parser *, const uint8_t *, size_t, mt_receive_fn, void *);
void mt_link_connect(struct mt_link *);
void mt_link_disconnect(struct mt_link *);
void mt_link_feed(struct mt_link *, const uint8_t *, size_t);
bool mt_link_request(struct mt_link *, const struct mt_frame *, uint64_t deadline,
    mt_reply_fn, void *);
void mt_link_tick(struct mt_link *, uint64_t now);

static inline uint16_t mt_get16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static inline void mt_put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

#endif
