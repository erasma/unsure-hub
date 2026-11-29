// Host unit tests for src/flap.c.
//
//   gcc -std=gnu11 -Wall -Wextra -Werror -I src src/flap.c test/test_flap.c -lm -o test_flap && ./test_flap
#include "flap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

static const uint8_t HDR[2] = { 0xa1, 0xb2 };
static uint8_t key(int i) { return (uint8_t)(0x37 + i * 13); }

static struct {
    int publishes, pet_publishes, events, passages, keys, locks, failures, writes, revoked;
    int last_lock, last_reg, last_val;
    bool lock_ok, write_ok;
    uint8_t k4_11[8], chk12;
    char reason[128];
} spy;

static void on_publish(void *ctx, flap_pub_t what, int slot)
{
    (void)ctx; (void)slot;
    spy.publishes++;
    if (what == FLAP_PUB_PET) spy.pet_publishes++;
    if (what == FLAP_PUB_EVENT) spy.events++;
    if (what == FLAP_PUB_PASSAGE) spy.passages++;
}
static bool on_lock(void *ctx, int mode) { (void)ctx; spy.locks++; spy.last_lock = mode; return spy.lock_ok; }
static void on_key(void *ctx, const uint8_t hdr[2], const uint8_t k[8], uint8_t chk)
{
    (void)ctx;
    CHECK(!memcmp(hdr, HDR, 2));
    spy.keys++;
    memcpy(spy.k4_11, k, 8);
    spy.chk12 = chk;
}
static void on_failed(void *ctx, const char *target, const char *reason)
{
    (void)ctx; (void)target;
    spy.failures++;
    snprintf(spy.reason, sizeof spy.reason, "%s", reason);
}

static bool on_write(void *ctx, uint16_t reg, uint8_t val)
{
    (void)ctx;
    if (!spy.write_ok) return false;
    spy.writes++;
    spy.last_reg = reg;
    spy.last_val = val;
    return true;
}
static void on_revoke(void *ctx) { (void)ctx; spy.revoked++; }

static const flap_ops_t OPS = {
    .publish = on_publish, .send_lock = on_lock, .set_key = on_key, .command_failed = on_failed,
    .write_register = on_write, .revoke_key = on_revoke,
};

static flap_t make(bool preload, bool toggle)
{
    memset(&spy, 0, sizeof spy);
    spy.lock_ok = spy.write_ok = true;
    flap_cfg_t cfg = { .toggle_on_in = toggle, .fallback_lock_min = 18 * 60 + 30, .fallback_unlock_min = 6 * 60 };
    CHECK(flap_parse_pets("1:Luna, 2:Milo", cfg.pets));
    flap_t f;
    flap_init(&f, &cfg, &OPS, NULL);
    if (preload) {
        flap_session_t *s = &f.st.sessions[0];
        s->used = s->verified = true;
        memcpy(s->hdr, HDR, 2);
        for (int i = 4; i < FLAP_KEY_LEN; i++) { s->k[i] = key(i); s->known |= 1u << i; }
        f.st.active = 0;
        f.st.next_session = 1;
    }
    return f;
}

static flap_time_t at(int h, int m, int s)
{
    return (flap_time_t){ .valid = true, .hour = (uint8_t)h, .min = (uint8_t)m, .sec = (uint8_t)s };
}

// Build a plaintext frame and XOR it with the session keystream.
static void frame(uint8_t *b, int n, unsigned reg, int rlen)
{
    memset(b, 0, n);
    b[0] = 0x01;
    b[4] = (uint8_t)(n - 2);
    b[5] = 0x84;
    b[6] = (uint8_t)(reg >> 8);
    b[7] = (uint8_t)reg;
    b[9] = (uint8_t)rlen;
}
static void encrypt(uint8_t *b, int n)
{
    memcpy(b + 2, HDR, 2);
    for (int i = 4; i < n; i++) b[i] ^= key(i);
}
static void send(flap_t *f, uint8_t *b, int n, flap_time_t t, int64_t ms)
{
    encrypt(b, n);
    flap_handle_frame(f, b, n, t, ms);
}

static void send_lock_report(flap_t *f, int code, flap_time_t t, int64_t ms, uint8_t *chk)
{
    uint8_t b[12];
    frame(b, 12, 36, 1);
    b[10] = (uint8_t)code;
    uint8_t x = 0;
    for (int i = 4; i < 11; i++) x ^= b[i];
    b[11] = x ^ 0x2C;
    encrypt(b, 12);
    if (chk) { *chk = 0; for (int i = 4; i < 12; i++) *chk ^= b[i]; }
    flap_handle_frame(f, b, 12, t, ms);
}

static void send_movement(flap_t *f, int h, int m, int dir, flap_time_t t, int64_t ms)
{
    uint8_t b[24];
    frame(b, 24, 1024, 13);
    b[11] = (uint8_t)h; b[12] = (uint8_t)m; b[13] = (uint8_t)dir;
    send(f, b, 24, t, ms);
}

static void send_battery(flap_t *f, int adc, int h, int m, flap_time_t t, int64_t ms)
{
    uint8_t b[14];
    frame(b, 14, 33, 3);
    b[10] = (uint8_t)adc; b[11] = (uint8_t)h; b[12] = (uint8_t)m;
    send(f, b, 14, t, ms);
}

static void pet_event(flap_t *f, int h, int m, int slot, int dir, int64_t ms)
{
    send_movement(f, h, m, dir, at(h, m, 0), ms);
    uint8_t b[14];
    frame(b, 14, 528 + 3 * (slot - 1), 3);
    b[12] = (uint8_t)dir;
    send(f, b, 14, at(h, m, 0), ms);
}

static void unknown_exit(flap_t *f, int h, int m, int64_t ms)
{
    uint8_t b[20];
    frame(b, 20, 621, 9);
    b[10] = (uint8_t)h; b[11] = (uint8_t)m;
    send(f, b, 20, at(h, m, 0), ms);
}

static void test_learns_key_and_pushes_after_parity(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 25, 0x61, at(14, 25, 0), 0);
    flap_session_t *s = &f.st.sessions[f.st.active];
    const int learned[] = { 4, 5, 6, 7, 8, 9, 11, 12 };
    for (int i = 0; i < 8; i++) CHECK((s->known & (1u << learned[i])) && s->k[learned[i]] == key(learned[i]));
    CHECK(!(s->known & (1u << 10)) && spy.keys == 0);

    uint8_t chk;
    send_lock_report(&f, FLAP_LOCK_KEEP_IN, at(14, 25, 10), 100, &chk);
    CHECK(s->k[10] == key(10));
    CHECK(f.st.lock_mode == FLAP_LOCK_KEEP_IN);
    CHECK(!s->verified && spy.keys == 0);

    send_battery(&f, 160, 15, 10, at(15, 10, 0), 200);
    CHECK(s->verified && spy.keys == 1 && spy.chk12 == chk);
    for (int i = 0; i < 8; i++) CHECK(spy.k4_11[i] == key(4 + i));
    CHECK(f.dirty);
}

