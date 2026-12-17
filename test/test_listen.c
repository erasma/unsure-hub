// Host unit tests for src/listen.c.
//
//   gcc -std=gnu11 -Wall -Wextra -Werror -I src src/listen.c test/test_listen.c -o test_listen && ./test_listen
#include "listen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

#define PAN 0x3421
enum { BEACON = 0, DATA = 1, ACK = 2, COMMAND = 3 };

static const uint8_t FLAP[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
static const uint8_t HUB[8] = { 0x80, 0x1f, 0x12, 0xff, 0xfe, 0x0a, 0x0b, 0x0c };
static const uint8_t OTHER[8] = { 0xde, 0xad, 0xbe, 0xef, 0x00, 0x00, 0x00, 0x01 };

static uint8_t frame[127];

// A frame between two long addresses, as sent on air without its checksum.
static size_t unicast(unsigned type, uint16_t pan, const uint8_t *dst, const uint8_t *src,
                      const uint8_t *payload, size_t n)
{
    unsigned fcf = type | 0x20 | 0x40 | (3u << 10) | (3u << 14);
    size_t o = 0;
    frame[o++] = fcf & 0xff;
    frame[o++] = fcf >> 8;
    frame[o++] = 1;
    frame[o++] = pan & 0xff;
    frame[o++] = pan >> 8;
    memcpy(frame + o, dst, 8);
    o += 8;
    memcpy(frame + o, src, 8);
    o += 8;
    memcpy(frame + o, payload, n);
    return o + n;
}

// A beacon: no destination, the network of the source.
static size_t beacon(const uint8_t *src, const uint8_t *payload, size_t n)
{
    const uint8_t head[] = { 0x00, 0xc0, 1, PAN & 0xff, PAN >> 8 };
    memcpy(frame, head, sizeof head);
    memcpy(frame + sizeof head, src, 8);
    memcpy(frame + sizeof head + 8, payload, n);
    return sizeof head + 8 + n;
}

// A beacon request broadcast to every network.
static size_t broadcast_request(const uint8_t *src)
{
    const uint8_t head[] = { 0x03, 0xc8, 1, 0xff, 0xff, 0xff, 0xff, PAN & 0xff, PAN >> 8 };
    memcpy(frame, head, sizeof head);
    memcpy(frame + sizeof head, src, 8);
    frame[sizeof head + 8] = 0x07;
    frame[sizeof head + 9] = 0x2f;
    return sizeof head + 10;
}

static listen_frame_t from_flap(listen_t *l, unsigned type, const uint8_t *payload, size_t n)
{
    return listen_parse(l, frame, unicast(type, PAN, HUB, FLAP, payload, n), PAN, 0);
}

static listen_frame_t from_hub(listen_t *l, unsigned type, const uint8_t *payload, size_t n)
{
    return listen_parse(l, frame, unicast(type, PAN, FLAP, HUB, payload, n), PAN, 0);
}

// frame is evaluated once: parsing it changes what is known
#define EXPECT(frame_, who, text) do { listen_frame_t got = (frame_); \
        CHECK(got.from == (who) && !strcmp(got.tag, (text))); } while (0)

static void test_joining_is_logged_like_our_own_frames(void)
{
    listen_t l = { 0 };
    const uint8_t request[] = { 0x07, 0x2f }, answer[] = { 0xff, 0x4f, 0, 0, 0x7e, 0x02, 0 };
    listen_frame_t f = listen_parse(&l, frame, broadcast_request(FLAP), PAN, 0);
    EXPECT(f, LISTEN_FLAP, "beaconreq ");
    CHECK(f.len == 2 && !memcmp(f.payload, request, 2) && !f.report && !f.new_hub);

    f = listen_parse(&l, frame, beacon(HUB, answer, sizeof answer), PAN, 0);
    EXPECT(f, LISTEN_HUB, "txbeacon ");
    CHECK(f.len == sizeof answer && f.new_hub && l.count == 2 && !memcmp(l.peer[1].addr, HUB, 8) && l.peer[1].role == LISTEN_ROLE_HUB);

    const uint8_t assoc[] = { 0x01, 0x8e }, response[] = { 0x02, 0x01, 0x00, 0x00 };
    f = from_flap(&l, COMMAND, assoc, sizeof assoc);
    EXPECT(f, LISTEN_FLAP, "assoc ");
    CHECK(!f.report);    // an association request starts like a report
    f = from_hub(&l, COMMAND, response, sizeof response);
    EXPECT(f, LISTEN_HUB, "txassoc ");
    CHECK(!f.new_hub);

    const uint8_t start[] = { 0x13, 0x05 }, started[] = { 0x14, 0x01, 0x05, 0x00 };
    EXPECT(from_flap(&l, DATA, start, sizeof start), LISTEN_FLAP, "start ");
    EXPECT(from_hub(&l, DATA, started, sizeof started), LISTEN_HUB, "txstart ");
}

