// Host unit tests for src/record.c.
//
//   gcc -std=gnu11 -Wall -Wextra -Werror -I src src/record.c test/test_record.c -o test_record && ./test_record
#include "record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

#define UTC 1796042520LL    // 2026-11-30 12:42:00

static const uint8_t HDR[2] = { 0x3a, 0xc5 };    // session, as the flap sends it
static const uint8_t CHIP[REC_TARGET_LEN] = { 0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x00, 0x03 };

static uint8_t stream(int i) { return (uint8_t)(0x5b + i * 29); }

// Enciphers the plain bytes 4.. of a frame and ends it with its checksum.
static void seal(uint8_t *b, size_t n, const uint8_t *plain, bool from_hub)
{
    uint8_t x = 0xb9;
    for (size_t i = 4; i < n - 1; i++) {
        if (i != 5) x ^= plain[i];
    }
    b[0] = 0x01;
    b[1] = 0x44;
    b[2] = from_hub ? HDR[0] ^ 0x07 : HDR[0];
    b[3] = HDR[1];
    for (size_t i = 4; i < n; i++) b[i] = (uint8_t)((i == n - 1 ? x : plain[i]) ^ stream((int)i));
}

static void setting(uint8_t b[25], const uint8_t *target, uint8_t value, uint8_t place, uint8_t end,
                    unsigned number, int64_t made)
{
    uint8_t p[25] = { [4] = 23, [5] = 0x91, [6] = 0x11, [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8) };
    rec_pack_time(made, p + 10);
    memcpy(p + 14, target, REC_TARGET_LEN);
    p[21] = value;
    p[22] = place;
    p[23] = end;
    seal(b, 25, p, true);
}

// The report of the flap: the record of the setting, then others the module ignores.
static void report(uint8_t b[69], const uint8_t *target, uint8_t value, uint8_t place, unsigned number, int64_t made)
{
    uint8_t p[69];
    for (int i = 0; i < 69; i++) p[i] = (uint8_t)(i * 7);
    p[4] = 67;
    p[5] = 0x91;
    p[6] = 18;
    p[7] = 0x11;
    p[8] = 0;
    p[9] = (uint8_t)number;
    p[10] = (uint8_t)(number >> 8);
    rec_pack_time(made, p + 11);
    memcpy(p + 15, target, REC_TARGET_LEN);
    p[22] = value;
    p[23] = place;
    p[24] = 0;
    seal(b, 69, p, false);
}

static void ack(uint8_t b[18], uint8_t type, unsigned number, int64_t made)
{
    uint8_t p[18] = { [4] = 16, [5] = 0x91, [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8), [14] = type };
    rec_pack_time(made, p + 10);
    seal(b, 18, p, true);
}

// A change of the lock heard through another hub, as captured: setting, report, ack.
typedef struct {
    uint8_t s[25], r[69], a[18];
} change_t;

static change_t change(unsigned record, uint8_t acked, unsigned acked_number, int64_t at)
{
    change_t c;
    setting(c.s, REC_FLAP, REC_KEEP_IN, 0, REC_FLAP_END, 0x0cea, at);
    report(c.r, REC_FLAP, REC_KEEP_IN, 0, record, at - 8);    // the flap clock is a little late
    ack(c.a, acked, acked_number, at + 7);
    return c;
}

static bool hear(const change_t *c, int64_t at, int64_t report_delay, int64_t ack_delay, rec_key_t *key)
{
    rec_learn_t l = { 0 };
    CHECK(!rec_hear_command(&l, c->s, 25, at + 3, key));
    rec_hear_report(&l, c->r, 69, at + 3 + report_delay);
    return rec_hear_command(&l, c->a, 18, at + 3 + report_delay + ack_delay, key);
}

// A curfew command (59 bytes, REC_CURFEW) and the report answering it (60), arbitrary content:
// rec_solve_further is not told what either one means, only that they agree.
static void curfew_setting(uint8_t b[59], unsigned number, int64_t made)
{
    uint8_t p[59] = { [4] = 57, [5] = 0x91, [6] = REC_CURFEW, [8] = (uint8_t)number, [9] = (uint8_t)(number >> 8) };
    rec_pack_time(made, p + 10);
    for (int i = 14; i < 58; i++) p[i] = (uint8_t)(i * 13 + 1);
    seal(b, 59, p, true);
}

static void curfew_report(uint8_t b[60], unsigned number, int64_t made)
{
    uint8_t p[60] = { [4] = 58, [5] = 0x91, [6] = 52, [7] = REC_CURFEW,
                       [9] = (uint8_t)number, [10] = (uint8_t)(number >> 8) };
    rec_pack_time(made, p + 11);
    for (int i = 15; i < 59; i++) p[i] = (uint8_t)((i - 1) * 13 + 1);
    seal(b, 60, p, false);
}