static void test_skips_clock_near_top_of_hour_or_without_time(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 1, 0x61, at(14, 1, 0), 0);
    send_movement(&f, 14, 58, 0x61, at(14, 58, 30), 0);
    send_movement(&f, 14, 30, 0x61, (flap_time_t){ 0 }, 0);
    CHECK(!(f.st.sessions[f.st.active].known & ((1u << 11) | (1u << 12))));
}

static void test_timezone_mismatch_never_pushes_key(void)
{
    flap_t f = make(false, false);
    send_movement(&f, 14, 25, 0x61, at(15, 25, 0), 0);
    send_lock_report(&f, 1, at(15, 25, 10), 100, NULL);
    send_battery(&f, 160, 15, 10, at(16, 10, 0), 200);
    CHECK(!flap_key_verified(&f) && spy.keys == 0);
}

static void test_relearns_corrupt_clock_key(void)
{
    flap_t f = make(true, false);
    flap_session_t *s = &f.st.sessions[0];
    s->verified = false;
    uint8_t chk;
    send_lock_report(&f, 0, at(14, 20, 0), 0, &chk);
    s->k[11] ^= 0x40; s->k[12] ^= 0x40; s->k[10] = 0;
    send_movement(&f, 14, 25, 0x61, at(14, 25, 0), 10);
    CHECK(s->k[11] == key(11) && s->k[12] == key(12) && s->k[10] == key(10) && !s->verified);
}

static void test_resync_key(void)
{
    flap_t f = make(true, false);
    f.st.sessions[0].has_chk12 = true;
    f.st.sessions[0].chk12 = 0x64;
    flap_sync_key(&f);
    CHECK(spy.keys == 1 && spy.chk12 == 0x64);
    // state restored after a reboot pushes the same key
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &f.st);
    flap_sync_key(&g);
    CHECK(spy.keys == 2);
}

static void test_session_eviction_keeps_active(void)
{
    flap_t f = make(true, false);
    for (int i = 0; i < 20; i++) {
        uint8_t b[12];
        frame(b, 12, 36, 1);
        encrypt(b, 12);
        b[2] = 0x10; b[3] = (uint8_t)i;
        flap_handle_frame(&f, b, 12, at(10, 10, 0), i);
        CHECK(f.st.active >= 0 && f.st.sessions[f.st.active].hdr[1] == i);
    }
}

static void test_lock_report_and_dedup(void)
{
    flap_t f = make(true, false);
    send_lock_report(&f, 0, at(10, 0, 0), 1000000, NULL);
    CHECK(f.st.lock_mode == FLAP_LOCK_UNLOCKED);
    // the 12B report teaches chk12, which does not change on the following frames
    int first = spy.publishes;
    send_lock_report(&f, 0, at(10, 0, 3), 1003000, NULL);
    CHECK(spy.publishes == first);
    send_lock_report(&f, 0, at(10, 0, 6), 1006000, NULL);
    CHECK(spy.publishes > first);
}

static void test_battery(void)
{
    flap_t f = make(true, false);
    send_battery(&f, 160, 19, 0x80 | 45, at(19, 45, 0), 0);
    CHECK(f.st.battery.valid && f.st.battery.adc == 160);
    CHECK(flap_battery_volts(160) > 5.709 && flap_battery_volts(160) < 5.711);
    CHECK(flap_battery_pct(160) == 82);
    CHECK(flap_battery_pct(0) == 0 && flap_battery_pct(255) == 100);
    CHECK(!strcmp(f.st.battery.clock, "19:45"));
}

static void test_16b_battery_updates_lock(void)
{
    flap_t f = make(true, false);
    uint8_t b[16];
    frame(b, 16, 33, 5);
    b[10] = 140; b[11] = 8; b[12] = 5; b[13] = 3;
    send(&f, b, 16, at(8, 5, 0), 0);
    CHECK(f.st.lock_mode == FLAP_LOCK_LOCKED && !strcmp(f.st.battery.clock, "08:05"));
}

static void test_curfew_schedule_and_telemetry(void)
{
    flap_t f = make(true, false);
    uint8_t b[17];
    frame(b, 17, 519, 6);
    b[10] = 2; b[11] = 19; b[12] = 0; b[13] = 6; b[14] = 30;
    send(&f, b, 17, at(12, 0, 0), 0);
    CHECK(f.st.curfew.valid && f.st.curfew.state_code == 2);
    CHECK(f.st.curfew.lock_min == 19 * 60 && f.st.curfew.unlock_min == 6 * 60 + 30);
    uint8_t c[27];
    frame(c, 27, 634, 16);
    c[10] = 0x02;
    send(&f, c, 27, at(22, 0, 0), 10);
    CHECK(f.st.flap_curfew == FLAP_CURFEW_OPEN && !flap_in_curfew(&f, at(22, 0, 0)));
    frame(c, 27, 634, 16);
    c[10] = 0x01;
    send(&f, c, 27, at(12, 0, 0), 20);
    CHECK(f.st.flap_curfew == FLAP_CURFEW_LOCKED && flap_in_curfew(&f, at(12, 0, 0)));
}

static void test_command_status_failures(void)
{
    flap_t f = make(true, false);
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    flap_command_progress(&f, false);
    CHECK(!strcmp(f.cmd_status, "transmitted"));
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));

    flap_request_lock(&f, FLAP_LOCK_UNLOCKED, 1000000);
    CHECK(!strcmp(f.cmd_status, "sending Unlocked") && spy.locks == 1 && spy.last_lock == 0);
    flap_tick(&f, at(10, 0, 0), 1000000 + FLAP_CMD_TIMEOUT_MS - 1);
    CHECK(f.pending_target == FLAP_LOCK_UNLOCKED);
    flap_tick(&f, at(10, 0, 0), 1000000 + FLAP_CMD_TIMEOUT_MS);
    CHECK(f.pending_target < 0 && strstr(f.cmd_status, "failed: timeout"));

    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 2000000);
    send_lock_report(&f, 0, at(10, 0, 0), 2000000, NULL);
    CHECK(!strcmp(f.cmd_status, "failed: flap reported Unlocked instead of Keep In") && spy.failures == 2);

    flap_request_lock(&f, FLAP_LOCK_LOCKED, 3000000);
    send_lock_report(&f, FLAP_LOCK_LOCKED, at(10, 1, 0), 3000000, NULL);
    CHECK(!strcmp(f.cmd_status, "confirmed") && spy.failures == 2);

    spy.lock_ok = false;
    flap_request_lock(&f, FLAP_LOCK_CURFEW, 4000000);
    CHECK(f.pending_target < 0 && spy.failures == 3);

    flap_refuse_lock(&f, FLAP_LOCK_KEEP_OUT, "listening");
    CHECK(!strcmp(f.cmd_status, "failed: listening") && spy.failures == 4 && spy.locks == 4);    // not sent
    flap_refuse_lock(&f, 9, "listening");
    CHECK(spy.failures == 4);
}

