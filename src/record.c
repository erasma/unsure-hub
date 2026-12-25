#include "record.h"

#include <stdio.h>
#include <string.h>

// record types
#define TYPE_ACK      0x00
#define TYPE_BATTERY  0x0c
#define TYPE_STATUS   0x0d
#define TYPE_SETTING  0x11
#define TYPE_REQUEST  0x01

// lengths of the records of a report: an acknowledgement, the echo of a time or register
// command, a battery, a passage or state, a curfew
#define ACK_RECORD     11
#define ECHO_RECORD    13
#define BATTERY_RECORD 24
#define LONG_RECORD    30
#define CURFEW_RECORD  52
// plausible voltages of the four cells of a flap, in millivolts
#define BATTERY_MIN    1000
#define BATTERY_MAX    10000

// a record of a setting in a report: the length of the bytes after it, then the same as a
// command, the first one starting at byte 6
#define RECORD_LEN    18
// XOR of the plain bytes 4..end of a command, byte 5 left out
#define CHECK         0xb9
#define CURFEW_FLAGS  0x1e    // +2/+6 of a curfew entry, above the hour's bit 4
#define CURFEW_MARK   0x6b    // +3/+7 of a curfew entry
// a command is made a few seconds before it is heard; the clocks may differ a little
#define TIME_BEFORE   30
#define TIME_AFTER    5
// the flap reports a setting at its next check-in, and the hub acknowledges it at once
#define STEP_MAX      20

const uint8_t REC_FLAP[REC_TARGET_LEN] = { 0, 0, 0, 0, 0, 0, 0x07 };

void rec_pack_time(int64_t utc, uint8_t out[4])
{
    int64_t days = utc / 86400, rest = utc % 86400;
    // civil date from the days since 1970 (Howard Hinnant's algorithm)
    int64_t z = days + 719468;
    int64_t era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned day = doy - (153 * mp + 2) / 5 + 1;
    unsigned month = mp < 10 ? mp + 3 : mp - 9;
    unsigned year = (unsigned)(yoe + era * 400) + (month <= 2);
    uint32_t v = (uint32_t)((year - 2000) & 63) << 26 | (uint32_t)month << 22 | (uint32_t)day << 17 |
                 (uint32_t)(rest / 3600) << 12 | (uint32_t)(rest / 60 % 60) << 6 | (uint32_t)(rest % 60);
    for (int i = 0; i < 4; i++) out[i] = (uint8_t)(v >> (8 * i));
}

int64_t rec_unpack_time(const uint8_t in[4])
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)in[i] << (8 * i);
    int year = 2000 + (int)(v >> 26 & 63), month = (int)(v >> 22 & 15), day = (int)(v >> 17 & 31);
    if (month < 1 || month > 12 || day < 1 || (v >> 12 & 31) > 23 || (v >> 6 & 63) > 59 || (v & 63) > 59) return 0;
    // days since 1970 of a civil date (Howard Hinnant's algorithm)
    int y = year - (month <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days * 86400 + (int64_t)(v >> 12 & 31) * 3600 + (int64_t)(v >> 6 & 63) * 60 + (int64_t)(v & 63);
}

bool rec_format_time(const uint8_t in[4], char *out, size_t outsz)
{
    if (!out || !outsz || !rec_unpack_time(in)) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)in[i] << (8 * i);
    int n = snprintf(out, outsz, "%04d-%02u-%02u %02u:%02u:%02u",
                     2000 + (int)(v >> 26 & 63), (unsigned)(v >> 22 & 15), (unsigned)(v >> 17 & 31),
                     (unsigned)(v >> 12 & 31), (unsigned)(v >> 6 & 63), (unsigned)(v & 63));
    return n > 0 && (size_t)n < outsz;
}

bool rec_format_curfew(const rec_curfew_t *c, char *out, size_t outsz)
{
    if (!c || !out || !outsz) return false;
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const rec_curfew_entry_t *e = &c->entries[i];
        char start[20], end[20];
        const char *name = e->state == REC_KEEP_IN ? "keep-in"
                           : e->state == REC_UNLOCKED ? "unlocked" : "state";
        int n = snprintf(out + used, outsz - used, "%s%d: %s -> %s %s(%02x)", i ? "; " : "", i,
                         rec_format_time(e->start, start, sizeof start) ? start : "unreadable",
                         rec_format_time(e->end, end, sizeof end) ? end : "unreadable",
                         name, e->state);
        if (n < 0 || (size_t)n >= outsz - used) return false;
        used += (size_t)n;
    }
    return true;
}

