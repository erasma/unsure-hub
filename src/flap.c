#include "flap.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BIT_(i)      (1u << (i))
#define KEYS_4_9     (BIT_(4) | BIT_(5) | BIT_(6) | BIT_(7) | BIT_(8) | BIT_(9))
#define KEYS_SOLVE10 (KEYS_4_9 | BIT_(11))
#define KEYS_4_11    (KEYS_SOLVE10 | BIT_(10))

static const char *LOCK_NAMES[FLAP_LOCK_COUNT] = { "Unlocked", "Keep In", "Keep Out", "Locked", "Curfew" };

static void flog(flap_t *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void flog(flap_t *f, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (f->ops.log) f->ops.log(f->ops.ctx, msg);
}

static void publish(flap_t *f, flap_pub_t what, int slot)
{
    if (f->ops.publish) f->ops.publish(f->ops.ctx, what, slot);
}

// ---- names, formatting and parsing ----

const char *flap_lock_name(int mode)
{
    return mode >= 0 && mode < FLAP_LOCK_COUNT ? LOCK_NAMES[mode] : "Unknown";
}

static bool str_ieq(const char *a, const char *b)
{
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
    return !*a && !*b;
}

int flap_lock_from_name(const char *name)
{
    for (int i = 0; i < FLAP_LOCK_COUNT; i++) {
        if (str_ieq(name, LOCK_NAMES[i])) return i;
    }
    return -1;
}

const char *flap_dir_name(int dir)
{
    switch (dir) {
    case FLAP_DIR_IN:        return "in";
    case FLAP_DIR_OUT:       return "out";
    case FLAP_DIR_TRIED_OUT: return "tried to go out";
    default:                 return "looked in";
    }
}

const char *flap_location_name(int location)
{
    switch (location) {
    case FLAP_LOC_INSIDE:  return "inside";
    case FLAP_LOC_OUTSIDE: return "outside";
    default:               return "unknown";
    }
}

int flap_location_from_name(const char *name)
{
    if (str_ieq(name, flap_location_name(FLAP_LOC_INSIDE))) return FLAP_LOC_INSIDE;
    if (str_ieq(name, flap_location_name(FLAP_LOC_OUTSIDE))) return FLAP_LOC_OUTSIDE;
    return -1;
}

bool flap_pet_known(const flap_t *f, int slot)
{
    return slot >= 1 && slot <= FLAP_MAX_PETS &&
           (f->cfg.pets[slot - 1][0] || f->st.location[slot - 1] != FLAP_LOC_UNKNOWN);
}

void flap_pet_name(const flap_t *f, int slot, char *out, size_t len)
{
    if (slot <= 0) snprintf(out, len, "unknown");
    else if (slot <= FLAP_MAX_PETS && f->cfg.pets[slot - 1][0]) snprintf(out, len, "%s", f->cfg.pets[slot - 1]);
    else snprintf(out, len, "Pet %d", slot);
}

bool flap_rename_pet(flap_t *f, int slot, const char *name)
{
    if (slot < 1 || slot > FLAP_MAX_PETS) return false;
    while (*name == ' ') name++;
    size_t n = strlen(name);
    while (n && name[n - 1] == ' ') n--;
    if (n >= FLAP_NAME_LEN) return false;
    for (size_t i = 0; i < n; i++) {
        // the comma separates the entries of the stored pet list
        if ((unsigned char)name[i] < 0x20 || name[i] == ',') return false;
    }
    char fallback[8];
    snprintf(fallback, sizeof fallback, "Pet %d", slot);
    if (n == strlen(fallback) && !memcmp(name, fallback, n)) n = 0;
    memmove(f->cfg.pets[slot - 1], name, n);
    memset(f->cfg.pets[slot - 1] + n, 0, FLAP_NAME_LEN - n);
    flog(f, "Pet %d is now named '%s'", slot, n ? f->cfg.pets[slot - 1] : fallback);
    return true;
}

void flap_format_pets(const flap_cfg_t *cfg, char *out, size_t len)
{
    size_t used = 0;
    if (len) out[0] = '\0';
    for (int i = 0; i < FLAP_MAX_PETS && used < len; i++) {
        if (!cfg->pets[i][0]) continue;
        used += (size_t)snprintf(out + used, len - used, "%s%d:%s", used ? "," : "", i + 1, cfg->pets[i]);
    }
}

void flap_format_event(const flap_t *f, const flap_event_t *ev, char *out, size_t len)
{
    char base[64];
    if (ev->slot == 0) {
        static const char *anon[] = { "A pet came in", "A pet went out", "A pet tried to go out", "A pet looked in" };
        snprintf(base, sizeof base, "%s", anon[ev->dir & 3]);
    } else {
        char pet[FLAP_NAME_LEN];
        flap_pet_name(f, ev->slot, pet, sizeof pet);
        snprintf(base, sizeof base, "%s %s", pet, flap_dir_name(ev->dir));
    }
    if (ev->time[0]) snprintf(out, len, "%s \xc2\xb7 %.5s", base, ev->time);
    else snprintf(out, len, "%s", base);
}

double flap_battery_volts(uint8_t adc)
{
    // V = 2.1075 + adc * 0.0225, correctly rounded to 2 decimals
    char text[16];
    snprintf(text, sizeof text, "%.2f", 2.1075 + adc * 0.0225);
    return strtod(text, NULL);
}

int flap_battery_pct(uint8_t adc)
{
    // 4.4 V = 0 %, 6.0 V = 100 %
    double pct = nearbyint((flap_battery_volts(adc) - 4.4) / 1.6 * 100.0);
    return pct < 0 ? 0 : pct > 100 ? 100 : (int)pct;
}

bool flap_parse_hhmm(const char *s, uint16_t *minutes)
{
    int h, m;
    char extra;
    if (sscanf(s, "%d:%d%c", &h, &m, &extra) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return false;
    *minutes = (uint16_t)(h * 60 + m);
    return true;
}

bool flap_parse_pets(const char *spec, char pets[FLAP_MAX_PETS][FLAP_NAME_LEN])
{
    memset(pets, 0, FLAP_MAX_PETS * FLAP_NAME_LEN);
    const char *p = spec;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        int slot = 0, digits = 0;
        while (isdigit((unsigned char)*p) && digits < 3) { slot = slot * 10 + (*p++ - '0'); digits++; }
        while (*p == ' ') p++;
        if (!digits || slot < 1 || slot > FLAP_MAX_PETS || *p != ':') return false;
        p++;
        while (*p == ' ') p++;
        size_t n = strcspn(p, ",");
        const char *next = p + n;
        while (n && p[n - 1] == ' ') n--;
        if (!n || n >= FLAP_NAME_LEN) return false;
        memcpy(pets[slot - 1], p, n);
        pets[slot - 1][n] = '\0';
        p = next;
    }
    return true;
}

// A chip number as 6 bytes, the form of the long reports before encryption: for 15 digits,
// country * 2^38 + number, little endian; for 10 hexadecimal digits, 5 bytes and a zero.
static bool parse_chip(const char *s, size_t len, uint8_t out[FLAP_CHIP_LEN])
{
    char d[FLAP_CHIP_TEXT];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ' ' || s[i] == '.' || s[i] == '-') continue;
        if (!isxdigit((unsigned char)s[i]) || n >= sizeof d - 1) return false;
        d[n++] = s[i];
    }
    d[n] = '\0';
    memset(out, 0, FLAP_CHIP_LEN);
    if (n == 10) {
        for (int i = 0; i < 5; i++) {
            char byte[3] = { d[2 * i], d[2 * i + 1], '\0' };
            out[i] = (uint8_t)strtoul(byte, NULL, 16);
        }
    } else if (n == 15) {
        uint64_t country = 0, number = 0;
        for (size_t i = 0; i < n; i++) {
            if (!isdigit((unsigned char)d[i])) return false;
            if (i < 3) country = country * 10 + (uint64_t)(d[i] - '0');
            else number = number * 10 + (uint64_t)(d[i] - '0');
        }
        if (number >> 38) return false;
        uint64_t value = country << 38 | number;
        for (int i = 0; i < FLAP_CHIP_LEN; i++) out[i] = (uint8_t)(value >> (8 * i));
    } else {
        return false;
    }
    static const uint8_t none[FLAP_CHIP_LEN];    // all zero means "no chip"
    return memcmp(out, none, FLAP_CHIP_LEN) != 0;
}