static void test_lock_refused_without_verified_key(void)
{
    flap_t f = make(false, false);
    flap_request_lock(&f, FLAP_LOCK_KEEP_IN, 0);
    CHECK(spy.locks == 0 && strstr(f.cmd_status, "waiting for key verification"));
    flap_request_lock(&f, 9, 0);
    CHECK(spy.locks == 0 && spy.failures == 1);
}

static void test_in_out_looked_in(void)
{
    flap_t f = make(true, false);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    pet_event(&f, 10, 0, 1, 0x61, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    pet_event(&f, 10, 1, 1, 0x40, 200000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_LOOKED_IN);
    pet_event(&f, 10, 2, 1, 0x62, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.dir == FLAP_DIR_OUT);
    char text[80];
    pet_event(&f, 18, 55, 1, 0x61, 400000);
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strcmp(text, "Luna in \xc2\xb7 18:55"));
    pet_event(&f, 21, 14, 1, 0x61, 500000);
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strcmp(text, "Luna in \xc2\xb7 21:14"));
    CHECK(spy.events == 5);
}

static void test_toggle_on_in(void)
{
    flap_t f = make(true, true);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    f.st.location[0] = f.st.location[1] = FLAP_LOC_INSIDE;
    pet_event(&f, 12, 0, 1, 0x61, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.dir == FLAP_DIR_OUT);
    pet_event(&f, 12, 10, 1, 0x61, 200000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE);
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    pet_event(&f, 20, 0, 1, 0x61, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    f.st.lock_mode = FLAP_LOCK_KEEP_IN;
    pet_event(&f, 12, 30, 1, 0x61, 400000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
}

static void test_unknown_exit_inference(void)
{
    flap_t f = make(true, true);
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    f.st.location[0] = FLAP_LOC_INSIDE;
    f.st.location[1] = FLAP_LOC_OUTSIDE;
    unknown_exit(&f, 11, 15, 100000);
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && f.st.last_event.slot == 1 && f.st.last_event.inferred);
    CHECK(f.pending_unknown_exits == 0);
    f.st.location[0] = f.st.location[1] = FLAP_LOC_INSIDE;
    unknown_exit(&f, 11, 20, 200000);
    CHECK(f.st.last_event.slot == 0 && f.pending_unknown_exits == 1);
    pet_event(&f, 11, 25, 1, 0x61, 300000);
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.last_event.dir == FLAP_DIR_IN);
    CHECK(f.pending_unknown_exits == 0);
}

static void test_curfew_wrap_and_tried_to_go_out(void)
{
    flap_t f = make(true, false);
    CHECK(flap_in_curfew(&f, at(18, 30, 0)) && flap_in_curfew(&f, at(23, 59, 0)));
    CHECK(flap_in_curfew(&f, at(0, 0, 0)) && flap_in_curfew(&f, at(5, 59, 0)));
    CHECK(!flap_in_curfew(&f, at(6, 0, 0)) && !flap_in_curfew(&f, at(12, 0, 0)));
    CHECK(!flap_in_curfew(&f, (flap_time_t){ 0 }));
    f.st.curfew.valid = true;
    f.st.curfew.lock_min = 9 * 60;
    f.st.curfew.unlock_min = 17 * 60;
    CHECK(flap_in_curfew(&f, at(9, 0, 0)) && flap_in_curfew(&f, at(16, 59, 0)) && !flap_in_curfew(&f, at(17, 0, 0)));
    f.st.lock_mode = FLAP_LOCK_CURFEW;
    f.st.location[0] = FLAP_LOC_INSIDE;
    pet_event(&f, 10, 0, 1, 0x62, 100000);
    CHECK(f.st.last_event.dir == FLAP_DIR_TRIED_OUT && f.st.location[0] == FLAP_LOC_INSIDE);
}

static void test_flip(void)
{
    flap_t f = make(true, false);
    f.st.location[0] = FLAP_LOC_INSIDE;
    flap_flip_pet(&f, 1, at(1, 2, 3));
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && !strcmp(f.st.since[0], "01:02:03"));
    flap_flip_pet(&f, 1, at(1, 2, 4));
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && spy.pet_publishes == 2);
    flap_flip_pet(&f, 0, at(1, 2, 5));
    flap_flip_pet(&f, 9, at(1, 2, 5));
    CHECK(spy.pet_publishes == 2);
}

static void test_set_pet_location(void)
{
    flap_t f = make(true, false);
    // a configured pet whose location is still unknown
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_OUTSIDE, at(1, 2, 3)));
    CHECK(f.st.location[0] == FLAP_LOC_OUTSIDE && !strcmp(f.st.since[0], "01:02:03") && f.dirty);
    // the same location again is published, but keeps its time
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_OUTSIDE, at(1, 2, 4)));
    CHECK(!strcmp(f.st.since[0], "01:02:03") && spy.pet_publishes == 2);
    CHECK(flap_set_pet_location(&f, 1, FLAP_LOC_INSIDE, at(1, 2, 5)));
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && !strcmp(f.st.since[0], "01:02:05"));
    // unknown pets and locations are refused
    CHECK(!flap_set_pet_location(&f, 0, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 9, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 3, FLAP_LOC_INSIDE, at(1, 2, 6)));
    CHECK(!flap_set_pet_location(&f, 1, FLAP_LOC_UNKNOWN, at(1, 2, 6)));
    CHECK(f.st.location[0] == FLAP_LOC_INSIDE && f.st.location[2] == FLAP_LOC_UNKNOWN && spy.pet_publishes == 3);

    CHECK(flap_location_from_name("inside") == FLAP_LOC_INSIDE);
    CHECK(flap_location_from_name("Outside") == FLAP_LOC_OUTSIDE);
    CHECK(flap_location_from_name("unknown") == -1 && flap_location_from_name("") == -1);
}

static void test_names_and_parsing(void)
{
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];
    CHECK(flap_parse_pets("", pets));
    CHECK(flap_parse_pets(" 2 : Mr Tibbs ,8:Z", pets) && !strcmp(pets[1], "Mr Tibbs") && !strcmp(pets[7], "Z"));
    CHECK(!flap_parse_pets("0:A", pets) && !flap_parse_pets("9:A", pets) && !flap_parse_pets("Luna", pets));
    CHECK(!flap_parse_pets("1:", pets));
    uint16_t m;
    CHECK(flap_parse_hhmm("06:05", &m) && m == 365);
    CHECK(!flap_parse_hhmm("24:00", &m) && !flap_parse_hhmm("12:60", &m) && !flap_parse_hhmm("1200", &m));
    CHECK(flap_lock_from_name("keep in") == 1 && flap_lock_from_name("NotAMode") == -1);
}

