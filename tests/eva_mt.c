#include "mt.h"

#include <__fc_builtin.h>
#include <assert.h>

static void count_frame(void *context, const struct mt_frame *frame)
{
    unsigned *count = context;
    assert(frame->length <= MT_MAX_PAYLOAD);
    ++*count;
}

static void framing(void)
{
    struct mt_parser parser = {0};
    uint8_t bytes[MT_MAX_FRAME];
    unsigned count = 0;
    struct mt_frame frame = {
        .cmd0 = MT_AREQ,
        .cmd1 = 0x45,
        .length = MT_MAX_PAYLOAD
    };

    size_t size = mt_encode(&frame, bytes);
    assert(size == MT_MAX_FRAME);
    mt_feed(&parser, bytes, 2, count_frame, &count);
    assert(parser.used == 2 && count == 0);
    mt_feed(&parser, bytes + 2, size - 2, count_frame, &count);
    assert(parser.used == 0 && count == 1);

    const uint8_t invalid[] = {0xfe, 251, 0x00, 0xfe, 0x00, 0x40, 0x45, 0x00};
    unsigned rejected = parser.invalid;
    mt_feed(&parser, invalid, sizeof(invalid), count_frame, &count);
    assert(parser.used == 0 && parser.invalid == rejected + 2);

    const uint8_t first = (uint8_t)Frama_C_interval(0, UINT8_MAX);
    mt_feed(&parser, &first, 1, count_frame, &count);
    assert(parser.used <= 1);

    frame.length = Frama_C_interval(0, MT_MAX_PAYLOAD);
    size = mt_encode(&frame, bytes);
    assert(size >= 5 && size <= MT_MAX_FRAME);
    frame.length = MT_MAX_PAYLOAD + 1;
    assert(mt_encode(&frame, bytes) == 0);
}

struct transaction {
    unsigned sent;
    unsigned replies;
    unsigned cancelled;
    unsigned indications;
};

static bool send_request(void *context, const uint8_t *bytes, size_t size)
{
    struct transaction *transaction = context;
    assert(size == 5 && bytes[0] == 0xfe && bytes[2] == MT_SREQ);
    ++transaction->sent;
    return true;
}

static void reply_received(void *context, const struct mt_frame *frame)
{
    struct transaction *transaction = context;
    if (frame) {
        assert(frame->cmd0 == MT_SRSP && frame->cmd1 == 0x02);
        ++transaction->replies;
    } else {
        ++transaction->cancelled;
    }
}

static void transactions(void)
{
    struct transaction transaction = {0};
    struct mt_link link = {
        .context = &transaction,
        .send = send_request,
        .indication = count_frame,
        .indication_context = &transaction.indications
    };
    const struct mt_frame request = {.cmd0 = MT_SREQ, .cmd1 = 0x02};
    const uint8_t indication[] = {0xfe, 0x00, MT_AREQ, 0x02, MT_AREQ ^ 0x02};
    const uint8_t response[] = {0xfe, 0x00, MT_SRSP, 0x02, MT_SRSP ^ 0x02};

    mt_link_connect(&link);
    assert(mt_link_request(&link, &request, 10, reply_received, &transaction));
    mt_link_feed(&link, indication, sizeof(indication));
    assert(transaction.indications == 1 && transaction.replies == 0);
    mt_link_feed(&link, response, sizeof(response));
    assert(transaction.replies == 1 && link.reply == NULL);

    assert(mt_link_request(&link, &request, 20, reply_received, &transaction));
    mt_link_tick(&link, 19);
    assert(link.online && transaction.cancelled == 0);
    mt_link_tick(&link, 20);
    assert(!link.online && transaction.cancelled == 1);
    mt_link_feed(&link, response, sizeof(response));
    assert(transaction.replies == 1);

    mt_link_connect(&link);
    assert(mt_link_request(&link, &request, 30, reply_received, &transaction));
    mt_link_feed(&link, response, sizeof(response));
    assert(transaction.sent == 3 && transaction.replies == 2);
}

int main(void)
{
    framing();
    transactions();
    return 0;
}