static bool checks(const uint8_t *b, size_t n, const uint8_t k[REC_KEY_LEN])
{
    uint8_t x = 0;
    for (size_t i = 4; i < n; i++) {
        if (i != 5) x ^= b[i] ^ k[i];
    }
    return x == CHECK;
}

static bool is_command(const uint8_t *b, size_t n)
{
    return (n == REC_SETTING_LEN || n == REC_ACK_LEN) && b[0] == 0x01;
}

// A command of a hub gives the first byte of the session XORed with 07.
static bool same_session(const uint8_t *command, const uint8_t *report)
{
    return (command[2] ^ 0x07) == report[2] && command[3] == report[3];
}

// Finds the time of a command heard at utc from its lowest byte (minute and second).
static bool find_time(uint8_t low, int64_t utc, uint8_t out[4], int64_t *made)
{
    for (int d = 0; d <= TIME_BEFORE; d++) {
        // the usual delay first, then further from it on either side
        const int delays[2] = { 3 + d, 3 - d };
        for (int i = 0; i < 2; i++) {
            if (delays[i] < -TIME_AFTER || delays[i] > TIME_BEFORE) continue;
            *made = utc - delays[i];
            rec_pack_time(*made, out);
            if (out[0] == low) return true;
        }
    }
    return false;
}

// Whether a decoded setting command is one a hub sends. This tells a key solved with the
// report of an earlier change of the same target, which the checksums let through.
static bool makes_sense(const uint8_t *s, const uint8_t k[REC_KEY_LEN])
{
    uint8_t p[REC_SETTING_LEN];
    for (int i = 14; i < REC_SETTING_LEN - 1; i++) p[i] = s[i] ^ k[i];
    if (!memcmp(p + 14, REC_FLAP, REC_TARGET_LEN)) {
        return !p[22] && p[23] == REC_FLAP_END && p[21] >= REC_KEEP_IN && p[21] <= REC_UNLOCKED;
    }
    return !p[23] && p[21] >= REC_OUTDOOR && p[21] <= REC_KEEP_OUT;
}

// Solves the keystream from a setting command, the report of the flap answering it and the
// command acknowledging a record of that report. Every guess is then checked against both
// commands.
static bool solve(const uint8_t *s, int64_t s_at, const uint8_t *r, int64_t r_at,
                  const uint8_t *a, int64_t a_at, rec_key_t *key)
{
    // An acknowledgement of an older report would give a wrong key that the checks below may
    // not tell: the three frames have to follow each other.
    if (r_at < s_at || r_at - s_at > STEP_MAX || a_at < r_at || a_at - r_at > STEP_MAX) return false;
    uint8_t k[REC_KEY_LEN] = { 0 };
    k[4] = s[4] ^ (REC_SETTING_LEN - 2);
    if ((a[4] ^ k[4]) != REC_ACK_LEN - 2) return false;
    // an acknowledgement: type 0, a zero, number and time, the acknowledged type, two zeros
    k[6] = a[6] ^ TYPE_ACK;
    k[7] = a[7];
    k[15] = a[15];
    k[16] = a[16];
    if ((s[6] ^ k[6]) != TYPE_SETTING || s[7] != k[7]) return false;
    // the report starts with the record of the setting, one byte further
    if ((r[6] ^ k[6]) != RECORD_LEN || (r[7] ^ k[7]) != TYPE_SETTING) return false;
    k[8] = r[8];
    uint8_t date[4];
    rec_pack_time(r_at, date);
    k[14] = r[14] ^ date[3];
    // The acknowledgement repeats the number of the record it answers: that of the setting,
    // or the next one, of the status following it.
    uint8_t acked = a[14] ^ k[14];
    if (acked != TYPE_SETTING && acked != TYPE_STATUS) return false;
    unsigned next = acked == TYPE_STATUS;
    k[9] = r[9] ^ (uint8_t)((a[8] ^ k[8]) - next);
    unsigned number = (unsigned)((a[9] ^ k[9]) << 8 | (a[8] ^ k[8])) - next;
    k[10] = r[10] ^ (uint8_t)(number >> 8);
    uint8_t t[4];
    int64_t s_made, a_made;
    if (!find_time(s[10] ^ k[10], s_at, t, &s_made)) return false;
    for (int i = 11; i <= 13; i++) k[i] = s[i] ^ t[i - 10];
    for (int i = 16; i < 23; i++) k[i + 1] = r[i + 1] ^ s[i] ^ k[i];
    k[24] = r[24];      // the report ends the record with a zero, whatever the command did
    if (!checks(s, REC_SETTING_LEN, k) || !checks(a, REC_ACK_LEN, k) || !makes_sense(s, k)) return false;
    // the acknowledgement has a time of its own, after that of the setting
    for (int i = 0; i < 4; i++) t[i] = a[10 + i] ^ k[10 + i];
    uint8_t found[4];
    if (!find_time(t[0], a_at, found, &a_made) || memcmp(t, found, 4) || a_made < s_made) return false;

    memset(key, 0, sizeof *key);
    key->valid = 1;
    memcpy(key->hdr, r + 2, 2);
    key->raw5 = s[5];
    memcpy(key->k, k, sizeof k);
    key->number = (uint16_t)((s[9] ^ k[9]) << 8 | (s[8] ^ k[8]));
    return true;
}