// Report the flap clock at host hour h, the flap being off by `offset` hours.
static void clock_report(flap_t *f, int h, int offset, int minute)
{
    send_battery(f, 160, (h + offset) % 24, minute, at(h, minute, 0), h * 3600000LL + minute);
}

// A new session whose key is learned while the flap clock is off by `offset` hours.
static flap_t learned_with_offset(int start, int offset, int hours)
{
    flap_t f = make(false, false);
    send_movement(&f, (start + offset) % 24, 30, 0x61, at(start, 30, 0), 0);
    send_lock_report(&f, 1, at(start, 30, 5), 10, NULL);
    for (int i = 1; i < hours; i++) clock_report(&f, (start + i) % 24, offset, 30);
    return f;
}

static void test_key_proof_needs_enough_hours(void)
{
    // a correct clock is proven within 9 consecutive hours, whatever the start
    for (int start = 0; start < 24; start++) {
        flap_t f = learned_with_offset(start, 0, 2);
        CHECK(flap_key_verified(&f));
        int hours = 2;
        while (!flap_key_proven(&f)) {
            CHECK(hours < 9);
            clock_report(&f, (start + hours++) % 24, 0, 30);
        }
    }
}

static void test_wrong_offset_is_never_proven(void)
{
    // even offsets pass the even/odd check, but must never allow writing the clock
    for (int offset = 1; offset < 24; offset++) {
        for (int start = 0; start < 24; start++) {
            flap_t f = learned_with_offset(start, offset, 1);
            for (int i = 1; i < 48; i++) {
                clock_report(&f, (start + i) % 24, offset, 30);
                flap_tick(&f, at((start + i) % 24, 30, 10), i * 3600000LL);
                CHECK(!flap_key_proven(&f));
            }
            CHECK(spy.writes == 0);
        }
    }
}

static void test_false_verification_is_revoked(void)
{
    flap_t f = learned_with_offset(2, 2, 2);        // 02h and 03h with +2 h: passes parity
    CHECK(flap_key_verified(&f) && spy.keys == 1);
    clock_report(&f, 4, 2, 5);                      // near the top of the hour: ignored
    CHECK(flap_key_verified(&f) && spy.revoked == 0);
    clock_report(&f, 4, 2, 30);
    CHECK(!flap_key_verified(&f) && spy.revoked == 1);
}

static flap_t proven(void)
{
    flap_t f = learned_with_offset(0, 0, 9);
    CHECK(flap_key_proven(&f));
    return f;
}

static void test_clock_sync_sequence(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));
    snprintf(f.cmd_status, sizeof f.cmd_status, "confirmed");

    flap_tick(&f, (flap_time_t){ 0 }, ms);          // no time
    flap_tick(&f, at(10, 0, 10), ms);               // too close to the hour change
    flap_tick(&f, at(10, 58, 10), ms);
    flap_tick(&f, at(10, 20, 50), ms);
    CHECK(spy.writes == 0);
    flap_tick(&f, at(10, 20, 10), ms);
    CHECK(spy.writes == 1 && spy.last_reg == FLAP_REG_MINUTE && spy.last_val == 20);
    flap_command_progress(&f, false);               // transmitted: wait for the ack
    flap_tick(&f, at(10, 20, 15), ms + 5000);
    CHECK(spy.writes == 1);
    flap_command_progress(&f, true);
    flap_tick(&f, at(10, 20, 16), ms + 6000);
    CHECK(spy.writes == 2 && spy.last_reg == FLAP_REG_HOUR && spy.last_val == 10);
    CHECK(!f.clock.synced);
    flap_command_progress(&f, true);
    flap_tick(&f, at(10, 20, 22), ms + 12000);
    CHECK(f.clock.synced && !strcmp(f.clock.synced_at, "10:20:22"));
    CHECK(!strcmp(f.cmd_status, "confirmed"));      // lock command status untouched

    // nothing more until the daily resynchronisation
    flap_tick(&f, at(12, 20, 0), ms + 7200000);
    CHECK(spy.writes == 2);
    flap_tick(&f, at(10, 20, 22), ms + 12000 + FLAP_CLOCK_PERIOD_MS);
    CHECK(spy.writes == 3);
}

static void finish_sync(flap_t *f, int h, int m, int64_t ms)
{
    flap_tick(f, at(h, m, 10), ms);
    for (int i = 0; i < 2; i++) {
        flap_command_progress(f, true);
        flap_tick(f, at(h, m, 12), ms + 2000);
    }
    CHECK(f->clock.synced && !f->clock.step);
}

static void test_clock_sync_on_dst_and_wrong_flap_clock(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    finish_sync(&f, 1, 30, ms);
    int writes = spy.writes, keys = spy.keys;

    flap_time_t summer = at(3, 30, 0);
    summer.dst = true;
    flap_tick(&f, summer, ms + 600000);             // daylight saving change
    CHECK(spy.writes == writes + 1);

    f = proven();
    finish_sync(&f, 1, 30, ms);
    writes = spy.writes;
    keys = spy.keys;
    clock_report(&f, 14, 1, 30);                    // the flap is one hour off
    CHECK(flap_key_verified(&f) && flap_key_proven(&f));    // a proven key is kept
    CHECK(spy.revoked == 0 && spy.keys == keys && f.clock.flap_wrong);
    flap_tick(&f, at(2, 0 + 15, 0), ms + FLAP_CLOCK_WRONG_MS - 1);
    CHECK(spy.writes == writes);
    flap_tick(&f, at(2, 31, 0), ms + 2000 + FLAP_CLOCK_WRONG_MS);
    CHECK(spy.writes == writes + 1);
}

static void test_clock_sync_failures(void)
{
    flap_t f = proven();
    int64_t ms = 100000000;
    spy.write_ok = false;                           // radio busy
    flap_tick(&f, at(10, 20, 0), ms);
    CHECK(!f.clock.step);
    spy.write_ok = true;
    flap_tick(&f, at(10, 20, 0), ms + FLAP_CLOCK_BUSY_MS - 1);
    CHECK(spy.writes == 0);
    ms += FLAP_CLOCK_BUSY_MS;
    flap_tick(&f, at(10, 21, 0), ms);
    CHECK(spy.writes == 1 && f.clock.step == 1);
    flap_tick(&f, at(10, 21, 40), ms + FLAP_CMD_TIMEOUT_MS);    // no answer
    CHECK(!f.clock.step && !f.clock.synced);
    flap_tick(&f, at(10, 22, 0), ms + FLAP_CLOCK_RETRY_MS - 1);
    CHECK(spy.writes == 1);
    ms += FLAP_CLOCK_RETRY_MS;
    flap_tick(&f, at(10, 31, 0), ms);
    CHECK(spy.writes == 2);
    flap_request_lock(&f, FLAP_LOCK_LOCKED, ms + 1000);          // lock has priority
    CHECK(!f.clock.step && spy.locks == 1);
    flap_command_progress(&f, true);
    CHECK(!strcmp(f.cmd_status, "acked"));
    flap_tick(&f, at(10, 41, 0), ms + FLAP_CLOCK_RETRY_MS);      // lock timed out first
    CHECK(spy.failures == 1);
}