bool flap_parse_chips(const char *spec, flap_cfg_t *cfg)
{
    memset(cfg->numbers, 0, sizeof cfg->numbers);
    cfg->numbered = 0;
    const char *p = spec;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        int slot = 0, digits = 0;
        while (isdigit((unsigned char)*p) && digits < 3) { slot = slot * 10 + (*p++ - '0'); digits++; }
        while (*p == ' ') p++;
        if (!digits || slot < 1 || slot > FLAP_MAX_PETS || *p != ':') return false;
        p++;
        size_t n = strcspn(p, ",");
        if (!parse_chip(p, n, cfg->numbers[slot - 1])) return false;
        for (int i = 0; i < FLAP_MAX_PETS; i++) {    // a chip belongs to one pet
            if (i != slot - 1 && (cfg->numbered & BIT_(i)) &&
                !memcmp(cfg->numbers[i], cfg->numbers[slot - 1], FLAP_CHIP_LEN)) return false;
        }
        cfg->numbered |= (uint8_t)BIT_(slot - 1);
        p += n;
    }
    return true;
}

void flap_format_chip(const uint8_t number[FLAP_CHIP_LEN], char out[FLAP_CHIP_TEXT])
{
    uint64_t value = 0;
    for (int i = 0; i < FLAP_CHIP_LEN; i++) value |= (uint64_t)number[i] << (8 * i);
    unsigned country = (unsigned)(value >> 38);
    uint64_t id = value & ((1ULL << 38) - 1);
    // the last byte of a microchip number holds the country code, other tags leave it empty
    if (number[5] && country < 1000) {
        snprintf(out, FLAP_CHIP_TEXT, "%03u%012llu", country % 1000u, (unsigned long long)(id % 1000000000000ULL));
    } else {
        snprintf(out, FLAP_CHIP_TEXT, "%02x%02x%02x%02x%02x",
                 number[0], number[1], number[2], number[3], number[4]);
    }
}

bool flap_parse_chip(const char *text, uint8_t number[FLAP_CHIP_LEN])
{
    return parse_chip(text, strlen(text), number);
}

void flap_format_chips(const flap_cfg_t *cfg, char *out, size_t len)
{
    size_t used = 0;
    if (len) out[0] = '\0';
    for (int i = 0; i < FLAP_MAX_PETS && used < len; i++) {
        if (!(cfg->numbered & BIT_(i))) continue;
        char text[FLAP_CHIP_TEXT];
        flap_format_chip(cfg->numbers[i], text);
        used += (size_t)snprintf(out + used, len - used, "%s%d:%s", used ? "," : "", i + 1, text);
    }
}

uint16_t flap_country_number(const char *alpha2)
{
    static const struct { char code[3]; uint16_t number; } COUNTRIES[] = {
        { "AT", 40 }, { "AU", 36 }, { "BE", 56 }, { "BG", 100 }, { "CA", 124 }, { "CH", 756 }, { "CY", 196 },
        { "CZ", 203 }, { "DE", 276 }, { "DK", 208 }, { "EE", 233 }, { "ES", 724 }, { "FI", 246 }, { "FR", 250 },
        { "GB", 826 }, { "GR", 300 }, { "HR", 191 }, { "HU", 348 }, { "IE", 372 }, { "IS", 352 }, { "IT", 380 },
        { "JP", 392 }, { "LI", 438 }, { "LT", 440 }, { "LU", 442 }, { "LV", 428 }, { "MT", 470 }, { "NL", 528 },
        { "NO", 578 }, { "NZ", 554 }, { "PL", 616 }, { "PT", 620 }, { "RO", 642 }, { "SE", 752 }, { "SI", 705 },
        { "SK", 703 }, { "US", 840 },
    };
    for (size_t i = 0; i < sizeof COUNTRIES / sizeof COUNTRIES[0]; i++) {
        if (str_ieq(alpha2, COUNTRIES[i].code)) return COUNTRIES[i].number;
    }
    return 0;
}

// ---- curfew ----

void flap_curfew_window(const flap_t *f, uint16_t *lock_min, uint16_t *unlock_min)
{
    *lock_min = f->st.curfew.valid ? f->st.curfew.lock_min : f->cfg.fallback_lock_min;
    *unlock_min = f->st.curfew.valid ? f->st.curfew.unlock_min : f->cfg.fallback_unlock_min;
}

bool flap_in_curfew(const flap_t *f, flap_time_t t)
{
    if (f->st.flap_curfew != FLAP_CURFEW_UNKNOWN) return f->st.flap_curfew == FLAP_CURFEW_LOCKED;
    if (!t.valid) return false;
    uint16_t lo, hi, now = (uint16_t)(t.hour * 60 + t.min);
    flap_curfew_window(f, &lo, &hi);
    return lo > hi ? (now >= lo || now < hi) : (now >= lo && now < hi);
}

// ---- init and session key ----

void flap_init(flap_t *f, const flap_cfg_t *cfg, const flap_ops_t *ops, const flap_state_t *saved)
{
    memset(f, 0, sizeof *f);
    f->cfg = *cfg;
    f->ops = *ops;
    if (saved && saved->version == FLAP_STATE_VERSION) {
        f->st = *saved;
    } else {
        f->st.version = FLAP_STATE_VERSION;
        f->st.active = -1;
        f->st.lock_mode = FLAP_LOCK_UNKNOWN;
    }
    f->last24_dir = -1;
    f->pending_target = -1;
    snprintf(f->cmd_status, sizeof f->cmd_status, "idle");
}

bool flap_key_verified(const flap_t *f)
{
    return f->st.active >= 0 && f->st.sessions[f->st.active].verified;
}