int rec_first_record(const rec_learn_t *l, const uint8_t *b, size_t n)
{
    if (!l->head.valid || n < 19 || n > 127 || b[0] != 0x01 || !same_session(l->setting, b) ||
        (uint8_t)(b[4] ^ l->head.k4) != (uint8_t)(n - 2)) {
        return -1;
    }
    uint8_t length = b[6] ^ l->head.k6, type = b[7] ^ l->head.k7;
    if (length == LONG_RECORD && type == REC_PASSAGE) return REC_FIRST_PASSAGE;
    if (length == LONG_RECORD || length == ACK_RECORD || length == ECHO_RECORD || length == RECORD_LEN ||
        length == BATTERY_RECORD || length == CURFEW_RECORD) {
        return REC_FIRST_OTHER;
    }
    return -1;
}

void rec_hear_report(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc)
{
    if (n <= REC_SETTING_LEN || b[0] != 0x01 || !l->has_setting || !same_session(l->setting, b)) return;
    unsigned i = l->next++ % REC_REPORTS;
    memcpy(l->reports[i].b, b, REC_SETTING_LEN);
    l->reports[i].at = utc;
    l->reports[i].used = true;
}

bool rec_hear_command(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc, rec_key_t *key)
{
    if (!is_command(b, n)) return false;
    if (n == REC_SETTING_LEN) {
        memset(l, 0, sizeof *l);
        memcpy(l->setting, b, REC_SETTING_LEN);
        l->setting_at = utc;
        l->has_setting = true;
        l->head.valid = true;
        l->head.k4 = b[4] ^ (REC_SETTING_LEN - 2);
        l->head.k6 = b[6] ^ TYPE_SETTING;
        l->head.k7 = b[7];
        return false;
    }
    if (!l->has_setting || b[2] != l->setting[2] || b[3] != l->setting[3]) return false;
    for (int i = 0; i < REC_REPORTS; i++) {
        if (l->reports[i].used && solve(l->setting, l->setting_at, l->reports[i].b, l->reports[i].at,
                                        b, utc, key)) {
            return true;
        }
    }
    return false;
}