static void test_rename_and_unnamed_pets(void)
{
    flap_t f = make(true, false);
    char name[FLAP_NAME_LEN], list[272], text[80];
    CHECK(flap_pet_known(&f, 1) && flap_pet_known(&f, 2) && !flap_pet_known(&f, 3));
    CHECK(!flap_pet_known(&f, 0) && !flap_pet_known(&f, 9));

    // a pet the flap reports without a configured name appears as "Pet <slot>"
    f.st.lock_mode = FLAP_LOCK_UNLOCKED;
    pet_event(&f, 10, 0, 3, 0x61, 100000);
    CHECK(flap_pet_known(&f, 3));
    flap_pet_name(&f, 3, name, sizeof name);
    CHECK(!strcmp(name, "Pet 3"));

    CHECK(flap_rename_pet(&f, 3, "  Chlo\xc3\xa9: \"the cat\"  "));
    flap_pet_name(&f, 3, name, sizeof name);
    CHECK(!strcmp(name, "Chlo\xc3\xa9: \"the cat\""));
    flap_format_event(&f, &f.st.last_event, text, sizeof text);
    CHECK(!strncmp(text, "Chlo\xc3\xa9", 6));
    CHECK(f.st.location[2] == FLAP_LOC_INSIDE);

    // the stored list round-trips
    flap_format_pets(&f.cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:Luna,2:Milo,3:Chlo\xc3\xa9: \"the cat\""));
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];
    CHECK(flap_parse_pets(list, pets) && !memcmp(pets, f.cfg.pets, sizeof pets));

    // refused names leave the pet unchanged
    CHECK(!flap_rename_pet(&f, 1, "a,b") && !flap_rename_pet(&f, 1, "a\nb"));
    CHECK(!flap_rename_pet(&f, 1, "0123456789012345678901234567890x"));
    CHECK(!flap_rename_pet(&f, 0, "x") && !flap_rename_pet(&f, 9, "x"));
    CHECK(!strcmp(f.cfg.pets[0], "Luna"));

    // the longest names of all slots fit in the stored list
    for (int slot = 1; slot <= FLAP_MAX_PETS; slot++)
        CHECK(flap_rename_pet(&f, slot, "0123456789012345678901234567890"));
    flap_format_pets(&f.cfg, list, sizeof list);
    CHECK(strlen(list) == sizeof list - 1 && flap_parse_pets(list, pets));

    // "" or the default name removes the name; a located pet stays known
    CHECK(flap_rename_pet(&f, 3, "") && flap_rename_pet(&f, 4, "Pet 4") && flap_rename_pet(&f, 5, "   "));
    CHECK(flap_pet_known(&f, 3) && !flap_pet_known(&f, 4) && !flap_pet_known(&f, 5));
    CHECK(!f.cfg.pets[3][0]);
}

// One record of a long report: a pet at the flap. `event` makes the record unique.
typedef struct { int event, chip, out0, out1; } record_t;

// chips given by their number instead of a repeated byte
enum { BLANK = 0x100, LUNA, MILO, STRANGER, FELIX, MAKER };
#define NUMBERS "1:250.268500000001, 2:0a1b2c3d4e"

static const uint8_t STRANGER_NUMBER[FLAP_CHIP_LEN] = { 9, 8, 7, 6, 5, 0 };
static bool other_session;      // reports of a session with another header and key

static void put_chip(uint8_t *to, int chip)
{
    flap_cfg_t cfg;
    CHECK(flap_parse_chips(NUMBERS, &cfg));
    if (chip < BLANK) memset(to, chip, FLAP_CHIP_LEN);
    else if (chip == BLANK) memset(to, 0, FLAP_CHIP_LEN);
    else if (chip == STRANGER) memcpy(to, STRANGER_NUMBER, FLAP_CHIP_LEN);
    else if (chip == FELIX) CHECK(flap_parse_chip("250269500000002", to));
    else if (chip == MAKER) CHECK(flap_parse_chip("985000000000003", to));
    else memcpy(to, cfg.numbers[chip - LUNA], FLAP_CHIP_LEN);
}

static void send_long(flap_t *f, const record_t *records, int count, flap_time_t t, int64_t ms)
{
    uint8_t b[127];
    int n = 7 + 31 * count;
    frame(b, n, 0, 0);
    for (int i = 0; i < count; i++) {
        uint8_t *r = b + 6 + 31 * i;
        r[3] = (uint8_t)records[i].event;
        r[17] = (uint8_t)records[i].out0;
        r[18] = (uint8_t)records[i].out1;
        put_chip(r + 19, records[i].chip);
    }
    encrypt(b, n);
    if (other_session) {
        b[2] ^= 0xff;
        for (int i = 4; i < n; i++) b[i] ^= (uint8_t)(0x5a + i);
    }
    flap_handle_frame(f, b, n, t, ms);
}

static const flap_passage_t *newest(const flap_t *f)
{
    return &f->passages[(f->passage_id - 1) % FLAP_PASSAGES];
}

static void test_long_report_needs_names_and_direction(void)
{
    flap_t f = make(false, false);
    const record_t out = { 1, 0x11, 0x60, 0x40 };
    send_long(&f, &out, 1, at(18, 0, 0), 0);
    CHECK(f.passage_id == 1 && f.st.active >= 0 && spy.events == 0);
    CHECK(spy.passages == 1);       // published even before it is named
    CHECK(flap_passage_slot(&f, newest(&f)) == 0 && flap_passage_dir(&f, newest(&f)) == -1);
    CHECK(!strcmp(newest(&f)->time, "18:00:00"));

    CHECK(flap_assign_chip(&f, 1, 2) && flap_label_passage(&f, 1, FLAP_DIR_OUT));
    CHECK(f.dirty && flap_passage_slot(&f, newest(&f)) == 2 && flap_passage_dir(&f, newest(&f)) == FLAP_DIR_OUT);
    CHECK(spy.events == 0 && f.st.location[1] == FLAP_LOC_UNKNOWN);    // only the next ones

    const record_t again = { 2, 0x11, 0x60, 0x40 };
    send_long(&f, &again, 1, at(18, 5, 0), 100);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    CHECK(f.st.last_event.slot == 2 && f.st.last_event.dir == FLAP_DIR_OUT);

    const record_t in = { 3, 0x11, 0x61, 0x41 };    // lowest bit of both bytes flipped
    send_long(&f, &in, 1, at(18, 6, 0), 200);
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_INSIDE);

    // another code, or another chip, moves nobody
    const record_t other = { 4, 0x11, 0x62, 0x40 }, stranger = { 5, 0x22, 0x60, 0x40 };
    send_long(&f, &other, 1, at(18, 7, 0), 300);
    send_long(&f, &stranger, 1, at(18, 8, 0), 400);
    CHECK(spy.events == 2 && f.st.location[1] == FLAP_LOC_INSIDE && f.passage_id == 5);
    CHECK(spy.passages == 5);
}