void flap_sync_key(flap_t *f)
{
    if (f->st.active < 0) return;
    const flap_session_t *s = &f->st.sessions[f->st.active];
    if (!s->has_chk12 || (s->known & KEYS_4_11) != KEYS_4_11) return;
    if (!s->verified) {
        flog(f, "Holding key for session %02x%02x until clock key is verified across an even and odd hour",
             s->hdr[0], s->hdr[1]);
        return;
    }
    if (f->ops.set_key) f->ops.set_key(f->ops.ctx, s->hdr, &s->k[4], s->chk12);
}

static void set_k(flap_session_t *s, int i, uint8_t v)
{
    s->k[i] = v;
    s->known |= BIT_(i);
}

static bool has_k(const flap_session_t *s, int i)
{
    return (s->known & BIT_(i)) != 0;
}

// Solve k[10] from XOR(plain[4..11]) == 0x2C. Returns true if it changed.
static bool solve_k10(flap_session_t *s)
{
    if (!s->has_chk12 || (s->known & KEYS_SOLVE10) != KEYS_SOLVE10) return false;
    uint8_t x = s->chk12 ^ 0x2C;
    for (int i = 4; i <= 11; i++) {
        if (i != 10) x ^= s->k[i];
    }
    if (has_k(s, 10) && s->k[10] == x) return false;
    set_k(s, 10, x);
    return true;
}

// With a flap clock off by o hours, the key learned at hour h differs from the real one by
// h ^ ((h + o) % 24). The observations (all giving the same k[11]) rule an offset out when
// this difference is not the same for all of them.
static bool hours_prove_clock(uint32_t hours)
{
    for (unsigned o = 1; o < 24; o++) {
        int first = -1;
        bool explains_all = true;
        for (unsigned h = 0; h < 24 && explains_all; h++) {
            if (!(hours & BIT_(h))) continue;
            int diff = (int)(h ^ ((h + o) % 24));
            if (first < 0) first = diff;
            else explains_all = diff == first;
        }
        if (explains_all) return false;
    }
    return true;
}

static bool session_proven(const flap_session_t *s)
{
    return s->verified && hours_prove_clock(s->hours);
}

bool flap_key_proven(const flap_t *f)
{
    return f->st.active >= 0 && session_proven(&f->st.sessions[f->st.active]);
}

// Learn or cross-check k[11]/k[12] from a frame whose bytes 11..12 are HH:MM. Frames near
// the top of the hour are skipped (clock drift). The key is marked verified once k[11]
// agrees across an even and an odd hour, which detects any odd hour offset; observations
// go on afterwards until every offset is ruled out (session_proven).
static bool observe_clock_key(flap_t *f, flap_session_t *s, uint8_t b11, uint8_t b12, flap_time_t t)
{
    if (!t.valid || t.min < 2 || t.min >= 58) return false;
    uint8_t k11 = b11 ^ t.hour, k12 = b12 ^ t.min;
    if (!has_k(s, 11)) {
        set_k(s, 11, k11);
        set_k(s, 12, k12);
        s->hours = BIT_(t.hour);
        s->verified = false;
        return true;
    }
    if (s->k[11] == k11) {
        bool changed = !(s->hours & BIT_(t.hour));
        s->hours |= BIT_(t.hour);
        bool even = (s->hours & 0x555555u) != 0, odd = (s->hours & 0xAAAAAAu) != 0;
        if (!s->verified && even && odd) {
            s->verified = true;
            changed = true;
            flog(f, "Verified session %02x%02x clock key", s->hdr[0], s->hdr[1]);
        }
        return changed;
    }
    if (session_proven(s)) {
        f->clock.flap_wrong = true;     // the key is right, so the flap clock is not
        return false;
    }
    if (s->verified) {
        // close to the top of the hour a mismatch may only be drift
        if (t.min < 10 || t.min >= 50) return false;
        if (f->ops.revoke_key) f->ops.revoke_key(f->ops.ctx);
    }
    flog(f, "WARNING: session %02x%02x clock key mismatch at %02u:%02u - refusing writes until verified "
            "(check the time zone and the flap clock)", s->hdr[0], s->hdr[1], t.hour, t.min);
    set_k(s, 11, k11);
    set_k(s, 12, k12);
    s->hours = BIT_(t.hour);
    s->verified = false;
    solve_k10(s);
    return true;
}

static int find_session(flap_t *f, const uint8_t *hdr)
{
    for (int i = 0; i < FLAP_MAX_SESSIONS; i++) {
        const flap_session_t *s = &f->st.sessions[i];
        if (s->used && s->hdr[0] == hdr[0] && s->hdr[1] == hdr[1]) return i;
    }
    int i = f->st.next_session % FLAP_MAX_SESSIONS;
    if (i == f->st.active) i = (i + 1) % FLAP_MAX_SESSIONS;
    f->st.next_session = (uint8_t)((i + 1) % FLAP_MAX_SESSIONS);
    flap_session_t *s = &f->st.sessions[i];
    memset(s, 0, sizeof *s);
    s->used = true;
    s->hdr[0] = hdr[0];
    s->hdr[1] = hdr[1];
    return i;
}

// Returns the session once k[4..9] are all known, NULL otherwise.
static flap_session_t *learn_key(flap_t *f, const uint8_t *b, size_t n, flap_time_t t)
{
    int idx = find_session(f, b + 2);
    flap_session_t *s = &f->st.sessions[idx];
    bool changed = false;
    if (!has_k(s, 4)) {
        set_k(s, 4, b[4] ^ (uint8_t)(n - 2));
        set_k(s, 5, b[5] ^ 0x84);
        set_k(s, 8, b[8]);
        changed = true;
    }
    if (n == 24) {
        // movement trigger: always reg 1024 (0x0400), rlen 13, byte 11 = HH, byte 12 = MM
        const int idxs[] = { 6, 7, 9 };
        const uint8_t plain[] = { 0x04, 0x00, 13 };
        for (int j = 0; j < 3; j++) {
            if (!has_k(s, idxs[j])) {
                set_k(s, idxs[j], b[idxs[j]] ^ plain[j]);
                changed = true;
            }
        }
        if (observe_clock_key(f, s, b[11], b[12], t)) changed = true;
    }
    if (n == 12) {
        uint8_t x = 0;
        for (int i = 4; i < 12; i++) x ^= b[i];
        if (!s->has_chk12 || s->chk12 != x) {
            s->has_chk12 = true;
            s->chk12 = x;
            changed = true;
        }
    }
    // cross-check k[11] against reg 33 (hourly battery + clock)
    if ((n == 14 || n == 16) && has_k(s, 6) && has_k(s, 7) && has_k(s, 9)) {
        unsigned reg = ((b[6] ^ s->k[6]) << 8) | (b[7] ^ s->k[7]);
        unsigned rlen = b[9] ^ s->k[9];
        if (reg == 33 && (rlen == 3 || rlen == 5)) {
            // the high bit of the minute byte is not part of the time
            uint8_t b12 = has_k(s, 12) ? (uint8_t)(((b[12] ^ s->k[12]) & 0x7F) ^ s->k[12]) : b[12];
            if (observe_clock_key(f, s, b[11], b12, t)) changed = true;
        }
    }
    if (solve_k10(s)) changed = true;
    if (changed || f->st.active != idx) {
        f->st.active = (int8_t)idx;
        f->dirty = true;
        flog(f, "Session %02x%02x: keys=0x%04x chk12=%s verified=%d", s->hdr[0], s->hdr[1],
             (unsigned)s->known, s->has_chk12 ? "yes" : "no", s->verified);
        flap_sync_key(f);
    }
    return (s->known & KEYS_4_9) == KEYS_4_9 ? s : NULL;
}