static void test_check_ins_reports_and_commands(void)
{
    listen_t l = { 0 };
    const uint8_t online[] = { 0x08, 0x10, 0x00, 0xbe, 12, 30 };
    const uint8_t sleep[] = { 0x0a, 0x20, 0x10 }, wake[] = { 0x09, 0x21, 0x11, 0x00 };
    const uint8_t command[] = { 0x01, 0x22, 0xa1, 0xb2, 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t ack[] = { 0x02, 0x11, 0x00 }, report[] = { 0x01, 0x12, 0xa1, 0xb2, 5, 6, 7 };
    const uint8_t data_ack[] = { 0x02, 0x23, 0x12, 0xff }, resync[] = { 0x0a, 0x13 };
    const uint8_t unheard[18] = { 0x0e };

    EXPECT(from_flap(&l, DATA, online, sizeof online), LISTEN_FLAP, "online ");
    EXPECT(from_hub(&l, DATA, sleep, sizeof sleep), LISTEN_HUB, "txsleep ");
    EXPECT(from_hub(&l, DATA, wake, sizeof wake), LISTEN_HUB, "txwake ");
    listen_frame_t f = from_hub(&l, DATA, command, sizeof command);
    EXPECT(f, LISTEN_HUB, "txcmd ");
    CHECK(!f.report && f.len == sizeof command);
    EXPECT(from_flap(&l, DATA, ack, sizeof ack), LISTEN_FLAP, "txcmd-ack ");
    EXPECT(from_flap(&l, DATA, ack, sizeof ack), LISTEN_FLAP, "ack ");    // only once

    f = from_flap(&l, DATA, report, sizeof report);
    EXPECT(f, LISTEN_FLAP, "data ");
    CHECK(f.report && f.len == sizeof report && !memcmp(f.payload, report, f.len));
    EXPECT(from_hub(&l, DATA, data_ack, sizeof data_ack), LISTEN_HUB, "txack ");
    EXPECT(from_flap(&l, DATA, resync, sizeof resync), LISTEN_FLAP, "resync ");
    EXPECT(from_hub(&l, DATA, unheard, sizeof unheard), LISTEN_HUB, "txkey ");
}

// 0x01 and 0x02 go both ways: they need the sender or the receiver to be known.
static void test_sender_told_by_the_addresses(void)
{
    listen_t l = { 0 };
    const uint8_t report[] = { 0x01, 0x12, 0xa1, 0xb2 };
    size_t n = unicast(DATA, PAN, HUB, FLAP, report, sizeof report);
    listen_frame_t f = listen_parse(&l, frame, n, PAN, 0);
    EXPECT(f, LISTEN_UNKNOWN, "raw ");
    CHECK(f.payload == frame && f.len == n && !f.report && l.count == 0);

    // once a check-in has shown the flap, the frames it receives come from the hub
    const uint8_t online[] = { 0x08, 0x10, 0x00 };
    from_flap(&l, DATA, online, sizeof online);
    f = from_hub(&l, DATA, report, sizeof report);
    EXPECT(f, LISTEN_HUB, "txcmd ");
    CHECK(f.new_hub);

    // the hub heard first, then the flap writing to it
    listen_t other = { 0 };
    const uint8_t wake[] = { 0x09, 0x20, 0x10 };
    from_hub(&other, DATA, wake, sizeof wake);
    f = from_flap(&other, DATA, report, sizeof report);
    EXPECT(f, LISTEN_FLAP, "data ");
}

static void test_a_change_of_hub_is_told(void)
{
    listen_t l = { 0 };
    const uint8_t sleep[] = { 0x09, 0x20, 0x10 };
    CHECK(from_hub(&l, DATA, sleep, sizeof sleep).new_hub);
    CHECK(!from_hub(&l, DATA, sleep, sizeof sleep).new_hub);
    size_t n = unicast(DATA, PAN, FLAP, OTHER, sleep, sizeof sleep);
    CHECK(listen_parse(&l, frame, n, PAN, 0).new_hub && l.count == 2 && !memcmp(l.peer[1].addr, OTHER, 8));
}

static void test_other_frames_are_ignored(void)
{
    listen_t l = { 0 };
    const uint8_t online[] = { 0x08, 0x10, 0x00 };
    // another network, including its broadcasts
    CHECK(listen_parse(&l, frame, unicast(DATA, 0x1a62, HUB, OTHER, online, sizeof online), PAN, 0).from
          == LISTEN_IGNORED);
    CHECK(listen_parse(&l, frame, unicast(DATA, 0xffff, HUB, OTHER, online, sizeof online), PAN, 0).from
          == LISTEN_IGNORED);
    // radio acknowledgement
    const uint8_t mac_ack[] = { 0x02, 0x00, 0x07 };
    CHECK(listen_parse(&l, mac_ack, sizeof mac_ack, PAN, 0).from == LISTEN_IGNORED);
    // short source address
    const uint8_t zigbee[] = { 0x61, 0x88, 1, PAN & 0xff, PAN >> 8, 0, 0, 1, 0, 0x08, 0x00 };
    CHECK(listen_parse(&l, zigbee, sizeof zigbee, PAN, 0).from == LISTEN_IGNORED);
    // truncated anywhere, down to a header without payload
    size_t n = unicast(DATA, PAN, HUB, FLAP, online, sizeof online);
    for (size_t cut = 0; cut <= n - sizeof online; cut++) {
        CHECK(listen_parse(&l, frame, cut, PAN, 0).from == LISTEN_IGNORED);
    }
    CHECK(l.count == 0);
}

static void test_garbage_is_safe(void)
{
    listen_t l = { 0 };
    srand(1);
    for (int i = 0; i < 200000; i++) {
        size_t n = (size_t)(rand() % (int)sizeof frame);
        for (size_t j = 0; j < n; j++) frame[j] = (uint8_t)rand();
        if (i & 1 && n > 4) {    // make it a frame of the network more often
            frame[0] = (uint8_t)(frame[0] & 0x41);
            frame[1] = 0xcc;
            frame[3] = PAN & 0xff;
            frame[4] = PAN >> 8;
        }
        listen_frame_t f = listen_parse(&l, frame, n, PAN, 0);
        if (f.from != LISTEN_IGNORED) CHECK(f.tag && f.len && f.payload >= frame && f.payload + f.len <= frame + n);
    }
}

// Every hub of the network is kept, with the frames it sent, and a log can follow one of them.
static void test_several_hubs_are_kept(void)
{
    listen_t l = { 0 };
    const uint8_t online[] = { 0x08, 0x10, 0x00 }, sleep[] = { 0x09, 0x20, 0x10 };
    size_t n = unicast(DATA, PAN, HUB, FLAP, online, sizeof online);
    CHECK(listen_parse(&l, frame, n, PAN, 100).from == LISTEN_FLAP);
    n = unicast(DATA, PAN, FLAP, HUB, sleep, sizeof sleep);
    listen_frame_t first = listen_parse(&l, frame, n, PAN, 101);
    CHECK(first.new_hub && listen_involves(&first, HUB) && listen_involves(&first, FLAP) && !listen_involves(&first, OTHER));
    n = unicast(DATA, PAN, FLAP, OTHER, sleep, sizeof sleep);
    listen_frame_t second = listen_parse(&l, frame, n, PAN, 105);
    CHECK(second.new_hub && listen_involves(&second, OTHER) && !listen_involves(&second, HUB));
    n = unicast(DATA, PAN, FLAP, HUB, sleep, sizeof sleep);
    CHECK(!listen_parse(&l, frame, n, PAN, 110).new_hub);
    // the flap, the first hub twice, the second once
    CHECK(l.count == 3);
    CHECK(l.peer[0].role == LISTEN_ROLE_FLAP && l.peer[0].frames == 1 && l.peer[0].last == 100);
    CHECK(l.peer[1].role == LISTEN_ROLE_HUB && l.peer[1].frames == 2 && l.peer[1].last == 110);
    CHECK(l.peer[2].role == LISTEN_ROLE_HUB && l.peer[2].frames == 1 && !memcmp(l.peer[2].addr, OTHER, 8));
    // a flap beacon request goes to nobody: no hub log shows it
    listen_frame_t request = listen_parse(&l, frame, broadcast_request(FLAP), PAN, 120);
    CHECK(request.from == LISTEN_FLAP && !listen_involves(&request, HUB));
}

// When the table is full, more addresses are not kept, and the frames are still told.
static void test_the_table_is_bounded(void)
{
    listen_t l = { 0 };
    const uint8_t sleep[] = { 0x09, 0x20, 0x10 };
    for (int i = 0; i < LISTEN_PEERS + 4; i++) {
        uint8_t hub[8] = { 1, 2, 3, 4, 5, 6, 7, (uint8_t)i };
        size_t n = unicast(DATA, PAN, FLAP, hub, sleep, sizeof sleep);
        CHECK(listen_parse(&l, frame, n, PAN, i).from == LISTEN_HUB);
    }
    CHECK(l.count == LISTEN_PEERS);
}

static void test_packet_ack_is_logged(void)
{
    listen_t l = { 0 };
    const uint8_t online[] = { 0x08, 0x10, 0x00 };
    const uint8_t key_ack[] = { 0x03, 0x8e, 0xf5, 0x00 };
    EXPECT(from_flap(&l, DATA, online, sizeof online), LISTEN_FLAP, "online ");
    listen_frame_t f = from_flap(&l, DATA, key_ack, sizeof key_ack);
    EXPECT(f, LISTEN_FLAP, "flapack ");
    CHECK(f.len == sizeof key_ack && !memcmp(f.payload, key_ack, sizeof key_ack));
}

int main(void)
{
    test_joining_is_logged_like_our_own_frames();
    test_check_ins_reports_and_commands();
    test_packet_ack_is_logged();
    test_sender_told_by_the_addresses();
    test_a_change_of_hub_is_told();
    test_other_frames_are_ignored();
    test_several_hubs_are_kept();
    test_the_table_is_bounded();
    test_garbage_is_safe();
    printf("All listen tests passed\n");
    return 0;
}