static void test_long_report_labelled_when_coming_in(void)
{
    flap_t f = make(false, false);
    const record_t in = { 1, 0x11, 0x61, 0x41 }, out = { 2, 0x11, 0x60, 0x40 };
    send_long(&f, &in, 1, at(9, 0, 0), 0);
    CHECK(!flap_label_passage(&f, 1, FLAP_DIR_IN));    // an unnamed record cannot calibrate
    CHECK(flap_assign_chip(&f, 1, 1) && flap_label_passage(&f, 1, FLAP_DIR_IN));
    send_long(&f, &out, 1, at(9, 1, 0), 100);
    CHECK(spy.events == 1 && f.st.location[0] == FLAP_LOC_OUTSIDE);
}

static void test_long_report_repeats_and_second_record(void)
{
    flap_t f = make(false, false);
    const record_t two[] = { { 1, 0x11, 0x60, 0x40 }, { 2, 0x33, 0x17, 0x77 } };
    send_long(&f, two, 2, at(12, 0, 0), 0);
    send_long(&f, two, 2, at(12, 0, 5), 5000);      // the flap repeats the report
    send_long(&f, two, 2, at(12, 1, 0), 60000);
    CHECK(f.passage_id == 2 && spy.passages == 2);
    // each position has its own chip bytes and direction bytes
    CHECK(flap_assign_chip(&f, 2, 3) && flap_label_passage(&f, 2, FLAP_DIR_OUT));
    CHECK(flap_passage_slot(&f, newest(&f)) == 3 && flap_passage_dir(&f, newest(&f)) == FLAP_DIR_OUT);
    const flap_passage_t *first = &f.passages[0];
    CHECK(flap_passage_slot(&f, first) == 0 && flap_passage_dir(&f, first) == -1);

    const record_t back[] = { { 3, 0x11, 0x60, 0x40 }, { 4, 0x33, 0x16, 0x76 } };
    send_long(&f, back, 2, at(12, 5, 0), 300000);
    CHECK(spy.events == 1 && f.st.location[2] == FLAP_LOC_INSIDE);

    // slot 0 forgets a chip
    CHECK(flap_assign_chip(&f, 4, 0) && flap_passage_slot(&f, newest(&f)) == 0);
    CHECK(!flap_assign_chip(&f, 4, FLAP_NOT_A_PET + 1) && !flap_assign_chip(&f, 99, 1) && !flap_assign_chip(&f, 0, 1));
    CHECK(!flap_label_passage(&f, 4, FLAP_DIR_LOOKED_IN) && !flap_label_passage(&f, 99, FLAP_DIR_IN));
}

static void test_values_of_no_pet_are_ignored_and_reset(void)
{
    flap_t f = make(false, false);
    const record_t pet = { 1, 0x11, 0x60, 0x40 }, door = { 2, 0x22, 0x62, 0x42 };
    send_long(&f, &pet, 1, at(8, 0, 0), 0);
    send_long(&f, &door, 1, at(8, 0, 2), 2000);
    CHECK(flap_assign_chip(&f, 1, 1) && flap_label_passage(&f, 1, FLAP_DIR_OUT));
    const uint8_t out = f.st.calib.out[0][0];         // stored as received, encrypted
    CHECK(flap_assign_chip(&f, 2, FLAP_NOT_A_PET));
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    CHECK(!flap_label_passage(&f, 2, FLAP_DIR_IN));    // the calibration stays
    CHECK(f.st.calib.out[0][0] == out);

    // even with the bytes of a direction, such a value moves nobody
    const record_t again = { 3, 0x22, 0x60, 0x40 };
    send_long(&f, &again, 1, at(8, 1, 0), 60000);
    CHECK(spy.events == 0 && f.st.location[0] == FLAP_LOC_UNKNOWN);

    f.dirty = false;
    flap_reset_calibration(&f);
    CHECK(f.dirty && flap_passage_slot(&f, newest(&f)) == 0 && flap_passage_dir(&f, &f.passages[0]) == -1);
}

static void test_calibration_belongs_to_a_session_and_survives_reboots(void)
{
    flap_t f = make(false, false);
    const record_t out = { 1, 0x11, 0x60, 0x40 };
    send_long(&f, &out, 1, at(10, 0, 0), 0);
    CHECK(flap_assign_chip(&f, 1, 1) && flap_label_passage(&f, 1, FLAP_DIR_OUT));

    flap_state_t saved = f.st;
    flap_t rebooted;
    flap_init(&rebooted, &f.cfg, &OPS, &saved);
    const record_t next = { 2, 0x11, 0x60, 0x40 };
    send_long(&rebooted, &next, 1, at(10, 1, 0), 0);
    CHECK(spy.events == 1 && rebooted.st.location[0] == FLAP_LOC_OUTSIDE);

    flap_passage_t other_session = *newest(&rebooted);
    other_session.hdr[0] ^= 0xff;
    CHECK(flap_passage_slot(&rebooted, &other_session) == 0 && flap_passage_dir(&rebooted, &other_session) == -1);
}

static void send_one(flap_t *f, int event, int chip, int out, int64_t ms)
{
    const record_t r = { event, chip, out, out ^ 0x20 };
    send_long(f, &r, 1, at(14, 0, (int)(ms / 1000) % 60), ms);
}

static flap_t make_numbered(void)
{
    flap_t f = make(false, false);
    other_session = false;
    CHECK(flap_parse_chips(NUMBERS, &f.cfg));
    return f;
}

static void check_number(const flap_t *f, const flap_passage_t *p, const char *expected)
{
    uint8_t number[FLAP_CHIP_LEN];
    char text[FLAP_CHIP_TEXT];
    CHECK(flap_passage_number(f, p, number));
    flap_format_chip(number, text);
    CHECK(!strcmp(text, expected));
}