// ---- lock commands ----

static void fail_cmd(flap_t *f, const char *reason, int target)
{
    int tgt = target >= 0 ? target : f->pending_target;
    const char *name = tgt >= 0 ? flap_lock_name(tgt) : "unknown";
    f->pending_target = -1;
    snprintf(f->cmd_status, sizeof f->cmd_status, "failed: %s", reason);
    flog(f, "LOCK COMMAND FAILED (%s): %s - flap remains %s", name, reason, flap_lock_name(f->st.lock_mode));
    if (f->ops.command_failed) f->ops.command_failed(f->ops.ctx, name, reason);
    publish(f, FLAP_PUB_LOCK, 0);
}

// ---- flap clock synchronisation ----

static void clock_abort(flap_t *f, const char *reason)
{
    f->clock.step = 0;
    flog(f, "Flap clock synchronisation interrupted: %s", reason);
}

static bool clock_write(flap_t *f, uint16_t reg, uint8_t value, int64_t now_ms)
{
    f->clock.acked = false;
    f->clock.deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    return f->ops.write_register && f->ops.write_register(f->ops.ctx, reg, value);
}

// The minute is written first: the flap cannot roll over to the next hour right after.
static void clock_tick(flap_t *f, flap_time_t t, int64_t now_ms)
{
    if (f->clock.step) {
        if (!f->clock.acked) {
            if (now_ms >= f->clock.deadline_ms) clock_abort(f, "no answer from the flap");
        } else if (f->clock.step == 1) {
            if (t.valid && clock_write(f, FLAP_REG_HOUR, t.hour, now_ms)) f->clock.step = 2;
            else clock_abort(f, "cannot write the hour");
        } else {
            f->clock.step = 0;
            f->clock.synced = true;
            f->clock.synced_ms = now_ms;
            f->clock.dst = t.dst;
            f->clock.flap_wrong = false;
            snprintf(f->clock.synced_at, sizeof f->clock.synced_at, "%02u:%02u:%02u",
                     t.hour % 100u, t.min % 100u, t.sec % 100u);
            flog(f, "Flap clock synchronised at %s", f->clock.synced_at);
        }
        return;
    }
    if (!t.valid || !flap_key_proven(f) || f->pending_target >= 0 || now_ms < f->clock.next_ms) return;
    if (t.min < 1 || t.min >= 58 || t.sec >= 45) return;    // keep clear of the hour change
    int64_t since = now_ms - f->clock.synced_ms;
    bool due = !f->clock.synced || since >= FLAP_CLOCK_PERIOD_MS || t.dst != f->clock.dst ||
               (f->clock.flap_wrong && since >= FLAP_CLOCK_WRONG_MS);
    if (!due) return;
    if (clock_write(f, FLAP_REG_MINUTE, t.min, now_ms)) {
        f->clock.step = 1;
        f->clock.next_ms = now_ms + FLAP_CLOCK_RETRY_MS;
    } else {
        f->clock.next_ms = now_ms + FLAP_CLOCK_BUSY_MS;
    }
}

// ---- commands ----

void flap_command_progress(flap_t *f, bool acked)
{
    if (f->clock.step) {            // not a lock command: leave its status alone
        if (acked) f->clock.acked = true;
        return;
    }
    snprintf(f->cmd_status, sizeof f->cmd_status, "%s", acked ? "acked" : "transmitted");
    publish(f, FLAP_PUB_LOCK, 0);
}

void flap_request_lock(flap_t *f, int mode, int64_t now_ms)
{
    if (mode < 0 || mode >= FLAP_LOCK_COUNT) return;
    if (f->clock.step) clock_abort(f, "a lock command takes priority");
    if (!flap_key_verified(f)) {
        fail_cmd(f, "waiting for key verification", mode);
        return;
    }
    f->pending_target = mode;
    f->pending_deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    snprintf(f->cmd_status, sizeof f->cmd_status, "sending %s", flap_lock_name(mode));
    if (!f->ops.send_lock || !f->ops.send_lock(f->ops.ctx, mode)) {
        fail_cmd(f, "session key not set on the radio", mode);
        return;
    }
    publish(f, FLAP_PUB_LOCK, 0);
}

void flap_refuse_lock(flap_t *f, int mode, const char *reason)
{
    if (mode >= 0 && mode < FLAP_LOCK_COUNT) fail_cmd(f, reason, mode);
}

void flap_tick(flap_t *f, flap_time_t t, int64_t now_ms)
{
    if (f->pending_target >= 0 && now_ms >= f->pending_deadline_ms) {
        char reason[64];
        snprintf(reason, sizeof reason, "timeout waiting for flap (%s)", flap_lock_name(f->pending_target));
        fail_cmd(f, reason, -1);
    }
    clock_tick(f, t, now_ms);
}

// ---- pets ----

static void format_time(char out[9], flap_time_t t)
{
    if (t.valid) snprintf(out, 9, "%02u:%02u:%02u", t.hour % 100u, t.min % 100u, t.sec % 100u);
    else out[0] = '\0';
}

static void set_location(flap_t *f, int slot, flap_location_t loc, flap_time_t t)
{
    f->st.location[slot - 1] = (uint8_t)loc;
    format_time(f->st.since[slot - 1], t);
    f->dirty = true;
}

// A location given by the user instead of the flap; what names the action in the log.
static void correct_location(flap_t *f, int slot, flap_location_t loc, flap_time_t t, const char *what)
{
    set_location(f, slot, loc, t);
    char pet[FLAP_NAME_LEN];
    flap_pet_name(f, slot, pet, sizeof pet);
    flog(f, "MANUAL %s: %s -> %s", what, pet, flap_location_name(loc));
}

void flap_flip_pet(flap_t *f, int slot, flap_time_t t)
{
    if (slot < 1 || slot > FLAP_MAX_PETS) return;
    flap_location_t loc = f->st.location[slot - 1] == FLAP_LOC_INSIDE ? FLAP_LOC_OUTSIDE : FLAP_LOC_INSIDE;
    correct_location(f, slot, loc, t, "FLIP");
    publish(f, FLAP_PUB_PET, slot);
}

bool flap_set_pet_location(flap_t *f, int slot, int location, flap_time_t t)
{
    if (!flap_pet_known(f, slot) || (location != FLAP_LOC_INSIDE && location != FLAP_LOC_OUTSIDE)) return false;
    // an unchanged location keeps its time
    if (f->st.location[slot - 1] != location) correct_location(f, slot, (flap_location_t)location, t, "SET");
    publish(f, FLAP_PUB_PET, slot);
    return true;
}

