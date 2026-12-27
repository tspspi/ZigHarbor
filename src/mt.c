#include "mt.h"

#include <string.h>

#define MT_SOF 0xfe

#ifndef ZH_EVA
/*@ requires \valid_read(bytes + (0 .. count - 1));
    assigns \nothing;
    ensures \result == mt_xor(bytes, count);
*/
#endif
static uint8_t checksum(const uint8_t *bytes, size_t count)
{
    uint8_t sum = 0;
#ifndef ZH_EVA
    /*@ loop invariant 0 <= i <= count;
        loop invariant sum == mt_xor(bytes, i);
        loop assigns i, sum;
        loop variant count - i;
    */
#endif
    for (size_t i = 0; i < count; ++i)
        sum ^= bytes[i];
    return sum;
}

/*@ requires \valid(dest + (0 .. length - 1));
    requires \valid_read(source + (0 .. length - 1));
    requires \separated(dest + (0 .. length - 1), source + (0 .. length - 1));
    assigns dest[0 .. length - 1];
    ensures \forall integer i; 0 <= i < length ==> dest[i] == \old(source[i]);
*/
static void copy_payload(uint8_t *dest, const uint8_t *source, size_t length)
{
    /*@ loop invariant 0 <= i <= length;
        loop invariant \forall integer j; 0 <= j < i ==> dest[j] == \at(source[j], Pre);
        loop assigns i, dest[0 .. length - 1];
        loop variant length - i;
    */
    for (size_t i = 0; i < length; ++i)
        dest[i] = source[i];
}

size_t mt_encode(const struct mt_frame *frame, uint8_t bytes[MT_MAX_FRAME])
{
    size_t length = frame->length;
    if (length > MT_MAX_PAYLOAD)
        return 0;
    uint8_t cmd0 = frame->cmd0, cmd1 = frame->cmd1;
    copy_payload(bytes + 4, frame->data, length);
    bytes[0] = MT_SOF;
    bytes[1] = (uint8_t)length;
    bytes[2] = cmd0;
    bytes[3] = cmd1;
    uint8_t fcs = checksum(bytes + 1, length + 3);
#ifndef ZH_EVA
    /*@ assert fcs == mt_xor(bytes + 1, length + 3); */
    /*@ assert \separated(bytes + (4 + length), bytes + (1 .. 3 + length)); */
#endif
    bytes[4 + length] = fcs;
    return length + 5;
}

#ifndef ZH_EVA
/*@ requires \valid(parser);
    requires count <= parser->used <= MT_MAX_FRAME;
    assigns parser->used, parser->bytes[0 .. parser->used - count - 1];
    ensures parser->used == \old(parser->used) - count;
    ensures \forall integer i; 0 <= i < parser->used ==>
              parser->bytes[i] == \old(parser->bytes[count+i]);
*/
#endif
static void consume(struct mt_parser *parser, size_t count)
{
    if (!count)
        return;
    parser->used -= count;
#ifndef ZH_EVA
    /*@ loop invariant 0 <= i <= parser->used;
        loop invariant \forall integer j; 0 <= j < i ==>
          parser->bytes[j] == \at(parser->bytes[count+j], Pre);
        loop invariant \forall integer j; i <= j < \at(parser->used, Pre) ==>
          parser->bytes[j] == \at(parser->bytes[j], Pre);
        loop assigns i, parser->bytes[0 .. parser->used - 1];
        loop variant parser->used - i;
    */
#endif
    for (size_t i = 0; i < parser->used; ++i)
        parser->bytes[i] = parser->bytes[count + i];
}

void mt_feed(struct mt_parser *parser, const uint8_t *data, size_t size,
    mt_receive_fn receive, void *context)
{
    for (size_t i = 0; i < size; ++i) {
        parser->bytes[parser->used++] = data[i];
        while (parser->used) {
            uint8_t *start = memchr(parser->bytes, MT_SOF, parser->used);
            if (!start) {
                parser->used = 0;
                break;
            }
            consume(parser, (size_t)(start - parser->bytes));
            if (parser->used < 2)
                break;
            size_t length = parser->bytes[1];
            if (length <= MT_MAX_PAYLOAD && parser->used < length + 5)
                break;
            if (length > MT_MAX_PAYLOAD || checksum(parser->bytes + 1, length + 4)) {
                ++parser->invalid;
                consume(parser, 1);
                continue;
            }

            struct mt_frame frame = {
                .cmd0 = parser->bytes[2], .cmd1 = parser->bytes[3], .length = length
            };
            memcpy(frame.data, parser->bytes + 4, length);
            consume(parser, length + 5);
            receive(context, &frame);
        }
    }
}

void mt_link_connect(struct mt_link *link)
{
    link->parser.used = 0;
    link->online = true;
}

void mt_link_disconnect(struct mt_link *link)
{
    mt_reply_fn reply = link->reply;
    void *context = link->reply_context;
    link->online = false;
    link->parser.used = 0;
    link->reply = NULL;
    if (reply)
        reply(context, NULL);
}

static void dispatch(void *context, const struct mt_frame *frame)
{
    struct mt_link *link = context;
    if (!link->online)
        return;
    if ((frame->cmd0 & 0xe0) == MT_AREQ) {
        if (link->indication)
            link->indication(link->indication_context, frame);
        return;
    }
    if (link->reply && frame->cmd0 == link->expected_cmd0 &&
        frame->cmd1 == link->expected_cmd1) {
        mt_reply_fn reply = link->reply;
        link->reply = NULL;
        reply(link->reply_context, frame);
    }
}

void mt_link_feed(struct mt_link *link, const uint8_t *bytes, size_t size)
{
    if (link->online)
        mt_feed(&link->parser, bytes, size, dispatch, link);
}

bool mt_link_request(struct mt_link *link, const struct mt_frame *frame,
    uint64_t deadline, mt_reply_fn reply, void *context)
{
    if (!link->online || link->reply || !reply || (frame->cmd0 & 0xe0) != MT_SREQ)
        return false;
    uint8_t bytes[MT_MAX_FRAME];
    size_t size = mt_encode(frame, bytes);
    if (!size || !link->send(link->context, bytes, size))
        return false;
    link->expected_cmd0 = (frame->cmd0 & 0x1f) | MT_SRSP;
    link->expected_cmd1 = frame->cmd1;
    link->reply = reply;
    link->reply_context = context;
    link->deadline = deadline;
    return true;
}

void mt_link_tick(struct mt_link *link, uint64_t now)
{
    if (link->online && link->reply && now >= link->deadline)
        mt_link_disconnect(link);
}