static void test_chip_numbers_parsing(void)
{
    flap_cfg_t cfg;
    char text[FLAP_CHIP_TEXT];
    CHECK(flap_parse_chips("", &cfg) && !cfg.numbered);
    // country 4, number 1: 4 * 2^38 = 2^40, little endian
    CHECK(flap_parse_chips(" 8 : 004-000 000.000001 ", &cfg) && cfg.numbered == 0x80);
    const uint8_t expected[FLAP_CHIP_LEN] = { 1, 0, 0, 0, 0, 1 };
    CHECK(!memcmp(cfg.numbers[7], expected, FLAP_CHIP_LEN));
    CHECK(flap_parse_chips("1:250268500000001,2:0A1B2c3d4e", &cfg) && cfg.numbered == 3);
    flap_format_chip(cfg.numbers[0], text);
    CHECK(!strcmp(text, "250268500000001"));
    flap_format_chip(cfg.numbers[1], text);
    CHECK(!strcmp(text, "0a1b2c3d4e"));
    CHECK(flap_parse_chips("1:999274877906943", &cfg));       // the largest microchip number
    flap_format_chip(cfg.numbers[0], text);
    CHECK(!strcmp(text, "999274877906943"));
    const char *bad[] = { "9:250268500000001", "0:250268500000001", "250268500000001", "1:25026850000000",
                          "1:2502685000000012", "1:25026850000000a", "1:999274877906944", "1:0000000000",
                          "1:000000000000000", "1:", "1:0a1b2c3d4g" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!flap_parse_chips(bad[i], &cfg));
}

static void test_chips_recognised_by_number(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    uint8_t number[FLAP_CHIP_LEN];
    CHECK(!flap_passage_number(&f, newest(&f), number) && flap_passage_slot(&f, newest(&f)) == 0);
    send_one(&f, 2, BLANK, 0x62, 2000);              // the record without a chip gives the key
    CHECK(f.dirty && flap_passage_slot(&f, &f.passages[0]) == 1);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    check_number(&f, &f.passages[0], "250268500000001");
    check_number(&f, newest(&f), "0000000000");

    // only the direction is left to tell, then every configured pet moves by itself
    CHECK(flap_label_passage(&f, 1, FLAP_DIR_OUT) && spy.events == 0);
    send_one(&f, 3, MILO, 0x60, 10000);
    CHECK(spy.events == 1 && f.st.location[1] == FLAP_LOC_OUTSIDE);
    check_number(&f, newest(&f), "0a1b2c3d4e");
    send_one(&f, 4, LUNA, 0x61, 20000);
    CHECK(spy.events == 2 && f.st.location[0] == FLAP_LOC_INSIDE);

    // a chip without a configured number shows it, and can still be named by hand
    send_one(&f, 5, STRANGER, 0x60, 30000);
    CHECK(spy.events == 2 && flap_passage_slot(&f, newest(&f)) == 0);
    check_number(&f, newest(&f), "0908070605");
    CHECK(flap_assign_chip(&f, f.passage_id, 3) && flap_passage_slot(&f, newest(&f)) == 3);
}

static void test_chip_key_needs_the_record_without_chip(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, MILO, 0x60, 1000);
    send_one(&f, 3, STRANGER, 0x60, 2000);
    CHECK(!f.st.chip_key.known);
    send_one(&f, 4, BLANK, 0x62, 3000);
    CHECK(f.st.chip_key.known == 1 && flap_passage_slot(&f, &f.passages[0]) == 1 &&
          flap_passage_slot(&f, &f.passages[1]) == 2);

    // without any configured number nothing is learned
    flap_t g = make(false, false);
    send_one(&g, 1, LUNA, 0x60, 0);
    send_one(&g, 2, BLANK, 0x62, 1000);
    CHECK(!g.st.chip_key.known);
}

static void test_chip_key_recovers_from_an_unusual_order(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, BLANK, 0x62, 0);       // first alone: the pet then looks like the blank
    send_one(&f, 2, LUNA, 0x60, 1000);
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET);
    send_one(&f, 3, BLANK, 0x62, 3000);    // more frequent: it is the one without chip
    CHECK(flap_passage_slot(&f, newest(&f)) == FLAP_NOT_A_PET && flap_passage_slot(&f, &f.passages[1]) == 1);
    // and a rarer pet does not take its place afterwards
    send_one(&f, 4, LUNA, 0x60, 9000);
    CHECK(flap_passage_slot(&f, newest(&f)) == 1);
}

static void test_chip_key_moves_the_pets_seen_just_before(void)
{
    flap_t f = make_numbered();
    // direction already calibrated for this session
    f.st.calib.out_known = 1;
    memcpy(f.st.calib.hdr, HDR, 2);
    f.st.calib.out[0][0] = 0x60 ^ key(23);
    f.st.calib.out[0][1] = 0x40 ^ key(24);
    send_one(&f, 1, LUNA, 0x60, 0);
    CHECK(spy.events == 0);
    send_one(&f, 2, BLANK, 0x62, 2000);
    CHECK(spy.events == 1 && f.st.location[0] == FLAP_LOC_OUTSIDE);
    send_one(&f, 3, BLANK, 0x62, 4000);
    CHECK(spy.events == 1);                 // once only
}

static void test_chip_key_follows_the_session_and_survives_reboots(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);

    flap_state_t saved = f.st;
    flap_t g;
    flap_init(&g, &f.cfg, &OPS, &saved);
    send_one(&g, 3, MILO, 0x60, 10000);     // no blank needed after a restart
    CHECK(flap_passage_slot(&g, newest(&g)) == 2);

    // after a new pairing the key is found again, without any naming
    other_session = true;
    send_one(&g, 4, MILO, 0x60, 20000);
    CHECK(flap_passage_slot(&g, newest(&g)) == 0);
    send_one(&g, 5, BLANK, 0x62, 21000);
    CHECK(flap_passage_slot(&g, &g.passages[1]) == 2);
    other_session = false;

    flap_reset_calibration(&g);
    CHECK(!g.st.chip_key.known && flap_passage_slot(&g, newest(&g)) == 0);
}

static flap_t make_unnumbered(const char *country)
{
    flap_t f = make(false, false);
    other_session = false;
    f.cfg.home_country = flap_country_number(country);
    return f;
}