static void emit_pet(flap_t *f, flap_time_t t, flap_dir_t dir, int slot, const char *flap_time)
{
    bool inferred = false;
    int lock = f->st.lock_mode;
    if (dir == FLAP_DIR_OUT && flap_in_curfew(f, t) &&
        (lock == FLAP_LOCK_CURFEW || lock == FLAP_LOCK_KEEP_IN || lock == FLAP_LOCK_LOCKED)) {
        dir = FLAP_DIR_TRIED_OUT;
    }
    if (slot == 0) {
        flap_location_t want = dir == FLAP_DIR_IN ? FLAP_LOC_OUTSIDE : FLAP_LOC_INSIDE;
        int found = 0, candidate = 0, known = 0;
        for (int i = 0; i < FLAP_MAX_PETS; i++) {
            if (flap_pet_known(f, i + 1)) known++;
            if (f->st.location[i] == want) { found++; candidate = i + 1; }
        }
        if (found == 1) {
            slot = candidate;
            inferred = true;
        } else if (dir == FLAP_DIR_OUT) {
            int cap = known > 1 ? known : 1;
            if (f->pending_unknown_exits < cap) f->pending_unknown_exits++;
        }
    }
    bool moved = slot >= 1 && slot <= FLAP_MAX_PETS && (dir == FLAP_DIR_IN || dir == FLAP_DIR_OUT);
    if (moved) set_location(f, slot, dir == FLAP_DIR_OUT ? FLAP_LOC_OUTSIDE : FLAP_LOC_INSIDE, t);

    flap_event_t *ev = &f->st.last_event;
    memset(ev, 0, sizeof *ev);
    ev->slot = (uint8_t)slot;
    ev->dir = (uint8_t)dir;
    ev->inferred = inferred;
    snprintf(ev->flap_time, sizeof ev->flap_time, "%s", flap_time);
    format_time(ev->time, t);
    f->st.has_event = true;
    f->dirty = true;

    char text[80];
    flap_format_event(f, ev, text, sizeof text);
    flog(f, "EVENT: %s (flap %s%s)", text, ev->flap_time, inferred ? ", inferred" : "");
    publish(f, FLAP_PUB_EVENT, slot);
    if (moved) publish(f, FLAP_PUB_PET, slot);
}

// ---- long reports ----

// A long report is a 6 byte header, records of 31 bytes and a checksum. Offsets within a
// record: 3..8 counter and time, 17..18 direction, 19..24 chip.
#define LONG_HEADER 6
#define LONG_RECORD 31

static bool is_long_report(size_t n)
{
    return n >= LONG_HEADER + LONG_RECORD + 1 && (n - LONG_HEADER - 1) % LONG_RECORD == 0;
}

static const flap_chip_t *find_chip(const flap_t *f, const flap_passage_t *p)
{
    if (memcmp(f->st.calib.hdr, p->hdr, 2)) return NULL;
    for (int i = 0; i < FLAP_MAX_CHIPS; i++) {
        const flap_chip_t *c = &f->st.calib.chips[i];
        if (c->slot && c->pos == p->pos && !memcmp(c->chip, p->chip, FLAP_CHIP_LEN)) return c;
    }
    return NULL;
}

static bool is_blank(const uint8_t number[FLAP_CHIP_LEN])
{
    static const uint8_t none[FLAP_CHIP_LEN];
    return !memcmp(number, none, FLAP_CHIP_LEN);
}

static int slot_of_number(const flap_t *f, const uint8_t number[FLAP_CHIP_LEN])
{
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        if ((f->cfg.numbered & BIT_(i)) && !memcmp(f->cfg.numbers[i], number, FLAP_CHIP_LEN)) return i + 1;
    }
    return 0;
}

bool flap_passage_number(const flap_t *f, const flap_passage_t *p, uint8_t number[FLAP_CHIP_LEN])
{
    const flap_chip_key_t *k = &f->st.chip_key;
    if (memcmp(k->hdr, p->hdr, 2) || !(k->known & BIT_(p->pos))) return false;
    for (int i = 0; i < FLAP_CHIP_LEN; i++) number[i] = p->chip[i] ^ k->key[p->pos][i];
    return true;
}

int flap_passage_slot(const flap_t *f, const flap_passage_t *p)
{
    uint8_t number[FLAP_CHIP_LEN];
    if (flap_passage_number(f, p, number)) {
        if (is_blank(number)) return FLAP_NOT_A_PET;
        int slot = slot_of_number(f, number);
        if (slot) return slot;
    }
    const flap_chip_t *c = find_chip(f, p);
    return c ? c->slot : 0;
}

int flap_passage_dir(const flap_t *f, const flap_passage_t *p)
{
    const flap_calib_t *c = &f->st.calib;
    if (memcmp(c->hdr, p->hdr, 2) || !(c->out_known & BIT_(p->pos))) return -1;
    const uint8_t *out = c->out[p->pos];
    if (p->code[0] == out[0] && p->code[1] == out[1]) return FLAP_DIR_OUT;
    // coming in only differs from going out by the lowest bit, whatever the key
    if (p->code[0] == (out[0] ^ 1) && p->code[1] == (out[1] ^ 1)) return FLAP_DIR_IN;
    return -1;
}

static bool is_pet(int slot)
{
    return slot >= 1 && slot <= FLAP_MAX_PETS;
}

static const flap_passage_t *passage_by_id(const flap_t *f, uint32_t id)
{
    for (int i = 0; i < FLAP_PASSAGES && id; i++) {
        if (f->passages[i].id == id) return &f->passages[i];
    }
    return NULL;
}

// The calibration of the session of p, emptied first if it belonged to another session.
static flap_calib_t *calib_for(flap_t *f, const flap_passage_t *p)
{
    flap_calib_t *c = &f->st.calib;
    if (memcmp(c->hdr, p->hdr, 2)) {
        memset(c, 0, sizeof *c);
        memcpy(c->hdr, p->hdr, 2);
    }
    f->dirty = true;
    return c;
}

// Gives a chip number to a pet slot (0: to none) and takes it away from any other.
static void set_number(flap_t *f, int slot, const uint8_t number[FLAP_CHIP_LEN])
{
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        if ((f->cfg.numbered & BIT_(i)) && !memcmp(f->cfg.numbers[i], number, FLAP_CHIP_LEN)) {
            f->cfg.numbered &= (uint8_t)~BIT_(i);
            memset(f->cfg.numbers[i], 0, FLAP_CHIP_LEN);
        }
    }
    if (slot) {
        memcpy(f->cfg.numbers[slot - 1], number, FLAP_CHIP_LEN);
        f->cfg.numbered |= (uint8_t)BIT_(slot - 1);
    }
    f->cfg_dirty = true;
}