bool rec_solve_further(const uint8_t *s, size_t sn, int64_t s_at, const uint8_t *r, size_t rn, int64_t r_at,
                       const uint8_t *a, size_t an, int64_t a_at, rec_deep_key_t *key, uint8_t *type)
{
    // the report repeats the whole command one byte further (same rule as a plain setting), and
    // may run on with other records besides: only a minimum length is asked of it. A shorter
    // command would leave nothing past the acknowledgement to propagate, and REC_DEEP_KEY_LEN
    // bounds the array below
    if (sn < 18 || rn < sn + 1 || sn > REC_DEEP_KEY_LEN || an != REC_ACK_LEN ||
        s[0] != 0x01 || r[0] != 0x01 || a[0] != 0x01 || !same_session(s, r) || s[2] != a[2] || s[3] != a[3]) {
        return false;
    }
    if (r_at < s_at || r_at - s_at > STEP_MAX || a_at < r_at || a_at - r_at > STEP_MAX) return false;
    uint8_t k[REC_DEEP_KEY_LEN] = { 0 };
    k[4] = s[4] ^ (uint8_t)(sn - 2);
    if ((a[4] ^ k[4]) != REC_ACK_LEN - 2) return false;
    // an acknowledgement: type 0, a zero, number and time, the acknowledged type, two zeros
    k[6] = a[6] ^ TYPE_ACK;
    k[7] = a[7];
    k[15] = a[15];
    k[16] = a[16];
    if (s[7] != k[7]) return false;
    uint8_t cmd_type = s[6] ^ k[6];
    // the report starts with the record of the command, one byte further: its own length (the
    // record length a plain setting's RECORD_LEN generalises to) and the same type
    if ((uint8_t)(r[6] ^ k[6]) != (uint8_t)(sn - 7) || (r[7] ^ k[7]) != cmd_type) return false;
    k[8] = r[8];
    uint8_t date[4];
    rec_pack_time(r_at, date);
    k[14] = r[14] ^ date[3];
    // the acknowledgement repeats the number of the record it answers: that of the command, or
    // the next one, of the status following it
    uint8_t acked = a[14] ^ k[14];
    if (acked != cmd_type && acked != TYPE_STATUS) return false;
    unsigned next = acked == TYPE_STATUS;
    k[9] = r[9] ^ (uint8_t)((a[8] ^ k[8]) - next);
    unsigned number = (unsigned)((a[9] ^ k[9]) << 8 | (a[8] ^ k[8])) - next;
    k[10] = r[10] ^ (uint8_t)(number >> 8);
    uint8_t t[4];
    int64_t s_made, a_made;
    if (!find_time(s[10] ^ k[10], s_at, t, &s_made)) return false;
    for (int i = 11; i <= 13; i++) k[i] = s[i] ^ t[i - 10];
    // carries the keystream on from byte 16, as far as the command still has a byte to compare
    // against the report: nothing about what either one means is used here, only that they
    // agree. Stops one byte short of the command's own checksum, which solve() shows the flap
    // does not always echo faithfully for the last byte of a plain setting either.
    for (size_t i = 16; i + 2 < sn; i++) k[i + 1] = r[i + 1] ^ s[i] ^ k[i];
    if (!checks(a, REC_ACK_LEN, k)) return false;
    // the acknowledgement has a time of its own, after that of the command
    for (int i = 0; i < 4; i++) t[i] = a[10 + i] ^ k[10 + i];
    uint8_t found[4];
    if (!find_time(t[0], a_at, found, &a_made) || memcmp(t, found, 4) || a_made < s_made) return false;

    memset(key, 0, sizeof *key);
    key->valid = 1;
    memcpy(key->hdr, r + 2, 2);
    key->raw5 = s[5];
    memcpy(key->k, k, sizeof k);
    key->reach = (uint8_t)(sn - 1);
    key->number = (uint16_t)((s[9] ^ k[9]) << 8 | (s[8] ^ k[8]));
    if (type) *type = cmd_type;
    return true;
}

bool rec_read_command(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out)
{
    if (!key->valid || n != REC_SETTING_LEN || b[0] != 0x01 || (b[2] ^ 0x07) != key->hdr[0] ||
        b[3] != key->hdr[1]) {
        return false;
    }
    uint8_t p[REC_SETTING_LEN];
    for (int i = 4; i < REC_SETTING_LEN; i++) p[i] = b[i] ^ key->k[i];
    if (p[4] != REC_SETTING_LEN - 2 || p[6] != TYPE_SETTING || p[7] || !checks(b, n, key->k)) return false;
    memcpy(out->target, p + 14, REC_TARGET_LEN);
    out->value = p[21];
    out->place = p[22];
    out->end = p[23];
    out->number = (uint16_t)(p[9] << 8 | p[8]);
    return true;
}