static void check_key(const rec_key_t *key)
{
    CHECK(key->valid && !memcmp(key->hdr, HDR, 2) && key->number == 0x0cea);
    CHECK(key->raw5 == (0x91 ^ stream(5)));
    for (int i = 4; i < REC_KEY_LEN; i++) {
        if (i != 5) CHECK(key->k[i] == stream(i));
    }
}

static void test_pack_time(void)
{
    uint8_t t[4];
    rec_pack_time(UTC, t);
    const uint8_t noon[4] = { 0x80, 0xca, 0xfc, 0x6a };
    CHECK(!memcmp(t, noon, 4));
    rec_pack_time(1835481599, t);    // 2028-02-29 23:59:59
    uint32_t v = (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
    CHECK(v == (28u << 26 | 2u << 22 | 29u << 17 | 23u << 12 | 59u << 6 | 59u));
    rec_pack_time(1798761600, t);    // 2027-01-01 00:00:00
    v = (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
    CHECK(v == (27u << 26 | 1u << 22 | 1u << 17));
}

static void test_key_learnt_from_a_change(void)
{
    // every second of a few minutes: the time has to be found from the command itself
    for (int s = 0; s < 600; s += 7) {
        change_t c = change(0x0154, 0x11, 0x0154, UTC + s);
        rec_key_t key = { 0 };
        CHECK(hear(&c, UTC + s, 5, 5, &key));
        check_key(&key);
    }
    // the acknowledgement of the status record following that of the setting, across a carry
    change_t c = change(0x01ff, 0x0d, 0x0200, UTC);
    rec_key_t key = { 0 };
    CHECK(hear(&c, UTC, 5, 5, &key));
    check_key(&key);
}

static void test_no_key_from_frames_that_do_not_follow(void)
{
    rec_key_t key = { 0 };
    change_t good = change(0x0154, 0x11, 0x0154, UTC);
    CHECK(!hear(&good, UTC, 40, 5, &key));      // report long after the setting
    CHECK(!hear(&good, UTC, 5, 300, &key));     // acknowledgement long after the report
    CHECK(!hear(&good, UTC + 900, 5, 5, &key)); // clock a quarter of an hour off
    change_t movement = change(0x0154, 0x13, 0x0154, UTC);
    CHECK(!hear(&movement, UTC, 5, 5, &key));   // acknowledgement of a movement
    change_t damaged = good;
    damaged.s[18] ^= 0x10;
    CHECK(!hear(&damaged, UTC, 5, 5, &key));
    damaged = good;
    damaged.a[12] ^= 0x01;
    CHECK(!hear(&damaged, UTC, 5, 5, &key));
    damaged = good;
    damaged.a[3] ^= 1;                          // another session
    CHECK(!hear(&damaged, UTC, 5, 5, &key));
    damaged = good;
    damaged.r[2] ^= 1;
    CHECK(!hear(&damaged, UTC, 5, 5, &key));
    CHECK(!key.valid);

    // a second change made before the flap has reported the first one: its report must not
    // be taken for that of the second
    uint8_t second[25];
    const uint8_t values[] = { REC_UNLOCKED, REC_KEEP_OUT };
    for (int i = 0; i < 2; i++) {
        setting(second, REC_FLAP, values[i], 0, REC_FLAP_END, 0x0ceb, UTC + 2);
        rec_learn_t quick = { 0 };
        rec_hear_command(&quick, second, 25, UTC + 5, &key);
        rec_hear_report(&quick, good.r, 69, UTC + 6);
        CHECK(!rec_hear_command(&quick, good.a, 18, UTC + 10, &key));
    }
    // nor for the same chip kept indoors, then let out
    change_t chip = good;
    setting(chip.s, CHIP, REC_OUTDOOR, 6, 0, 0x0ceb, UTC);
    report(chip.r, CHIP, REC_INDOOR, 6, 0x0154, UTC - 8);
    CHECK(!hear(&chip, UTC, 5, 5, &key) && !key.valid);
    report(chip.r, CHIP, REC_OUTDOOR, 6, 0x0154, UTC - 8);
    CHECK(hear(&chip, UTC, 5, 5, &key));
    key.valid = 0;

    // a report heard before the setting does not count
    rec_learn_t l = { 0 };
    rec_hear_report(&l, good.r, 69, UTC);
    rec_hear_command(&l, good.s, 25, UTC + 3, &key);
    CHECK(!rec_hear_command(&l, good.a, 18, UTC + 10, &key));
}

static void test_other_reports_in_between(void)
{
    change_t c = change(0x0154, 0x11, 0x0154, UTC);
    uint8_t other[38] = { 0x01, 0, HDR[0], HDR[1], 9, 9, 9 };
    rec_learn_t l = { 0 };
    rec_key_t key = { 0 };
    rec_hear_command(&l, c.s, 25, UTC + 3, &key);
    rec_hear_report(&l, c.r, 69, UTC + 8);
    rec_hear_report(&l, other, sizeof other, UTC + 9);
    CHECK(rec_hear_command(&l, c.a, 18, UTC + 10, &key));
    check_key(&key);
}

static void test_read_and_build(void)
{
    change_t c = change(0x0154, 0x11, 0x0154, UTC);
    rec_key_t key = { 0 };
    CHECK(hear(&c, UTC, 5, 5, &key));
    rec_setting_t s;
    CHECK(rec_read_command(&key, c.s, 25, &s));
    CHECK(!memcmp(s.target, REC_FLAP, 7) && s.value == REC_KEEP_IN && !s.place && s.end == REC_FLAP_END);
    CHECK(s.number == 0x0cea);
    CHECK(rec_read_report(&key, c.r, 69, &s));
    CHECK(!memcmp(s.target, REC_FLAP, 7) && s.value == REC_KEEP_IN && s.number == 0x0154);
    CHECK(!rec_read_command(&key, c.r, 69, &s) && !rec_read_report(&key, c.s, 25, &s));
    CHECK(!rec_read_report(&key, c.r, 68, &s));     // not the length it says

    // a command built for a chip is the one the other hub would send
    uint8_t expected[25], built[25];
    setting(expected, CHIP, REC_INDOOR, 6, 0, 0x0ceb, UTC + 100);
    rec_setting_t indoor = { .value = REC_INDOOR, .place = 6, .number = 0x0ceb };
    memcpy(indoor.target, CHIP, 7);
    rec_build(&key, &indoor, UTC + 100, built);
    CHECK(built[1] == 0 && built[0] == 1 && !memcmp(built + 2, expected + 2, 23));
    CHECK(rec_read_command(&key, built, 25, &s) && !memcmp(s.target, CHIP, 7) && s.place == 6);

    key.hdr[1] ^= 1;
    CHECK(!rec_read_command(&key, c.s, 25, &s) && !rec_read_report(&key, c.r, 69, &s));
    key.hdr[1] ^= 1;
    key.valid = 0;
    CHECK(!rec_read_command(&key, c.s, 25, &s));
}

static void test_list_request_answer_and_ack(void)
{
    change_t c = change(0x0154, 0x11, 0x0154, UTC);
    rec_key_t key = { 0 };
    CHECK(hear(&c, UTC, 5, 5, &key));

    uint8_t expected[18], built[18];
    ack(expected, 0x11, 0x0184, UTC + 50);
    rec_build_ack(&key, 0x0184, UTC + 50, built);
    CHECK(built[1] == 0 && !memcmp(built + 2, expected + 2, 16));
    uint8_t p[18] = { [4] = 16, [5] = 0x91, [6] = 0x01, [8] = 0xf8, [9] = 0x0c, [14] = 0x11, [16] = 0xff };
    rec_pack_time(UTC + 60, p + 10);
    seal(expected, 18, p, true);
    rec_build_list_request(&key, 0x0cf8, UTC + 60, built);
    CHECK(built[1] == 0 && !memcmp(built + 2, expected + 2, 16));

    uint8_t a[38], plain[38] = { [4] = 36, [5] = 0x91, [6] = 11, [9] = 0xf8, [10] = 0x0c, [15] = 0x01,
                                 [18] = 18, [19] = 0x11, [21] = 0x83, [22] = 0x01 };
    seal(a, 38, plain, false);
    uint16_t record = 0;
    CHECK(rec_read_answer(&key, a, 38, 0x0cf8, &record) && record == 0x0183);
    CHECK(!rec_read_answer(&key, a, 38, 0x0cf9, &record) && !rec_read_answer(&key, a, 37, 0x0cf8, &record));
    uint8_t bare[19], q[19] = { [4] = 17, [5] = 0x91, [6] = 11, [9] = 0xfd, [10] = 0x0c, [15] = 0x11 };
    seal(bare, 19, q, false);
    CHECK(rec_read_ack(&key, bare, 19, 0x0cfd) && !rec_read_ack(&key, bare, 19, 0x0cfc));
    CHECK(!rec_read_ack(&key, bare, 18, 0x0cfd) && !rec_read_ack(&key, a, 38, 0x0cf8));
    q[15] = 0x01;       // acknowledges a request, not a setting
    seal(bare, 19, q, false);
    CHECK(!rec_read_ack(&key, bare, 19, 0x0cfd));
    CHECK(rec_report_type(&key, a, 38) == 0x00);
    CHECK(rec_report_type(&key, c.r, 69) == 0x11);

    uint8_t move[38], m[38] = { [4] = 36, [5] = 0x91, [6] = 30, [7] = REC_PASSAGE };
    seal(move, 38, m, false);
    CHECK(rec_report_type(&key, move, 38) == REC_PASSAGE);
    CHECK(rec_report_type(&key, move, 37) == -1);       // not the length it says
    move[3] ^= 1;
    CHECK(rec_report_type(&key, move, 38) == -1);       // another session
    key.valid = 0;
    CHECK(!rec_read_answer(&key, a, 38, 0x0cf8, &record) && rec_report_type(&key, a, 38) == -1);
}

static void test_direction_and_battery(void)
{
    change_t c = change(0x0154, 0x11, 0x0154, UTC);
    rec_key_t key = { 0 };
    CHECK(hear(&c, UTC, 5, 5, &key));

    uint8_t move[38], m[38] = { [4] = 36, [5] = 0x91, [6] = 30, [7] = REC_PASSAGE };
    seal(move, 38, m, false);
    CHECK(rec_read_direction(&key, move, 38) == REC_WENT_OUT);
    m[23] = m[24] = 1;
    seal(move, 38, m, false);
    CHECK(rec_read_direction(&key, move, 38) == REC_CAME_IN);
    m[23] = 2;
    m[24] = 0;
    seal(move, 38, m, false);
    CHECK(rec_read_direction(&key, move, 38) == 0x0200);
    CHECK(rec_read_direction(&key, move, 37) == -1);        // not the length it says
    CHECK(rec_read_direction(&key, c.r, 69) == -1);         // a setting
    m[7] = 0x0d;                                            // the state of the flap
    seal(move, 38, m, false);
    CHECK(rec_read_direction(&key, move, 38) == -1);

    // 6126 mV, then the record of another type the module ignores
    uint8_t power[57], p[57] = { [4] = 55, [5] = 0x91, [6] = 24, [7] = 0x0c, [15] = 0xee, [16] = 0x17,
                                 [31] = 24, [32] = 0x10 };
    seal(power, 57, p, false);
    uint16_t millivolts = 0;
    CHECK(rec_read_battery(&key, power, 57, &millivolts) && millivolts == 6126);
    CHECK(!rec_read_battery(&key, power, 56, &millivolts) && rec_read_direction(&key, power, 57) == -1);
    CHECK(!rec_read_battery(&key, move, 38, &millivolts));
    p[17] = 1;                                              // no battery gives such a voltage
    seal(power, 57, p, false);
    CHECK(!rec_read_battery(&key, power, 57, &millivolts));
    p[17] = 0;
    seal(power, 57, p, false);
    power[3] ^= 1;                                          // another session
    CHECK(!rec_read_battery(&key, power, 57, &millivolts));
    power[3] ^= 1;
    key.valid = 0;
    CHECK(!rec_read_battery(&key, power, 57, &millivolts) && millivolts == 6126);
}

static void test_other_types_and_time_command(void)
{
    change_t c = change(0x0154, 0x11, 0x0154, UTC);
    rec_key_t key = { 0 };
    CHECK(hear(&c, UTC, 5, 5, &key));

    // the first record of a report, whatever its type: the echo of a register or time command,
    // a curfew, what the flap sends when a pet is added, a battery
    static const struct { uint8_t length, type; size_t n; } records[] = {
        { 13, REC_REGISTER, 33 }, { 13, REC_TIME, 33 }, { 52, REC_CURFEW, 59 }, { 18, REC_LEARNT, 59 },
        { 24, 0x0c, 57 }, { 30, 0x0d, 38 }, { 11, 0x00, 30 },
    };
    for (size_t i = 0; i < sizeof records / sizeof *records; i++) {
        uint8_t report_b[127], p[127] = { 0 };
        p[4] = (uint8_t)(records[i].n - 2);
        p[5] = 0x91;
        p[6] = records[i].length;
        p[7] = records[i].type;
        seal(report_b, records[i].n, p, false);
        CHECK(rec_report_type(&key, report_b, records[i].n) == records[i].type);
    }
    uint8_t odd[38], o[38] = { [4] = 36, [5] = 0x91, [6] = 29, [7] = REC_PASSAGE };    // no such length
    seal(odd, 38, o, false);
    CHECK(rec_report_type(&key, odd, 38) == -1);

    // the time command is the one the official hub sent: a type 07 record, its five data bytes
    uint8_t built[REC_TIME_LEN], plain[REC_TIME_LEN];
    rec_build_time(&key, 0x0c0d, UTC + 10, built);
    CHECK(built[0] == 1 && built[1] == 0 && built[2] == (HDR[0] ^ 0x07) && built[3] == HDR[1]);
    for (int i = 4; i < REC_TIME_LEN; i++) plain[i] = built[i] ^ stream(i);
    uint8_t when[4], check = 0xb9;
    rec_pack_time(UTC + 10, when);
    CHECK(plain[4] == REC_TIME_LEN - 2 && plain[6] == REC_TIME && plain[7] == 0);
    CHECK(plain[8] == 0x0d && plain[9] == 0x0c && !memcmp(plain + 10, when, 4));
    const uint8_t data[5] = { 0, 0, 0, 0, 0x03 };
    CHECK(!memcmp(plain + 14, data, 5));
    for (int i = 4; i < REC_TIME_LEN; i++) {
        if (i != 5) check ^= plain[i];
    }
    CHECK(check == 0);      // the checksum makes the XOR of the plain bytes 0xb9

    // the flap acknowledges it with the number of the command and the type
    uint8_t answer[REC_BARE_ACK_LEN], a[REC_BARE_ACK_LEN] = { [4] = 17, [5] = 0x91, [6] = 11, [9] = 0x0d,
                                                              [10] = 0x0c, [15] = REC_TIME };
    seal(answer, sizeof answer, a, false);
    CHECK(rec_read_ack_of(&key, answer, sizeof answer, 0x0c0d, REC_TIME));
    CHECK(!rec_read_ack_of(&key, answer, sizeof answer, 0x0c0d, 0x11) && !rec_read_ack(&key, answer, sizeof answer, 0x0c0d));
    CHECK(!rec_read_ack_of(&key, answer, sizeof answer, 0x0c0e, REC_TIME));

    // clearing the curfew the flap keeps itself: a type 12 record, 4 disabled windows
    uint8_t cbuilt[REC_CURFEW_LEN], cplain[REC_CURFEW_LEN];
    rec_build_curfew_clear(&key, 0x0c10, UTC + 20, cbuilt);
    CHECK(cbuilt[0] == 1 && cbuilt[1] == 0 && cbuilt[2] == (HDR[0] ^ 0x07) && cbuilt[3] == HDR[1]);
    for (int i = 4; i < REC_CURFEW_LEN; i++) cplain[i] = cbuilt[i] ^ (i < REC_KEY_LEN ? stream(i) : 0);
    uint8_t cwhen[4];
    check = 0xb9;
    rec_pack_time(UTC + 20, cwhen);
    CHECK(cplain[4] == REC_CURFEW_LEN - 2 && cplain[6] == REC_CURFEW && cplain[7] == 0);
    CHECK(cplain[8] == 0x10 && cplain[9] == 0x0c && !memcmp(cplain + 10, cwhen, 4));
    static const uint8_t UNUSED[9] = { 0x00, 0x00, 0x42, 0x00, 0x00, 0x00, 0x42, 0x00, 0x06 };
    for (int i = 0; i < 8; i++) CHECK(cplain[14 + i] == 0);         // the 8 bytes not understood
    for (int i = 0; i < 4; i++) CHECK(!memcmp(cplain + 22 + i * 9, UNUSED, 9));
    for (int i = 4; i < REC_CURFEW_LEN; i++) {
        if (i != 5) check ^= cplain[i];
    }
    CHECK(check == 0);
}

static void test_first_record_told_from_a_setting_command(void)
{
    rec_learn_t l = { 0 };
    uint8_t s[25], r[38] = { 0 }, p[38] = { [4] = 36, [5] = 0x91, [6] = 30, [7] = REC_PASSAGE };
    CHECK(rec_first_record(&l, r, 38) == -1);            // no command heard yet
    setting(s, REC_FLAP, REC_KEEP_IN, 0, REC_FLAP_END, 0x0cea, UTC);
    CHECK(!rec_hear_command(&l, s, 25, UTC + 3, NULL));
    seal(r, 38, p, false);
    CHECK(rec_first_record(&l, r, 38) == REC_FIRST_PASSAGE);
    CHECK(rec_first_record(&l, r, 37) == -1);            // not the length it says
    p[7] = 0x0d;                                         // the state of the flap, same length
    seal(r, 38, p, false);
    CHECK(rec_first_record(&l, r, 38) == REC_FIRST_OTHER);
    // the echo of a setting, with an acknowledgement after it, and a curfew or a battery
    static const uint8_t lengths[] = { 18, 11, 13, 24, 52 };
    for (size_t i = 0; i < sizeof lengths; i++) {
        p[6] = lengths[i];
        p[7] = 0x11;
        seal(r, 38, p, false);
        CHECK(rec_first_record(&l, r, 38) == REC_FIRST_OTHER);
    }
    p[6] = 29;                                           // no kind of record
    seal(r, 38, p, false);
    CHECK(rec_first_record(&l, r, 38) == -1);
    p[6] = 30;
    p[7] = REC_PASSAGE;
    seal(r, 38, p, false);
    r[3] ^= 1;                                           // another session
    CHECK(rec_first_record(&l, r, 38) == -1);
    r[3] ^= 1;
    r[4] ^= 1;                                           // its length is not the one it hides
    CHECK(rec_first_record(&l, r, 38) == -1);
}

static void test_unpack_time_is_the_reverse_of_pack(void)
{
    uint8_t t[4];
    const int64_t samples[] = { UTC, 1796754514LL, 1767225600LL, 1709164800LL, 1735689599LL, 1930000000LL };
    for (size_t i = 0; i < sizeof samples / sizeof samples[0]; i++) {
        rec_pack_time(samples[i], t);
        CHECK(rec_unpack_time(t) == samples[i]);
    }
}

static void test_garbage_is_safe(void)
{
    rec_learn_t l = { 0 };
    rec_key_t key = { 0 };
    uint8_t b[127];
    srand(1);
    for (int i = 0; i < 200000; i++) {
        size_t n = i & 1 ? (i & 2 ? 25 : 18) : (size_t)(rand() % (int)sizeof b);
        for (size_t j = 0; j < sizeof b; j++) b[j] = (uint8_t)rand();
        b[0] = 0x01;
        b[2] = i & 1 ? HDR[0] ^ 0x07 : HDR[0];
        b[3] = HDR[1];
        if (i & 1) CHECK(!rec_hear_command(&l, b, n, UTC + i % 60, &key));
        else rec_hear_report(&l, b, n, UTC + i % 60);
    }
    CHECK(!key.valid);
}

static void test_solve_further_from_a_curfew(void)
{
    int64_t at = UTC;
    uint8_t s[59], r[60], a[18];
    curfew_setting(s, 0x0cea, at);
    curfew_report(r, 0x0cea, at - 8);
    ack(a, REC_CURFEW, 0x0cea, at + 7);

    rec_deep_key_t key = { 0 };
    uint8_t type = 0;
    CHECK(rec_solve_further(s, 59, at + 3, r, 60, at + 5, a, 18, at + 7, &key, &type));
    CHECK(key.valid && type == REC_CURFEW);
    CHECK(!memcmp(key.hdr, HDR, 2));
    CHECK(key.raw5 == (uint8_t)(0x91 ^ stream(5)));
    for (int i = 4; i <= 57; i++) {
        if (i != 5) CHECK(key.k[i] == stream(i));
    }
    CHECK(key.number == 0x0cea);

    // the acknowledgement of the status that automatically follows works just as well
    rec_deep_key_t key2 = { 0 };
    ack(a, 0x0d, 0x0ceb, at + 7);    // TYPE_STATUS, private to record.c
    CHECK(rec_solve_further(s, 59, at + 3, r, 60, at + 5, a, 18, at + 7, &key2, NULL));
    for (int i = 4; i <= 57; i++) {
        if (i != 5) CHECK(key2.k[i] == stream(i));
    }
}

// A report may run on with other records besides the one answering the command: only a
// minimum length is asked of it.
static void test_solve_further_accepts_a_longer_report(void)
{
    int64_t at = UTC;
    uint8_t s[59], a[18];
    curfew_setting(s, 0x0cea, at);
    ack(a, REC_CURFEW, 0x0cea, at + 7);

    uint8_t p[75] = { 0 };
    for (int i = 59; i < 75; i++) p[i] = (uint8_t)(i * 7);    // another record follows, content unused
    p[4] = 73;
    p[5] = 0x91;
    p[6] = 52;
    p[7] = REC_CURFEW;
    p[9] = (uint8_t)0x0cea;
    p[10] = (uint8_t)(0x0cea >> 8);
    rec_pack_time(at - 8, p + 11);
    for (int i = 15; i < 59; i++) p[i] = (uint8_t)((i - 1) * 13 + 1);
    uint8_t r[75];
    seal(r, 75, p, false);

    rec_deep_key_t key = { 0 };
    CHECK(rec_solve_further(s, 59, at + 3, r, 75, at + 5, a, 18, at + 7, &key, NULL));
    for (int i = 4; i <= 57; i++) {
        if (i != 5) CHECK(key.k[i] == stream(i));
    }
}

static void test_solve_further_rejects_mismatches(void)
{
    int64_t at = UTC;
    uint8_t s[59], r[60], a[18];
    curfew_setting(s, 0x0cea, at);
    curfew_report(r, 0x0cea, at - 8);
    ack(a, REC_CURFEW, 0x0cea, at + 7);
    rec_deep_key_t key;

    CHECK(!rec_solve_further(s, 59, at + 3, r, 60, at + 5, a, 18, at + 7 + 60, &key, NULL));   // too late

    uint8_t other_session[18];
    memcpy(other_session, a, 18);
    other_session[3] ^= 1;
    CHECK(!rec_solve_further(s, 59, at + 3, r, 60, at + 5, other_session, 18, at + 7, &key, NULL));

    uint8_t short_report[60];
    memcpy(short_report, r, 60);
    CHECK(!rec_solve_further(s, 59, at + 3, short_report, 59, at + 5, a, 18, at + 7, &key, NULL));

    uint8_t wrong_ack_type[18];
    ack(wrong_ack_type, 0x0b, 0x0cea, at + 7);
    CHECK(!rec_solve_further(s, 59, at + 3, r, 60, at + 5, wrong_ack_type, 18, at + 7, &key, NULL));
}

static void test_read_curfew(void)
{
    // Captured curfew command of session 0x14, clear apart from the zero-key "plain" transform.
    static const uint8_t cmd[REC_CURFEW_LEN] = {
        0x01, 0x47, 0x13, 0x00, 0x39, 0x00, 0x12, 0x00, 0xcd, 0x1f, 0x91, 0x6e,
        0x1f, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0xc0, 0x53,
        0x1f, 0x6b, 0x80, 0x17, 0x1e, 0x6b, 0x06, 0x00, 0xc0, 0x1e, 0x6b, 0x40,
        0xc0, 0x1e, 0x6b, 0x06, 0x00, 0xd0, 0x1e, 0x6b, 0x40, 0xd0, 0x1e, 0x6b,
        0x06, 0x00, 0xe0, 0x1e, 0x6b, 0x40, 0xe0, 0x1e, 0x6b, 0x06, 0x89
    };
    rec_key_t key = { 0 };
    key.valid = 1;
    key.hdr[0] = 0x14;
    key.hdr[1] = 0x00;
    rec_curfew_t c;
    CHECK(rec_read_curfew(&key, cmd, sizeof cmd, &c));
    CHECK(c.number == 8141);
    CHECK(c.time == rec_unpack_time(cmd + 10));
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const uint8_t *e = cmd + 22 + i * REC_CURFEW_ENTRY_LEN;
        CHECK(c.entries[i].valid && c.entries[i].state == e[8]);
        CHECK(!memcmp(c.entries[i].start, e, 4) && !memcmp(c.entries[i].end, e + 4, 4));
        CHECK(rec_unpack_time(c.entries[i].start) && rec_unpack_time(c.entries[i].end));
    }
    char text[256];
    CHECK(rec_format_curfew(&c, text, sizeof text));
    CHECK(strstr(text, "0: 2026-12-15 21:15:00 -> 2026-12-15 01:30:00 unlocked(06)") == text);
    CHECK(strstr(text, "; 1: 2026-12-15 12:00:00 -> 2026-12-15 12:01:00 unlocked(06)"));
    CHECK(strstr(text, "; 3: 2026-12-15 14:00:00 -> 2026-12-15 14:01:00 unlocked(06)"));
    char small[16];
    CHECK(!rec_format_curfew(&c, small, sizeof small));

    uint8_t bad[REC_CURFEW_LEN];
    memcpy(bad, cmd, sizeof bad);
    bad[REC_CURFEW_LEN - 1] ^= 1;
    CHECK(!rec_read_curfew(&key, bad, sizeof bad, &c));    // checksum
    memcpy(bad, cmd, sizeof bad);
    bad[2] ^= 0x07;
    CHECK(!rec_read_curfew(&key, bad, sizeof bad, &c));    // session
    CHECK(!rec_read_curfew(&key, cmd, sizeof cmd - 1, &c)); // length
    memcpy(bad, cmd, sizeof bad);
    bad[6] = 0x11;
    CHECK(!rec_read_curfew(&key, bad, sizeof bad, &c));    // type
    key.valid = 0;
    CHECK(!rec_read_curfew(&key, cmd, sizeof cmd, &c));
}

// The time bytes of a curfew entry, packed independently of record.c (the inverse of
// rec_unpack_curfew_time), for checking what rec_build_curfew stores.
static void test_pack_curfew_time(uint8_t hour, uint8_t min, uint8_t out[3])
{
    out[0] = (uint8_t)((min & 3) << 6);
    out[1] = (uint8_t)(((hour & 0x0f) << 4) | (min >> 2 & 0x0f));
    out[2] = (uint8_t)(hour >> 4 & 1);
}

static void test_build_curfew(void)
{
    // the mirror window of 2026-12-24: keep-in 21:15 -> 01:30, three 1-minute off placeholders
    const rec_curfew_win_t wins[REC_CURFEW_ENTRIES] = {
        { 21, 15, 1, 30, true },
        { 12, 0, 12, 1, false },
        { 13, 0, 13, 1, false },
        { 14, 0, 14, 1, false },
    };
    uint8_t p[REC_CURFEW_LEN] = { 0 };
    p[4] = REC_CURFEW_LEN - 2;
    p[6] = REC_CURFEW;
    p[8] = 0xeb;
    p[9] = 0x0c;
    rec_pack_time(UTC, p + 10);
    p[20] = 0x07;
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        uint8_t *e = p + 22 + i * REC_CURFEW_ENTRY_LEN;
        test_pack_curfew_time(wins[i].start_hour, wins[i].start_min, e);
        test_pack_curfew_time(wins[i].end_hour, wins[i].end_min, e + 4);
        e[2] |= 0x1e;
        e[3] = 0x6b;
        e[6] |= 0x1e;
        e[7] = 0x6b;
        e[8] = wins[i].on ? REC_KEEP_IN : REC_UNLOCKED;
    }
    uint8_t x = 0xb9;
    for (size_t i = 4; i < REC_CURFEW_LEN - 1; i++) {
        if (i != 5) x ^= p[i];
    }
    p[REC_CURFEW_LEN - 1] = x;

    // the session keystream of the flap is zero, so the command comes out as its plaintext
    rec_key_t key = { 0 };
    key.valid = 1;
    key.hdr[0] = HDR[0];
    key.hdr[1] = HDR[1];
    key.raw5 = 0x91;
    uint8_t out[REC_CURFEW_LEN];
    rec_build_curfew(&key, 0x0ceb, UTC, wins, out);

    CHECK(out[0] == 0x01 && out[1] == 0);
    CHECK(out[2] == (uint8_t)(HDR[0] ^ 0x07) && out[3] == HDR[1] && out[5] == 0x91);
    CHECK(out[REC_CURFEW_LEN - 1] == p[REC_CURFEW_LEN - 1]);    // the checksum, plaintext
    for (size_t i = 25; i < REC_CURFEW_LEN - 1; i++) CHECK(out[i] == p[i]);    // entries land verbatim

    // entry 0: 21:15 -> 01:30, keep-in (assert the UNPACK, not the raw flag bytes)
    const uint8_t *e = out + 22;
    uint8_t sh, sm, eh, em;
    rec_unpack_curfew_time(e, &sh, &sm);
    CHECK(sh == 21 && sm == 15);
    CHECK(e[3] == 0x6b);
    rec_unpack_curfew_time(e + 4, &eh, &em);
    CHECK(eh == 1 && em == 30);
    CHECK(e[7] == 0x6b);
    CHECK(e[8] == REC_KEEP_IN);
    // the three placeholders are off
    for (int i = 1; i < REC_CURFEW_ENTRIES; i++) {
        const uint8_t *u = out + 22 + i * REC_CURFEW_ENTRY_LEN;
        rec_unpack_curfew_time(u, &sh, &sm);
        rec_unpack_curfew_time(u + 4, &eh, &em);
        CHECK(sh == 11 + i && sm == 0 && eh == 11 + i && em == 1);
        CHECK(u[3] == 0x6b && u[7] == 0x6b && u[8] == REC_UNLOCKED);
    }

    // the built command reads back through the key that built it, entries and all
    rec_key_t zero = { 0 };
    zero.valid = 1;
    zero.hdr[0] = HDR[0];
    zero.hdr[1] = HDR[1];
    rec_curfew_t c;
    CHECK(rec_read_curfew(&zero, out, sizeof out, &c));
    CHECK(c.number == 0x0ceb && c.time == rec_unpack_time(p + 10));
    CHECK(c.entries[0].valid && c.entries[0].state == REC_KEEP_IN);
    CHECK(!memcmp(c.entries[0].start, p + 22, 4) && !memcmp(c.entries[0].end, p + 26, 4));
    for (int i = 1; i < REC_CURFEW_ENTRIES; i++) CHECK(c.entries[i].state == REC_UNLOCKED);

    // the same command through a nonzero keystream: bytes 25..57 stay plaintext, so the flap
    // still stores the entries verbatim; only bytes 22..24 (inside the keystream) are masked
    for (int i = 0; i < REC_KEY_LEN; i++) key.k[i] = (uint8_t)(0x5b + i * 29);
    uint8_t out2[REC_CURFEW_LEN];
    rec_build_curfew(&key, 0x0ceb, UTC, wins, out2);
    for (size_t i = 25; i < REC_CURFEW_LEN - 1; i++) CHECK(out2[i] == p[i]);
    CHECK(out2[REC_CURFEW_LEN - 1] == p[REC_CURFEW_LEN - 1]);
    for (size_t i = 22; i < 25; i++) CHECK(out2[i] == (uint8_t)(p[i] ^ key.k[i]));
    CHECK(rec_read_curfew(&key, out2, sizeof out2, &c));    // reads back with the same key
    CHECK(!memcmp(c.entries[0].start, p + 22, 4));

    // a report of the flap carrying those entries decodes through rec_read_curfew_report
    uint8_t rep[60] = { 0 };
    rep[0] = 0x01;
    rep[2] = 0x14;
    rep[4] = (uint8_t)(sizeof rep - 2);
    rep[6] = 53;                 // the record's length, counted from its type byte
    rep[7] = REC_CURFEW;
    rep[9] = 0xeb;
    rep[10] = 0x0c;
    rec_pack_time(UTC, rep + 11);
    memcpy(rep + 23, p + 22, sizeof p - 22 - 1);    // the 4 entries, verbatim
    CHECK(rec_read_curfew_report(rep, sizeof rep, &c));
    CHECK(c.number == 0x0ceb);
    CHECK(c.entries[0].valid && c.entries[0].state == REC_KEEP_IN);
    rec_unpack_curfew_time(c.entries[0].start, &sh, &sm);
    CHECK(sh == 21 && sm == 15);
    rec_unpack_curfew_time(c.entries[0].end, &eh, &em);
    CHECK(eh == 1 && em == 30);
    for (int i = 1; i < REC_CURFEW_ENTRIES; i++) CHECK(c.entries[i].state == REC_UNLOCKED);
}

int main(void)
{
    test_pack_time();
    test_key_learnt_from_a_change();
    test_no_key_from_frames_that_do_not_follow();
    test_other_reports_in_between();
    test_read_and_build();
    test_list_request_answer_and_ack();
    test_direction_and_battery();
    test_other_types_and_time_command();
    test_unpack_time_is_the_reverse_of_pack();
    test_first_record_told_from_a_setting_command();
    test_garbage_is_safe();
    test_solve_further_from_a_curfew();
    test_solve_further_accepts_a_longer_report();
    test_solve_further_rejects_mismatches();
    test_read_curfew();
    test_build_curfew();
    printf("All record tests passed\n");
    return 0;
}