bool flap_assign_chip(flap_t *f, uint32_t id, int slot)
{
    const flap_passage_t *p = passage_by_id(f, id);
    if (!p || slot < 0 || slot > FLAP_NOT_A_PET) return false;
    uint8_t number[FLAP_CHIP_LEN];
    if (flap_passage_number(f, p, number) && !is_blank(number)) {
        if (is_pet(slot)) {
            // the number goes with the pet; a value named by hand is no longer needed
            set_number(f, slot, number);
            flap_chip_t *named = (flap_chip_t *)find_chip(f, p);
            if (named) {
                named->slot = 0;
                f->dirty = true;
            }
            char text[FLAP_CHIP_TEXT], pet[FLAP_NAME_LEN];
            flap_format_chip(number, text);
            flap_pet_name(f, slot, pet, sizeof pet);
            flog(f, "Chip %s is now '%s'", text, pet);
            return true;
        }
        if (slot_of_number(f, number)) set_number(f, 0, number);
    }
    flap_calib_t *c = calib_for(f, p);
    flap_chip_t *entry = (flap_chip_t *)find_chip(f, p);
    for (int i = 0; i < FLAP_MAX_CHIPS && !entry && slot; i++) {
        if (!c->chips[i].slot) entry = &c->chips[i];
    }
    if (!entry) return !slot;     // nothing to forget, or no room left
    entry->slot = (uint8_t)slot;
    entry->pos = p->pos;
    memcpy(entry->chip, p->chip, FLAP_CHIP_LEN);
    char pet[FLAP_NAME_LEN] = "not a pet";
    if (slot != FLAP_NOT_A_PET) flap_pet_name(f, slot, pet, sizeof pet);    // 0 = "unknown"
    flog(f, "Chip of passage %u is now '%s'", (unsigned)id, pet);
    return true;
}

bool flap_label_passage(flap_t *f, uint32_t id, flap_dir_t dir)
{
    const flap_passage_t *p = passage_by_id(f, id);
    // other records have direction bytes that mean nothing: they must not calibrate
    if (!p || !is_pet(flap_passage_slot(f, p)) || (dir != FLAP_DIR_IN && dir != FLAP_DIR_OUT)) return false;
    flap_calib_t *c = calib_for(f, p);
    uint8_t flip = dir == FLAP_DIR_IN;
    c->out[p->pos][0] = p->code[0] ^ flip;
    c->out[p->pos][1] = p->code[1] ^ flip;
    c->out_known |= (uint8_t)BIT_(p->pos);
    flog(f, "Passage %u was going %s: direction of record %u calibrated", (unsigned)id, flap_dir_name(dir),
         p->pos + 1u);
    return true;
}

void flap_reset_calibration(flap_t *f)
{
    memset(&f->st.calib, 0, sizeof f->st.calib);
    memset(&f->st.chip_key, 0, sizeof f->st.chip_key);
    memset(f->seen, 0, sizeof f->seen);
    f->dirty = true;
    flog(f, "Chip names and directions forgotten");
}

// Remembers the chip values of the session, to find the key of their position.
static void note_chip(flap_t *f, const flap_passage_t *p)
{
    if (memcmp(f->seen_hdr, p->hdr, 2)) {
        memset(f->seen, 0, sizeof f->seen);
        memcpy(f->seen_hdr, p->hdr, 2);
    }
    flap_seen_t *set = f->seen[p->pos], *entry = NULL;
    for (int i = 0; i < FLAP_SEEN_CHIPS && !entry; i++) {
        if (set[i].count && !memcmp(set[i].chip, p->chip, FLAP_CHIP_LEN)) entry = &set[i];
    }
    if (!entry) {       // replaces the least frequent value, the oldest of those
        entry = &set[0];
        for (int i = 1; i < FLAP_SEEN_CHIPS; i++) {
            if (set[i].count < entry->count || (set[i].count == entry->count && set[i].last < entry->last)) {
                entry = &set[i];
            }
        }
        memset(entry, 0, sizeof *entry);
        memcpy(entry->chip, p->chip, FLAP_CHIP_LEN);
    }
    if (entry->count < UINT16_MAX) entry->count++;
    entry->last = p->id;
}

// How many values of a position are configured chip numbers if `blank` means "no chip".
static int key_score(const flap_t *f, unsigned pos, const uint8_t blank[FLAP_CHIP_LEN])
{
    int score = 0;
    for (int i = 0; i < FLAP_SEEN_CHIPS; i++) {
        const flap_seen_t *v = &f->seen[pos][i];
        if (!v->count) continue;
        uint8_t number[FLAP_CHIP_LEN];
        for (int j = 0; j < FLAP_CHIP_LEN; j++) number[j] = v->chip[j] ^ blank[j];
        if (slot_of_number(f, number)) score++;
    }
    return score;
}

// Whether bytes can be the number of a pet microchip: it starts with the code of the home
// country, or of a manufacturer (900 to 998).
static bool plausible_microchip(const flap_t *f, const uint8_t number[FLAP_CHIP_LEN])
{
    unsigned country = (unsigned)(number[5] << 2 | number[4] >> 6);
    return number[5] && (country == f->cfg.home_country || (country >= 900 && country <= 998));
}

// Without configured numbers: how many other values would be microchip numbers if `blank`
// meant "no chip". Zero unless this is convincing: two of them, or only one while the blank
// value, which follows every passage, is clearly more frequent.
static int discovery_score(const flap_t *f, unsigned pos, const flap_seen_t *blank)
{
    int matches = 0;
    unsigned other = 0;
    for (int i = 0; i < FLAP_SEEN_CHIPS; i++) {
        const flap_seen_t *v = &f->seen[pos][i];
        if (!v->count || v == blank || v->count > blank->count) continue;
        uint8_t number[FLAP_CHIP_LEN];
        for (int j = 0; j < FLAP_CHIP_LEN; j++) number[j] = v->chip[j] ^ blank->chip[j];
        if (!plausible_microchip(f, number)) continue;
        matches++;
        other = v->count;
    }
    return matches >= 2 || (matches == 1 && blank->count >= other + 2) ? matches : 0;
}

static const flap_seen_t *discover_blank(const flap_t *f, unsigned pos)
{
    const flap_seen_t *best = NULL;
    int best_score = 0;
    for (int i = 0; i < FLAP_SEEN_CHIPS; i++) {
        const flap_seen_t *v = &f->seen[pos][i];
        int score = v->count ? discovery_score(f, pos, v) : 0;
        if (score && (!best || score > best_score || (score == best_score && v->count > best->count))) {
            best = v;
            best_score = score;
        }
    }
    return best;
}