bool rec_read_curfew(const rec_key_t *key, const uint8_t *b, size_t n, rec_curfew_t *out)
{
    if (!key->valid || n != REC_CURFEW_LEN || b[0] != 0x01 || (b[2] ^ 0x07) != key->hdr[0] ||
        b[3] != key->hdr[1]) {
        return false;
    }
    uint8_t p[REC_CURFEW_LEN] = { 0 };
    for (size_t i = 4; i < REC_CURFEW_LEN; i++) {
        p[i] = b[i] ^ (i < REC_KEY_LEN ? key->k[i] : 0);
    }
    if (p[4] != REC_CURFEW_LEN - 2 || p[6] != REC_CURFEW || p[7]) return false;
    uint8_t x = CHECK;
    for (size_t i = 4; i < REC_CURFEW_LEN - 1; i++) {
        if (i != 5) x ^= p[i];
    }
    if (x != p[REC_CURFEW_LEN - 1]) return false;
    out->number = (uint16_t)(p[9] << 8 | p[8]);
    out->time = rec_unpack_time(p + 10);
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const uint8_t *e = p + 22 + i * REC_CURFEW_ENTRY_LEN;
        memcpy(out->entries[i].start, e, 4);
        memcpy(out->entries[i].end, e + 4, 4);
        out->entries[i].state = e[8];
        out->entries[i].valid = rec_unpack_time(e) != 0 && rec_unpack_time(e + 4) != 0;
    }
    return true;
}

void rec_unpack_curfew_time(const uint8_t in[3], uint8_t *hour, uint8_t *minute)
{
    // the minute is split over the top two bits of the first byte and the low four of the
    // second, the 5-bit hour over the high four of the second and the low bit of the third
    *minute = (uint8_t)(((in[1] & 0x0f) << 2) | (in[0] >> 6 & 3));
    *hour = (uint8_t)((in[1] >> 4) | (in[2] & 1) << 4);
}

bool rec_read_curfew_report(const uint8_t *b, size_t n, rec_curfew_t *out)
{
    // a report of the flap on the active path: the whole frame is already plaintext, so no key
    // and no XOR applies; the bounds are those of the other report readers
    if (!b || !out || n < 19 || n > 127 || b[0] != 0x01 || b[2] != 0x14 || b[4] != (uint8_t)(n - 2)) {
        return false;
    }
    // walk the chain of records from byte 6: each is a length then a type, the length counted
    // from the type byte to the end of that record, the next record starting at type_at + len.
    // Both report shapes work: the echo of a curfew write (its record first, entries at 23) and
    // the answer to a state request (an acknowledgement of length 11 first, entries at 35), so
    // the offset of the entries is found by the walk, never hardcoded.
    size_t at = 6;
    while (at + 2 <= n) {
        uint8_t len = b[at];
        size_t type_at = at + 1;
        if (len < 11 || type_at + len > n) break;    // no whole record left to walk
        if (b[type_at] == REC_CURFEW && len >= CURFEW_RECORD) {
            // the record: the number, the creation time, then the 4 entries of 9 bytes at
            // type_at + 16; each entry is a packed start, a 0x6b marker, a packed end, a marker
            // and the state (0x03 keep-in, 0x06 not in use). The markers are not time.
            out->number = (uint16_t)(b[type_at + 2] | b[type_at + 3] << 8);
            out->time = rec_unpack_time(b + type_at + 4);
            for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
                const uint8_t *e = b + type_at + 16 + (size_t)i * REC_CURFEW_ENTRY_LEN;
                rec_curfew_entry_t *x = &out->entries[i];
                uint8_t sh, sm, eh, em;
                memcpy(x->start, e, 3);
                x->start[3] = 0;
                memcpy(x->end, e + 4, 3);
                x->end[3] = 0;
                x->state = e[8];
                rec_unpack_curfew_time(e, &sh, &sm);
                rec_unpack_curfew_time(e + 4, &eh, &em);
                x->valid = sh < 24 && sm < 60 && eh < 24 && em < 60;
            }
            return true;
        }
        at = type_at + len;
    }
    return false;
}

