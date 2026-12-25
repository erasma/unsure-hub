// Host unit tests for src/capture.c.
//
//   gcc -std=gnu11 -Wall -Wextra -Werror -I src src/capture.c test/test_capture.c -o test_capture && ./test_capture
#include "capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

static const uint8_t FRAME[4] = { 0x01, 0x02, 0x03, 0x04 };
// Of the same session as FRAME, for a report ("data") kept alongside a command ("txcmd"): a
// command of a hub carries its session XORed with 07.
static const uint8_t FRAME_REPORT[4] = { 0x01, 0x02, 0x04, 0x04 };

static void test_nothing_kept_before_arming(void)
{
    capture_t c = { 0 };
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 100);
    CHECK(c.count == 0);
}

static void test_a_command_is_kept(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 100);
    CHECK(c.armed);
    CHECK(c.count == 1);
    CHECK(!strcmp(c.frames[0].tag, "txcmd"));    // the trailing space of listen.c is dropped
    CHECK(c.frames[0].len == sizeof FRAME);
    CHECK(!memcmp(c.frames[0].bytes, FRAME, sizeof FRAME));
    CHECK(c.frames[0].at == 100);
}

static void test_the_check_in_cycle_is_not_kept(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "online ", FRAME, sizeof FRAME, 1);
    capture_add(&c, "resync ", FRAME, sizeof FRAME, 2);
    capture_add(&c, "txwake ", FRAME, sizeof FRAME, 3);
    capture_add(&c, "txack ", FRAME, sizeof FRAME, 4);
    capture_add(&c, "txcmd-ack ", FRAME, sizeof FRAME, 5);    // the radio-level ack of a command
    CHECK(c.count == 0);
    CHECK(c.armed);    // still waiting: none of these frames spent its room
}

// The acknowledgement of the report is itself a command ("txcmd"), sent the same way as the
// setting: nothing but the length (read back later) tells the two apart.
static void test_the_triplet_is_kept_in_order(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "online ", FRAME, sizeof FRAME, 1);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 2);
    capture_add(&c, "resync ", FRAME, sizeof FRAME, 3);
    capture_add(&c, "data ", FRAME_REPORT, sizeof FRAME_REPORT, 4);
    capture_add(&c, "txcmd-ack ", FRAME, sizeof FRAME, 5);    // the radio-level ack: not kept
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 6);
    CHECK(c.count == 3);
    CHECK(!strcmp(c.frames[0].tag, "txcmd") && c.frames[0].at == 2);
    CHECK(!strcmp(c.frames[1].tag, "data") && c.frames[1].at == 4);
    CHECK(!strcmp(c.frames[2].tag, "txcmd") && c.frames[2].at == 6);
}

static void test_rolls_over_once_full(void)
{
    capture_t c;
    capture_arm(&c);
    for (int i = 0; i < CAPTURE_FRAMES; i++) capture_add(&c, "txcmd ", FRAME, sizeof FRAME, i);
    CHECK(c.count == CAPTURE_FRAMES);
    CHECK(c.armed);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 99);    // keeps the newest frames
    CHECK(c.count == CAPTURE_FRAMES);
    CHECK(c.armed);
    CHECK(c.frames[0].at == 1);
    CHECK(c.frames[CAPTURE_FRAMES - 1].at == 99);
}

static void test_arming_again_clears_the_previous_capture(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 1);
    capture_arm(&c);
    CHECK(c.armed);
    CHECK(c.count == 0);
}

static void test_a_session_change_restarts_the_capture(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 1);
    capture_add(&c, "data ", FRAME_REPORT, sizeof FRAME_REPORT, 2);
    CHECK(c.count == 2);
    uint8_t other_session[4] = { 0x01, 0x02, 0x09, 0x04 };
    capture_add(&c, "txcmd ", other_session, sizeof other_session, 3);
    CHECK(c.armed);
    CHECK(c.count == 1);    // the first two were of a session already gone
    CHECK(!strcmp(c.frames[0].tag, "txcmd") && c.frames[0].at == 3);
}

static void test_a_session_change_keeps_keys_and_unknown(void)
{
    capture_t c;
    capture_arm(&c);
    uint8_t key[4] = { 0x0e, 0x05, 0x11, 0x22 };
    uint8_t unknown[4] = { 0x17, 0x06, 0x33, 0x44 };
    capture_add(&c, "txkey ", key, sizeof key, 1);
    capture_add(&c, "unknown ", unknown, sizeof unknown, 2);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 3);
    capture_add(&c, "data ", FRAME_REPORT, sizeof FRAME_REPORT, 4);
    uint8_t other_session[4] = { 0x01, 0x02, 0x09, 0x04 };
    capture_add(&c, "txcmd ", other_session, sizeof other_session, 5);
    CHECK(c.count == 3);
    CHECK(!strcmp(c.frames[0].tag, "txkey") && c.frames[0].at == 1);
    CHECK(!strcmp(c.frames[1].tag, "unknown") && c.frames[1].at == 2);
    CHECK(!strcmp(c.frames[2].tag, "txcmd") && c.frames[2].at == 5);
}

static void test_a_long_frame_is_kept_whole_up_to_the_limit(void)
{
    capture_t c;
    capture_arm(&c);
    uint8_t long_frame[CAPTURE_FRAME_MAX + 10];
    for (size_t i = 0; i < sizeof long_frame; i++) long_frame[i] = (uint8_t)i;
    capture_add(&c, "data ", long_frame, sizeof long_frame, 1);
    CHECK(c.frames[0].len == CAPTURE_FRAME_MAX);
    CHECK(!memcmp(c.frames[0].bytes, long_frame, CAPTURE_FRAME_MAX));
}

static void test_clear_stops_and_empties_it(void)
{
    capture_t c;
    capture_arm(&c);
    capture_add(&c, "txcmd ", FRAME, sizeof FRAME, 1);
    capture_clear(&c);
    CHECK(!c.armed);
    CHECK(c.count == 0);
}

int main(void)
{
    test_nothing_kept_before_arming();
    test_a_command_is_kept();
    test_the_check_in_cycle_is_not_kept();
    test_the_triplet_is_kept_in_order();
    test_rolls_over_once_full();
    test_arming_again_clears_the_previous_capture();
    test_a_session_change_restarts_the_capture();
    test_a_session_change_keeps_keys_and_unknown();
    test_a_long_frame_is_kept_whole_up_to_the_limit();
    test_clear_stops_and_empties_it();
    printf("OK\n");
    return 0;
}