// Without a chip the flap sends an empty number, so those bytes are the key of the
// position. That value is recognised because it turns others into configured numbers.
// Returns true if the key of the position has just changed.
static bool learn_chip_key(flap_t *f, const uint8_t *hdr, unsigned pos)
{
    const flap_seen_t *best = NULL;
    int best_score = 0;
    for (int i = 0; i < FLAP_SEEN_CHIPS; i++) {
        const flap_seen_t *v = &f->seen[pos][i];
        int score = v->count ? key_score(f, pos, v->chip) : 0;
        if (!score) continue;
        // "no chip" follows the passages: on a tie it is the most frequent value, or the latest
        if (!best || score > best_score || (score == best_score &&
            (v->count > best->count || (v->count == best->count && v->last > best->last)))) {
            best = v;
            best_score = score;
        }
    }
    flap_chip_key_t *k = &f->st.chip_key;
    bool same_session = !memcmp(k->hdr, hdr, 2);
    bool known = same_session && (k->known & BIT_(pos));
    if (!best) {
        // no configured number appears: look for the value that makes the others look like chips
        if (known || !(best = discover_blank(f, pos))) return false;
    } else if (known) {
        if (!memcmp(k->key[pos], best->chip, FLAP_CHIP_LEN)) return false;
        // a key is only replaced by one explaining more, or as much with a more frequent value
        int score = key_score(f, pos, k->key[pos]);
        unsigned count = 0;
        for (int i = 0; i < FLAP_SEEN_CHIPS; i++) {
            if (!memcmp(f->seen[pos][i].chip, k->key[pos], FLAP_CHIP_LEN)) count = f->seen[pos][i].count;
        }
        if (best_score < score || (best_score == score && best->count <= count)) return false;
    }
    if (!same_session) {
        k->known = 0;
        memcpy(k->hdr, hdr, 2);
    }
    memcpy(k->key[pos], best->chip, FLAP_CHIP_LEN);
    k->known |= BIT_(pos);
    f->dirty = true;
    flog(f, "Chip numbers of record %u can now be read", pos + 1u);
    return true;
}

int flap_new_chips(const flap_t *f, uint8_t out[][FLAP_CHIP_LEN], int max)
{
    const flap_chip_key_t *k = &f->st.chip_key;
    int count = 0;
    if (memcmp(k->hdr, f->seen_hdr, 2)) return 0;
    for (unsigned pos = 0; pos < FLAP_LONG_RECORDS; pos++) {
        if (!(k->known & BIT_(pos))) continue;
        for (int i = 0; i < FLAP_SEEN_CHIPS && count < max; i++) {
            const flap_seen_t *v = &f->seen[pos][i];
            if (!v->count) continue;
            uint8_t number[FLAP_CHIP_LEN];
            for (int j = 0; j < FLAP_CHIP_LEN; j++) number[j] = v->chip[j] ^ k->key[pos][j];
            if (is_blank(number) || slot_of_number(f, number)) continue;
            flap_passage_t as_received = { .pos = (uint8_t)pos };
            memcpy(as_received.hdr, k->hdr, 2);
            memcpy(as_received.chip, v->chip, FLAP_CHIP_LEN);
            const flap_chip_t *named = find_chip(f, &as_received);
            if (named && named->slot == FLAP_NOT_A_PET) continue;
            bool listed = false;
            for (int j = 0; j < count; j++) listed = listed || !memcmp(out[j], number, FLAP_CHIP_LEN);
            if (!listed) memcpy(out[count++], number, FLAP_CHIP_LEN);
        }
    }
    return count;
}

int flap_add_pet(flap_t *f, const uint8_t number[FLAP_CHIP_LEN], const char *name)
{
    if (is_blank(number) || !name[0]) return 0;
    int slot = slot_of_number(f, number);
    for (int i = 0; i < FLAP_MAX_PETS && !slot; i++) {
        if (!(f->cfg.numbered & BIT_(i)) && f->cfg.pets[i][0] && str_ieq(f->cfg.pets[i], name)) slot = i + 1;
    }
    for (int i = 0; i < FLAP_MAX_PETS && !slot; i++) {
        if (!(f->cfg.numbered & BIT_(i)) && !flap_pet_known(f, i + 1)) slot = i + 1;
    }
    if (!slot || !flap_rename_pet(f, slot, name)) return 0;
    set_number(f, slot, number);
    return slot;
}

// Moves the pet of a passage, once, if its chip and direction are known.
static void apply_passage(flap_t *f, flap_passage_t *p, flap_time_t t)
{
    int slot = flap_passage_slot(f, p), dir = flap_passage_dir(f, p);
    if (p->applied || !is_pet(slot) || dir < 0) return;
    p->applied = true;
    emit_pet(f, t, (flap_dir_t)dir, slot, "");
}

// The flap repeats a report until it is satisfied: a record counts once.
static bool passage_seen(const flap_t *f, const uint8_t *hdr, unsigned pos, const uint8_t *stamp)
{
    for (int i = 0; i < FLAP_PASSAGES; i++) {
        const flap_passage_t *p = &f->passages[i];
        if (p->id && p->pos == pos && !memcmp(p->hdr, hdr, 2) && !memcmp(p->stamp, stamp, sizeof p->stamp)) {
            return true;
        }
    }
    return false;
}

static void handle_long_report(flap_t *f, const uint8_t *b, size_t n, flap_time_t t)
{
    size_t records = (n - LONG_HEADER - 1) / LONG_RECORD;
    for (unsigned pos = 0; pos < records && pos < FLAP_LONG_RECORDS; pos++) {
        const uint8_t *r = b + LONG_HEADER + LONG_RECORD * pos;
        if (passage_seen(f, b + 2, pos, r + 3)) continue;
        flap_passage_t *p = &f->passages[f->passage_id % FLAP_PASSAGES];
        memset(p, 0, sizeof *p);
        p->id = ++f->passage_id;
        memcpy(p->hdr, b + 2, 2);
        p->pos = (uint8_t)pos;
        memcpy(p->stamp, r + 3, sizeof p->stamp);
        memcpy(p->code, r + 17, sizeof p->code);
        memcpy(p->chip, r + 19, FLAP_CHIP_LEN);
        format_time(p->time, t);
        note_chip(f, p);
        if (learn_chip_key(f, p->hdr, pos)) {
            // the passages received just before the key was found, oldest first
            for (uint32_t age = FLAP_PASSAGES - 1; age > 0; age--) {
                if (p->id <= age) continue;
                flap_passage_t *q = &f->passages[(p->id - age - 1) % FLAP_PASSAGES];
                if (q->pos == pos && !memcmp(q->hdr, p->hdr, 2)) apply_passage(f, q, t);
            }
        }
        int slot = flap_passage_slot(f, p), dir = flap_passage_dir(f, p);
        flog(f, "Passage %u (record %u): chip %02x%02x%02x%02x%02x%02x code %02x%02x, pet %d, %s",
             (unsigned)p->id, pos + 1u, p->chip[0], p->chip[1], p->chip[2], p->chip[3], p->chip[4], p->chip[5],
             p->code[0], p->code[1], slot, dir < 0 ? "no direction" : flap_dir_name(dir));
        publish(f, FLAP_PUB_PASSAGE, slot);
        apply_passage(f, p, t);
    }
}

// ---- frame decoding ----

static bool is_duplicate(flap_t *f, const uint8_t *p, size_t n, int64_t now_ms)
{
    uint32_t h = 2166136261u;   // FNV-1a
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    int slot = 0;
    for (int i = 0; i < FLAP_DEDUP_SLOTS; i++) {
        if (f->dedup[i].used && f->dedup[i].hash == h) {
            if (now_ms - f->dedup[i].ms < 5000) return true;
            slot = i;
            break;
        }
        // otherwise reuse a free entry, else the oldest one
        if (f->dedup[slot].used && (!f->dedup[i].used || f->dedup[i].ms < f->dedup[slot].ms)) slot = i;
    }
    f->dedup[slot].used = true;
    f->dedup[slot].hash = h;
    f->dedup[slot].ms = now_ms;
    return false;
}