bool rec_read_report(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out)
{
    // the key only covers the first record, which is enough
    if (!key->valid || n <= REC_SETTING_LEN || n > 127 || b[0] != 0x01 || b[2] != key->hdr[0] ||
        b[3] != key->hdr[1]) {
        return false;
    }
    uint8_t p[REC_SETTING_LEN];
    for (int i = 4; i < REC_SETTING_LEN; i++) p[i] = b[i] ^ key->k[i];
    if (p[4] != (uint8_t)(n - 2) || p[6] != RECORD_LEN || p[7] != TYPE_SETTING || p[8]) return false;
    memcpy(out->target, p + 15, REC_TARGET_LEN);
    out->value = p[22];
    out->place = p[23];
    out->end = p[24];
    out->number = (uint16_t)(p[10] << 8 | p[9]);
    out->time = rec_unpack_time(p + 11);
    return true;
}

// A command of a hub: one record without its length, [type][0][number][time][data].
static void build(const rec_key_t *key, uint8_t type, uint16_t number, int64_t utc, const uint8_t *data,
                  size_t size, uint8_t *out)
{
    uint8_t p[REC_SETTING_LEN] = { 0 };
    size_t n = 14 + size + 1;
    p[4] = (uint8_t)(n - 2);
    p[6] = type;
    p[8] = (uint8_t)number;
    p[9] = (uint8_t)(number >> 8);
    rec_pack_time(utc, p + 10);
    memcpy(p + 14, data, size);
    uint8_t x = CHECK;
    for (size_t i = 4; i < n - 1; i++) {
        if (i != 5) x ^= p[i];
    }
    p[n - 1] = x;
    out[0] = 0x01;
    out[1] = 0;
    out[2] = key->hdr[0] ^ 0x07;
    out[3] = key->hdr[1];
    for (size_t i = 4; i < n; i++) out[i] = p[i] ^ key->k[i];
    out[5] = key->raw5;
}

void rec_build(const rec_key_t *key, const rec_setting_t *s, int64_t utc, uint8_t out[REC_SETTING_LEN])
{
    uint8_t data[REC_TARGET_LEN + 3];
    memcpy(data, s->target, REC_TARGET_LEN);
    data[REC_TARGET_LEN] = s->value;
    data[REC_TARGET_LEN + 1] = s->place;
    data[REC_TARGET_LEN + 2] = s->end;
    build(key, TYPE_SETTING, s->number, utc, data, sizeof data, out);
}

void rec_build_list_request(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_REQUEST_LEN])
{
    // the records of the settings, as PetHubLocal asks for them
    const uint8_t data[3] = { TYPE_SETTING, 0x00, 0xff };
    build(key, TYPE_REQUEST, number, utc, data, sizeof data, out);
}

void rec_build_time(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_TIME_LEN])
{
    const uint8_t data[5] = { 0, 0, 0, 0, 0x03 };
    build(key, REC_TIME, number, utc, data, sizeof data, out);
}

void rec_build_curfew_clear(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_CURFEW_LEN])
{
    // build() cannot be reused: it keeps its plain bytes and reads the keystream in a
    // REC_SETTING_LEN (25) array, and the command key itself (key->k) only goes that far. Bytes
    // 25..57 are chosen here but sent unencrypted (no keystream of this session reaches them):
    // the flap decodes them with its own real keystream, so what it ends up storing is that XOR,
    // not literally these bytes -- not a reliable "clear" of the curfew, only something of the
    // right shape for rec_solve_further to read the keystream back out of, from the report and
    // the acknowledgement this command gets.
    uint8_t p[REC_CURFEW_LEN] = { 0 };
    static const uint8_t UNUSED[9] = { 0x00, 0x00, 0x42, 0x00, 0x00, 0x00, 0x42, 0x00, 0x06 };
    p[4] = REC_CURFEW_LEN - 2;
    p[6] = REC_CURFEW;
    p[8] = (uint8_t)number;
    p[9] = (uint8_t)(number >> 8);
    rec_pack_time(utc, p + 10);
    // p[14..21]: the 8 bytes not understood, left zero; then the 4 entries, 9 bytes each
    for (int i = 0; i < 4; i++) memcpy(p + 22 + i * sizeof UNUSED, UNUSED, sizeof UNUSED);
    uint8_t x = CHECK;
    for (size_t i = 4; i < REC_CURFEW_LEN - 1; i++) {
        if (i != 5) x ^= p[i];
    }
    p[REC_CURFEW_LEN - 1] = x;
    out[0] = 0x01;
    out[1] = 0;
    out[2] = key->hdr[0] ^ 0x07;
    out[3] = key->hdr[1];
    for (size_t i = 4; i < REC_CURFEW_LEN; i++) out[i] = p[i] ^ (i < REC_KEY_LEN ? key->k[i] : 0);
    out[5] = key->raw5;
}