static void test_countries_and_chip_lists(void)
{
    CHECK(flap_country_number("FR") == 250 && flap_country_number("gb") == 826);
    CHECK(!flap_country_number("XX") && !flap_country_number("") && !flap_country_number("F"));
    flap_cfg_t cfg;
    char list[200];
    CHECK(flap_parse_chips("3:250.269500000002,1:0a1b2c3d4e", &cfg));
    flap_format_chips(&cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:0a1b2c3d4e,3:250269500000002"));
    CHECK(!flap_parse_chips("1:250268500000001,2:250268500000001", &cfg));    // used twice
    uint8_t number[FLAP_CHIP_LEN];
    CHECK(flap_parse_chip("250 268 500000001", number) && !flap_parse_chip("1:250268500000001", number));
}

static void test_chips_discovered_without_configuration(void)
{
    flap_t f = make_unnumbered("FR");
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    CHECK(!f.st.chip_key.known);            // one pet and one blank cannot be told apart yet
    send_one(&f, 3, FELIX, 0x60, 2000);     // two numbers of the country: only one key explains them
    CHECK(f.st.chip_key.known == 1);
    check_number(&f, &f.passages[0], "250268500000001");
    check_number(&f, &f.passages[2], "250269500000002");
    CHECK(flap_passage_slot(&f, &f.passages[1]) == FLAP_NOT_A_PET);

    uint8_t fresh[4][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, fresh, 4) == 2 && flap_new_chips(&f, fresh, 1) == 1);
    CHECK(flap_new_chips(&f, fresh, 4) == 2);
    CHECK(flap_add_pet(&f, fresh[0], "luna") == 1);        // joins the pet of that name
    CHECK(f.cfg_dirty && f.cfg.numbered == 1);
    CHECK(flap_add_pet(&f, fresh[1], "Felix") == 3);       // takes a free slot
    CHECK(flap_new_chips(&f, fresh, 4) == 0);
    CHECK(flap_passage_slot(&f, &f.passages[0]) == 1 && flap_passage_slot(&f, &f.passages[2]) == 3);
    char list[200];
    flap_format_chips(&f.cfg, list, sizeof list);
    CHECK(!strcmp(list, "1:250268500000001,3:250269500000002"));

    // the same chip renames its pet; invalid values are refused
    uint8_t felix[FLAP_CHIP_LEN], none[FLAP_CHIP_LEN] = { 0 };
    CHECK(flap_parse_chip("250269500000002", felix));
    CHECK(flap_add_pet(&f, felix, "Felix II") == 3 && !strcmp(f.cfg.pets[2], "Felix II"));
    CHECK(!flap_add_pet(&f, felix, "a,b") && !flap_add_pet(&f, felix, "") && !flap_add_pet(&f, none, "x"));
}

static void test_discovery_with_one_pet_waits_for_the_blank_to_stand_out(void)
{
    flap_t f = make_unnumbered("FR");
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    send_one(&f, 3, LUNA, 0x60, 2000);
    send_one(&f, 4, BLANK, 0x62, 3000);
    send_one(&f, 5, BLANK, 0x62, 4000);
    CHECK(!f.st.chip_key.known);
    send_one(&f, 6, BLANK, 0x62, 5000);
    CHECK(f.st.chip_key.known == 1);
    check_number(&f, &f.passages[0], "250268500000001");
    uint8_t fresh[2][FLAP_CHIP_LEN];
    CHECK(flap_new_chips(&f, fresh, 2) == 1);
}

static void test_discovery_needs_numbers_that_look_like_microchips(void)
{
    flap_t f = make_unnumbered("DE");       // the French numbers mean nothing here
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    send_one(&f, 3, FELIX, 0x60, 2000);
    send_one(&f, 4, BLANK, 0x62, 3000);
    CHECK(!f.st.chip_key.known);

    flap_t g = make_unnumbered("");         // a manufacturer code is recognised anywhere
    send_one(&g, 1, MAKER, 0x60, 0);
    send_one(&g, 2, BLANK, 0x62, 1000);
    send_one(&g, 3, BLANK, 0x62, 2000);
    send_one(&g, 4, BLANK, 0x62, 3000);
    CHECK(g.st.chip_key.known == 1);
    check_number(&g, &g.passages[0], "985000000000003");
}

static void test_naming_a_readable_chip_stores_its_number(void)
{
    flap_t f = make_numbered();
    send_one(&f, 1, LUNA, 0x60, 0);
    send_one(&f, 2, BLANK, 0x62, 1000);
    send_one(&f, 3, STRANGER, 0x60, 2000);
    const uint32_t id = f.passage_id;
    CHECK(flap_assign_chip(&f, id, 4) && f.cfg_dirty && (f.cfg.numbered & 8));
    CHECK(!memcmp(f.cfg.numbers[3], STRANGER_NUMBER, FLAP_CHIP_LEN));
    CHECK(flap_passage_slot(&f, newest(&f)) == 4);

    // so the pet is still known after a new pairing
    other_session = true;
    send_one(&f, 4, STRANGER, 0x60, 10000);
    send_one(&f, 5, BLANK, 0x62, 11000);
    CHECK(flap_passage_slot(&f, &f.passages[3]) == 4);

    CHECK(flap_assign_chip(&f, f.passages[3].id, FLAP_NOT_A_PET) && !(f.cfg.numbered & 8));
    CHECK(flap_passage_slot(&f, &f.passages[3]) == FLAP_NOT_A_PET);
    other_session = false;
}

static void test_garbage_frames_are_safe(void)
{
    flap_t f = make(true, true);
    uint32_t seed = 1;
    for (int i = 0; i < 200000; i++) {
        uint8_t b[127];
        seed = seed * 1103515245u + 12345u;
        int n = (int)((seed >> 16) % sizeof b);
        for (int j = 0; j < n; j++) { seed = seed * 1103515245u + 12345u; b[j] = (uint8_t)(seed >> 16); }
        if (n > 0) b[0] = 0x01;
        if (n > 4 && (i & 1)) { b[2] = HDR[0]; b[3] = HDR[1]; b[4] = (uint8_t)((n - 2) ^ key(4)); }
        flap_handle_frame(&f, b, n, at(i % 24, i % 60, 0), i);
    }
}

int main(void)
{
    test_learns_key_and_pushes_after_parity();
    test_skips_clock_near_top_of_hour_or_without_time();
    test_timezone_mismatch_never_pushes_key();
    test_relearns_corrupt_clock_key();
    test_resync_key();
    test_session_eviction_keeps_active();
    test_lock_report_and_dedup();
    test_battery();
    test_16b_battery_updates_lock();
    test_curfew_schedule_and_telemetry();
    test_command_status_failures();
    test_lock_refused_without_verified_key();
    test_in_out_looked_in();
    test_toggle_on_in();
    test_unknown_exit_inference();
    test_curfew_wrap_and_tried_to_go_out();
    test_flip();
    test_set_pet_location();
    test_names_and_parsing();
    test_key_proof_needs_enough_hours();
    test_wrong_offset_is_never_proven();
    test_false_verification_is_revoked();
    test_clock_sync_sequence();
    test_clock_sync_on_dst_and_wrong_flap_clock();
    test_clock_sync_failures();
    test_rename_and_unnamed_pets();
    test_long_report_needs_names_and_direction();
    test_long_report_labelled_when_coming_in();
    test_long_report_repeats_and_second_record();
    test_values_of_no_pet_are_ignored_and_reset();
    test_calibration_belongs_to_a_session_and_survives_reboots();
    test_chip_numbers_parsing();
    test_chips_recognised_by_number();
    test_chip_key_needs_the_record_without_chip();
    test_chip_key_recovers_from_an_unusual_order();
    test_chip_key_moves_the_pets_seen_just_before();
    test_chip_key_follows_the_session_and_survives_reboots();
    test_countries_and_chip_lists();
    test_chips_discovered_without_configuration();
    test_discovery_with_one_pet_waits_for_the_blank_to_stand_out();
    test_discovery_needs_numbers_that_look_like_microchips();
    test_naming_a_readable_chip_stores_its_number();
    test_garbage_frames_are_safe();
    printf("All flap tests passed\n");
    return 0;
}