void flap_handle_frame(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms)
{
    if (n < 12 || n > 127 || b[0] != 0x01) return;
    flap_session_t *s = learn_key(f, b, n, t);
    if (is_long_report(n)) {
        // learn_key made this session the active one; its byte 4 gives the length
        if (b[4] == (uint8_t)((n - 2) ^ f->st.sessions[f->st.active].k[4])) handle_long_report(f, b, n, t);
        return;
    }
    if (!s || b[4] != (uint8_t)((n - 2) ^ s->k[4])) return;
    const uint8_t *k = s->k;
    unsigned reg = ((b[6] ^ k[6]) << 8) | (b[7] ^ k[7]);
    unsigned rlen = b[9] ^ k[9];

    // 24B movement trigger: remembered for the named pet frame that follows
    if (n == 24 && reg == 1024 && rlen == 13) {
        unsigned hr = has_k(s, 11) ? (unsigned)(b[11] ^ k[11]) : 99;
        unsigned mn = has_k(s, 12) ? (unsigned)(b[12] ^ k[12]) : 99;
        if (hr < 24 && mn < 60) snprintf(f->last24_time, sizeof f->last24_time, "%02u:%02u", hr, mn);
        else snprintf(f->last24_time, sizeof f->last24_time, "??:??");
        f->last24_dir = has_k(s, 13) ? (b[13] ^ k[13]) : -1;
        return;
    }

    if (is_duplicate(f, b + 4, n - 4, now_ms)) return;

    // 12B lock mode (reg 36)
    if (n == 12 && reg == 36 && rlen == 1 && has_k(s, 10)) {
        int code = b[10] ^ k[10];
        if (code < FLAP_LOCK_COUNT) {
            f->st.lock_mode = (int8_t)code;
            f->dirty = true;
            flog(f, "LOCK MODE -> %s (code %d)", flap_lock_name(code), code);
            if (f->pending_target >= 0 && code != f->pending_target) {
                char reason[80];
                snprintf(reason, sizeof reason, "flap reported %s instead of %s",
                         flap_lock_name(code), flap_lock_name(f->pending_target));
                fail_cmd(f, reason, -1);
                return;
            }
            f->pending_target = -1;
            snprintf(f->cmd_status, sizeof f->cmd_status, "confirmed");
            publish(f, FLAP_PUB_LOCK, 0);
        }
        return;
    }

    // 14B/16B battery + clock (reg 33)
    if (reg == 33 && (rlen == 3 || rlen == 5) && n >= 13 && has_k(s, 10) && has_k(s, 11)) {
        uint8_t adc = b[10] ^ k[10];
        unsigned hr = b[11] ^ k[11];
        unsigned mn = has_k(s, 12) ? (unsigned)((b[12] ^ k[12]) & 0x7F) : 0;
        f->st.battery.valid = true;
        f->st.battery.adc = adc;
        if (hr < 24 && mn < 60) snprintf(f->st.battery.clock, sizeof f->st.battery.clock, "%02u:%02u", hr, mn);
        else f->st.battery.clock[0] = '\0';
        format_time(f->st.battery.time, t);
        f->dirty = true;
        flog(f, "BATTERY %.2fV (%d%%, adc=%u) clock=%s", flap_battery_volts(adc), flap_battery_pct(adc),
             adc, f->st.battery.clock);
        if (rlen == 5 && n >= 16 && has_k(s, 13)) {
            int code = b[13] ^ k[13];
            if (code < FLAP_LOCK_COUNT) {
                f->st.lock_mode = (int8_t)code;
                publish(f, FLAP_PUB_LOCK, 0);
            }
        }
        publish(f, FLAP_PUB_BATTERY, 0);
        return;
    }

    // 17B curfew schedule (reg 519)
    if (n == 17 && reg == 519 && rlen == 6 &&
        has_k(s, 10) && has_k(s, 11) && has_k(s, 12) && has_k(s, 13)) {
        uint8_t code = b[10] ^ k[10], fh = b[11] ^ k[11], fm = b[12] ^ k[12], th = b[13] ^ k[13];
        uint8_t tm = has_k(s, 14) ? (b[14] ^ k[14]) : 0;
        if (fh < 24 && fm < 60 && th < 24 && tm < 60) {
            f->st.curfew.valid = true;
            f->st.curfew.state_code = code;
            f->st.curfew.lock_min = (uint16_t)(fh * 60 + fm);
            f->st.curfew.unlock_min = (uint16_t)(th * 60 + tm);
            f->dirty = true;
            flog(f, "CURFEW -> state %u (%02u:%02u -> %02u:%02u)", code, fh, fm, th, tm);
            publish(f, FLAP_PUB_ALL, 0);
        }
        return;
    }

    // 27B hourly curfew telemetry (reg 634)
    if (n == 27 && reg == 634 && rlen == 16 && has_k(s, 10)) {
        f->st.flap_curfew = (b[10] ^ k[10]) == 0x02 ? FLAP_CURFEW_OPEN : FLAP_CURFEW_LOCKED;
        f->dirty = true;
        publish(f, FLAP_PUB_ALL, 0);
        return;
    }

    // 14B named pet follow-up (reg 528 + 3*(slot-1))
    if (n == 14 && reg >= 528 && (reg - 528) % 3 == 0 && rlen == 3) {
        unsigned slot = (reg - 528) / 3 + 1;
        if (slot > 255) return;
        int dir_byte = f->last24_dir >= 0 ? f->last24_dir : has_k(s, 12) ? (b[12] ^ k[12]) : 0x61;
        int low = dir_byte & 0x0F;
        flap_dir_t dir = FLAP_DIR_IN;
        if (low == 0 || low == 5) {
            dir = FLAP_DIR_LOOKED_IN;
        } else if (low == 2) {
            dir = FLAP_DIR_OUT;
        } else if (f->cfg.toggle_on_in) {
            int lock = f->st.lock_mode;
            bool blocked = lock == FLAP_LOCK_KEEP_IN || lock == FLAP_LOCK_LOCKED ||
                           (lock == FLAP_LOCK_CURFEW && flap_in_curfew(f, t));
            if (blocked) {
                f->pending_unknown_exits = 0;
            } else if (slot <= FLAP_MAX_PETS && f->st.location[slot - 1] == FLAP_LOC_INSIDE) {
                if (f->pending_unknown_exits > 0) f->pending_unknown_exits--;
                else dir = FLAP_DIR_OUT;
            }
        }
        emit_pet(f, t, dir, (int)slot, f->last24_time[0] ? f->last24_time : "??:??");
        return;
    }

    // 20B unknown pet exit (reg 621)
    if (n == 20 && reg == 621 && rlen == 9 && has_k(s, 10) && has_k(s, 11)) {
        unsigned hr = b[10] ^ k[10], mn = b[11] ^ k[11];
        if (hr < 24) {
            char ft[6];
            if (mn < 60) snprintf(ft, sizeof ft, "%02u:%02u", hr, mn);
            else snprintf(ft, sizeof ft, "%02u:??", hr);
            emit_pet(f, t, FLAP_DIR_OUT, 0, ft);
        }
    }
}