// One of the three time bytes of a curfew entry, the inverse of rec_unpack_curfew_time.
static void pack_curfew_time(uint8_t hour, uint8_t min, uint8_t out[3])
{
    out[0] = (uint8_t)((min & 3) << 6);
    out[1] = (uint8_t)(((hour & 0x0f) << 4) | (min >> 2 & 0x0f));
    out[2] = (uint8_t)(hour >> 4 & 1);
}

static void pack_curfew_entry(const rec_curfew_win_t *w, uint8_t out[9])
{
    memset(out, 0, 9);
    pack_curfew_time(w->start_hour, w->start_min, out + 0);
    pack_curfew_time(w->end_hour, w->end_min, out + 4);
    out[2] |= CURFEW_FLAGS;
    out[3] = CURFEW_MARK;
    out[6] |= CURFEW_FLAGS;
    out[7] = CURFEW_MARK;
    out[8] = w->on ? REC_KEEP_IN : REC_UNLOCKED;
}

// A real curfew write: four windows stored verbatim by the flap. Like rec_build_curfew_clear in
// its shape, but the entries are the real ones and p[20] is 0x07, as the official hub sends it.
// Bytes 25..57 are plaintext on the wire: on the 0x17 path the flap stores the decrypted plaintext
// as-is (verified 2026-12-24), so the windows land exactly as written here.
void rec_build_curfew(const rec_key_t *key, uint16_t number, int64_t utc,
                      const rec_curfew_win_t wins[REC_CURFEW_ENTRIES], uint8_t out[REC_CURFEW_LEN])
{
    uint8_t p[REC_CURFEW_LEN] = { 0 };
    p[4] = REC_CURFEW_LEN - 2;
    p[6] = REC_CURFEW;
    p[8] = (uint8_t)number;
    p[9] = (uint8_t)(number >> 8);
    rec_pack_time(utc, p + 10);
    // p[14..21]: the 8 bytes not understood; byte 20 is 0x07 in every command of the official hub read
    p[20] = 0x07;
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++)
        pack_curfew_entry(&wins[i], p + 22 + i * REC_CURFEW_ENTRY_LEN);
    uint8_t x = CHECK;
    for (size_t i = 4; i < REC_CURFEW_LEN - 1; i++) {
        if (i != 5) x ^= p[i];
    }
    p[REC_CURFEW_LEN - 1] = x;
    out[0] = 0x01;
    out[1] = 0;
    out[2] = key->hdr[0] ^ 0x07;
    out[3] = key->hdr[1];
    // Bytes 4..24 with the session keystream, 25..57 plaintext: the 0x17 path stores the decrypted
    // plaintext as-is (verified 2026-12-24), so the entries land verbatim. Bytes 22..24 are inside
    // the keystream, which is zero for the current session, so the first entry round-trips too.
    for (size_t i = 4; i < REC_CURFEW_LEN; i++) out[i] = p[i] ^ (i < REC_KEY_LEN ? key->k[i] : 0);
    out[5] = key->raw5;
}

void rec_build_ack_of(const rec_key_t *key, uint16_t record, int64_t utc, uint8_t type, uint8_t out[REC_ACK_LEN])
{
    const uint8_t data[3] = { type, 0, 0 };
    build(key, TYPE_ACK, record, utc, data, sizeof data, out);
}

void rec_build_ack(const rec_key_t *key, uint16_t record, int64_t utc, uint8_t out[REC_ACK_LEN])
{
    rec_build_ack_of(key, record, utc, TYPE_SETTING, out);
}

void rec_build_state_request(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t type,
                             uint8_t out[REC_REQUEST_LEN])
{
    const uint8_t data[3] = { type, 0x00, 0xff };
    build(key, TYPE_REQUEST, number, utc, data, sizeof data, out);
}

// The plain bytes of the start of a report of the session, as far as the key goes.
static bool open_report(const rec_key_t *key, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN])
{
    if (!key->valid || n < 19 || n > 127 || b[0] != 0x01 || b[2] != key->hdr[0] || b[3] != key->hdr[1]) {
        return false;
    }
    for (size_t i = 4; i < REC_KEY_LEN && i < n; i++) p[i] = b[i] ^ key->k[i];
    return p[4] == (uint8_t)(n - 2);
}

size_t rec_plain(const rec_key_t *key, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN])
{
    if (!open_report(key, b, n, p)) return 0;
    return n < REC_KEY_LEN ? n : REC_KEY_LEN;
}

size_t rec_plain_command(const rec_key_t *key, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN])
{
    if (!key->valid || n < 6 || b[0] != 0x01 || (b[2] ^ 0x07) != key->hdr[0] || b[3] != key->hdr[1]) return 0;
    size_t m = n < REC_KEY_LEN ? n : REC_KEY_LEN;
    // k[5] is always left at 0 (checks() skips it, solve() never sets it), so this also copies
    // byte 5 through unchanged, as open_report does for a report
    for (size_t i = 4; i < m; i++) p[i] = (uint8_t)(b[i] ^ key->k[i]);
    return m;
}

bool rec_read_answer(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number, uint16_t *record)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    // two records: the acknowledgement of the request, then bytes 18..36
    if (n < 38 || !open_report(key, b, n, p)) return false;
    if (p[6] != ACK_RECORD || p[7] != TYPE_ACK || p[8] || p[9] != (uint8_t)number ||
        p[10] != (uint8_t)(number >> 8) || p[15] != TYPE_REQUEST) {
        return false;
    }
    if (p[18] != RECORD_LEN || p[19] != TYPE_SETTING || p[20]) return false;
    *record = (uint16_t)(p[22] << 8 | p[21]);
    return true;
}

bool rec_read_ack_of(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number, uint8_t type)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    if (n != REC_BARE_ACK_LEN || !open_report(key, b, n, p)) return false;
    return p[6] == ACK_RECORD && p[7] == TYPE_ACK && !p[8] && p[9] == (uint8_t)number &&
           p[10] == (uint8_t)(number >> 8) && p[15] == type;
}

bool rec_read_ack(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number)
{
    return rec_read_ack_of(key, b, n, number, TYPE_SETTING);
}

int rec_report_type(const rec_key_t *key, const uint8_t *b, size_t n)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    if (!open_report(key, b, n, p) || p[8]) return -1;
    if (p[6] != ACK_RECORD && p[6] != ECHO_RECORD && p[6] != RECORD_LEN && p[6] != BATTERY_RECORD &&
        p[6] != LONG_RECORD && p[6] != CURFEW_RECORD) {
        return -1;
    }
    return p[7];
}

int rec_read_direction(const rec_key_t *key, const uint8_t *b, size_t n)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    // header, a whole record and the checksum
    if (n < 6 + 1 + LONG_RECORD + 1 || !open_report(key, b, n, p)) return -1;
    if (p[6] != LONG_RECORD || p[7] != REC_PASSAGE || p[8]) return -1;
    return p[23] << 8 | p[24];
}

bool rec_read_battery(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t *millivolts)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    if (n < 6 + 1 + BATTERY_RECORD + 1 || !open_report(key, b, n, p)) return false;
    if (p[6] != BATTERY_RECORD || p[7] != TYPE_BATTERY || p[8]) return false;
    // 4 bytes, little endian
    uint32_t value = (uint32_t)p[15] | (uint32_t)p[16] << 8 | (uint32_t)p[17] << 16 | (uint32_t)p[18] << 24;
    if (value < BATTERY_MIN || value > BATTERY_MAX) return false;
    *millivolts = (uint16_t)value;
    return true;
}
