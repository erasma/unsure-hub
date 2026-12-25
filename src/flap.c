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

// A long report is a 6 byte header, records of 31 bytes and a checksum. Offsets within a
// record: 3..8 counter and time, 17..18 direction, 19..24 chip.
#define LONG_HEADER 6
#define LONG_RECORD 31

// record types used by the plain record walker
#define TYPE_ACK     0x00
#define TYPE_BATTERY 0x0c
#define TYPE_STATUS  0x0d
#define TYPE_SETTING 0x11
#define BATTERY_MIN  1000
#define BATTERY_MAX  10000

// states saved before the records or the hub curfew have the size up to them
_Static_assert(offsetof(flap_state_t, records) == offsetof(flap_state_t, chip_key) + sizeof(flap_chip_key_t),
               "the stored state changed");
_Static_assert(offsetof(flap_state_t, hub_curfew) ==
               offsetof(flap_state_t, records) + sizeof((flap_state_t){ 0 }.records),
               "the stored state changed");
_Static_assert(sizeof(flap_state_t) == offsetof(flap_state_t, hub_curfew) + 4, "the stored state changed");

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

static int slot_of_number(const flap_t *f, const uint8_t number[FLAP_CHIP_LEN]);
static void set_number(flap_t *f, int slot, const uint8_t number[FLAP_CHIP_LEN]);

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
    case FLAP_DIR_LOOKED_IN: return "looked in";
    case FLAP_DIR_STAYED_IN: return "did not go out";
    case FLAP_DIR_STAYED_OUT: return "did not come in";
    default:                 return "did not go through";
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
           (f->cfg.pets[slot - 1][0] || (f->cfg.numbered & BIT_(slot - 1)) ||
            f->st.location[slot - 1] != FLAP_LOC_UNKNOWN);
}

void flap_pet_name(const flap_t *f, int slot, char *out, size_t len)
{
    if (slot <= 0) snprintf(out, len, "unknown");
    else if (slot <= FLAP_MAX_PETS && f->cfg.pets[slot - 1][0]) snprintf(out, len, "%s", f->cfg.pets[slot - 1]);
    else snprintf(out, len, "Pet %d", slot);
}

static int ignored_index(const flap_cfg_t *cfg, const uint8_t number[FLAP_CHIP_LEN])
{
    for (int i = 0; i < cfg->ignored_count; i++) {
        if (!memcmp(cfg->ignored[i], number, FLAP_CHIP_LEN)) return i;
    }
    return -1;
}

// Adds a chip to the ignored ones, the oldest giving way when they are too many.
static void ignore_chip(flap_cfg_t *cfg, const uint8_t number[FLAP_CHIP_LEN])
{
    if (ignored_index(cfg, number) >= 0) return;
    if (cfg->ignored_count == FLAP_MAX_IGNORED) {
        memmove(cfg->ignored[0], cfg->ignored[1], sizeof cfg->ignored - sizeof cfg->ignored[0]);
        cfg->ignored_count--;
    }
    memcpy(cfg->ignored[cfg->ignored_count++], number, FLAP_CHIP_LEN);
}

static void unignore_chip(flap_cfg_t *cfg, const uint8_t number[FLAP_CHIP_LEN])
{
    int i = ignored_index(cfg, number);
    if (i < 0) return;
    memmove(cfg->ignored[i], cfg->ignored[i + 1], (size_t)(cfg->ignored_count - i - 1) * FLAP_CHIP_LEN);
    cfg->ignored_count--;
    memset(cfg->ignored[cfg->ignored_count], 0, FLAP_CHIP_LEN);
}

// Forgets a pet: its name, chip number and location. Its chip is ignored from then on.
static void erase_pet(flap_t *f, int slot)
{
    if (f->cfg.numbered & BIT_(slot - 1)) ignore_chip(&f->cfg, f->cfg.numbers[slot - 1]);
    memset(f->cfg.pets[slot - 1], 0, FLAP_NAME_LEN);
    f->cfg.numbered &= (uint8_t)~BIT_(slot - 1);
    memset(f->cfg.numbers[slot - 1], 0, FLAP_CHIP_LEN);
    f->st.location[slot - 1] = FLAP_LOC_UNKNOWN;
    f->st.since[slot - 1][0] = '\0';
    if (f->pending_pet == slot) f->pending_pet = 0;    // its access is no longer followed
    f->dirty = true;
}

bool flap_rename_pet(flap_t *f, int slot, const char *name)
{
    if (slot < 1 || slot > FLAP_MAX_PETS) return false;
    while (*name == ' ') name++;
    size_t n = strlen(name);
    while (n && name[n - 1] == ' ') n--;
    if (!n) {
        erase_pet(f, slot);
        f->cfg_dirty = true;
        flog(f, "Pet %d is forgotten", slot);
        return true;
    }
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
    f->cfg_dirty = true;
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
        snprintf(base, sizeof base, "A pet %s",
                 ev->dir == FLAP_DIR_IN ? "came in" : ev->dir == FLAP_DIR_OUT ? "went out" : flap_dir_name(ev->dir));
    } else {
        char pet[FLAP_NAME_LEN];
        flap_pet_name(f, ev->slot, pet, sizeof pet);
        snprintf(base, sizeof base, "%s %s", pet, flap_dir_name(ev->dir));
    }
    if (ev->time[0]) snprintf(out, len, "%s \xc2\xb7 %.5s", base, ev->time);
    else snprintf(out, len, "%s", base);
}

double flap_battery_volts(const flap_t *f)
{
    // a flap using records gives millivolts, another one V = 2.1075 + adc * 0.0225
    double volts = f->st.battery_mv ? f->st.battery_mv / 1000.0 : 2.1075 + f->st.battery.adc * 0.0225;
    // correctly rounded to 2 decimals
    char text[16];
    snprintf(text, sizeof text, "%.2f", volts);
    return strtod(text, NULL);
}

int flap_battery_pct(const flap_t *f)
{
    // 4.4 V = 0 %, 6.0 V = 100 %
    double pct = nearbyint((flap_battery_volts(f) - 4.4) / 1.6 * 100.0);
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

flap_win_parse_t flap_parse_curfew_window(rec_curfew_win_t *w, const char *text)
{
    *w = (rec_curfew_win_t){ 12, 0, 12, 1, false };    // the 1-minute off placeholder
    if (!text) return FLAP_WIN_EMPTY;
    char span[16];
    snprintf(span, sizeof span, "%.14s", text);
    size_t len = strlen(span);
    while (len && span[len - 1] == ' ') span[--len] = '\0';
    char *p = span;
    while (*p == ' ') p++;
    if (!*p) return FLAP_WIN_EMPTY;
    char *dash = strchr(p, '-');
    if (!dash) return FLAP_WIN_INVALID;
    *dash = '\0';
    char *hi = dash + 1;
    while (*hi == ' ') hi++;
    uint16_t lo = 0, minutes = 0;
    if (!flap_parse_hhmm(p, &lo)) return FLAP_WIN_INVALID;
    if (!flap_parse_hhmm(hi, &minutes)) return FLAP_WIN_INVALID;
    if (lo == minutes) return FLAP_WIN_INVALID;                // start equal to end
    if (lo == 12 * 60 && minutes == 12 * 60 + 1) return FLAP_WIN_EMPTY;    // the off placeholder
    w->start_hour = (uint8_t)(lo / 60);
    w->start_min = (uint8_t)(lo % 60);
    w->end_hour = (uint8_t)(minutes / 60);
    w->end_min = (uint8_t)(minutes % 60);
    w->on = true;    // a records curfew window is keep-in; keep-out lives in the lock mode
    return FLAP_WIN_VALID;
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

bool flap_parse_ignored(const char *spec, flap_cfg_t *cfg)
{
    memset(cfg->ignored, 0, sizeof cfg->ignored);
    cfg->ignored_count = 0;
    bool ok = true;
    for (const char *p = spec; *p;) {
        size_t n = strcspn(p, ",");
        uint8_t number[FLAP_CHIP_LEN];
        if (strspn(p, " ") >= n) {
            // an empty entry
        } else if (!parse_chip(p, n, number) || cfg->ignored_count == FLAP_MAX_IGNORED) {
            ok = false;
        } else {
            ignore_chip(cfg, number);
        }
        p += n;
        if (*p) p++;
    }
    return ok;
}

void flap_format_ignored(const flap_cfg_t *cfg, char *out, size_t len)
{
    size_t used = 0;
    if (len) out[0] = '\0';
    for (int i = 0; i < cfg->ignored_count && used < len; i++) {
        char text[FLAP_CHIP_TEXT];
        flap_format_chip(cfg->ignored[i], text);
        used += (size_t)snprintf(out + used, len - used, "%s%s", used ? "," : "", text);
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
    // the curfew of a flap using records is that of the hub, kept in the times of cfg
    bool own = f->st.curfew.valid && !f->st.records.key.valid;
    *lock_min = own ? f->st.curfew.lock_min : f->cfg.fallback_lock_min;
    *unlock_min = own ? f->st.curfew.unlock_min : f->cfg.fallback_unlock_min;
}

void flap_set_curfew_times(flap_t *f, uint16_t lock_min, uint16_t unlock_min)
{
    if (lock_min >= 24 * 60 || unlock_min >= 24 * 60) return;
    // the same time twice is a window never in: only for the hub applying the curfew to a flap using records
    if (lock_min == unlock_min && !f->st.records.key.valid) return;
    f->cfg.fallback_lock_min = lock_min;
    f->cfg.fallback_unlock_min = unlock_min;
    f->cfg_dirty = true;
    f->curfew_retry_ms = 0;    // the hub curfew follows at once
    flog(f, "CURFEW times %02u:%02u - %02u:%02u", lock_min / 60u, lock_min % 60u, unlock_min / 60u,
         unlock_min % 60u);
    publish(f, FLAP_PUB_ALL, 0);
}

static bool in_window(uint16_t lo, uint16_t hi, uint16_t now)
{
    return lo > hi ? (now >= lo || now < hi) : (now >= lo && now < hi);
}

// Whether one of the other windows of the hub holds the time.
static bool in_extra_windows(const flap_t *f, uint16_t now)
{
    for (int i = 0; i < FLAP_CURFEW_EXTRA; i++) {
        if (f->cfg.extra[i].on && in_window(f->cfg.extra[i].lock_min, f->cfg.extra[i].unlock_min, now)) return true;
    }
    return false;
}

void flap_format_curfew_extra(const flap_cfg_t *cfg, char *out, size_t size)
{
    size_t n = 0;
    out[0] = '\0';
    for (int i = 0; i < FLAP_CURFEW_EXTRA && n + 1 < size; i++) {
        int k = 0;
        if (cfg->extra[i].on) {
            k = snprintf(out + n, size - n, "%02u:%02u-%02u:%02u", cfg->extra[i].lock_min / 60u,
                         cfg->extra[i].lock_min % 60u, cfg->extra[i].unlock_min / 60u, cfg->extra[i].unlock_min % 60u);
        }
        if (k < 0 || (size_t)k >= size - n) return;
        n += (size_t)k;
        if (i + 1 < FLAP_CURFEW_EXTRA && n + 1 < size) {
            out[n++] = ',';
            out[n] = '\0';
        }
    }
}

bool flap_parse_curfew_extra(const char *spec, flap_cfg_t *cfg)
{
    typeof(cfg->extra) got;
    memset(got, 0, sizeof got);
    const char *p = spec;
    for (int i = 0; i < FLAP_CURFEW_EXTRA; i++) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len) {
            // HH:MM-HH:MM
            char a[6], b[6];
            if (len != 11 || p[5] != '-') return false;
            memcpy(a, p, 5);
            a[5] = '\0';
            memcpy(b, p + 6, 5);
            b[5] = '\0';
            uint16_t lo, hi;
            if (!flap_parse_hhmm(a, &lo) || !flap_parse_hhmm(b, &hi)) return false;
            got[i].lock_min = lo;
            got[i].unlock_min = hi;
            got[i].on = true;
        }
        if (!end) {
            p += len;
            if (i + 1 < FLAP_CURFEW_EXTRA) return false;    // fewer entries than windows
        } else {
            if (i + 1 == FLAP_CURFEW_EXTRA) return false;   // more entries than windows
            p = end + 1;
        }
    }
    memcpy(cfg->extra, got, sizeof got);
    return true;
}

void flap_format_curfew_window(const flap_cfg_t *cfg, int n, char *out, size_t size)
{
    uint16_t lo = cfg->fallback_lock_min, hi = cfg->fallback_unlock_min;
    out[0] = '\0';
    if (n < 0 || n > FLAP_CURFEW_EXTRA) return;
    if (n == 0 && lo == hi) return;      // the first window may be empty
    if (n > 0) {
        if (!cfg->extra[n - 1].on) return;
        lo = cfg->extra[n - 1].lock_min;
        hi = cfg->extra[n - 1].unlock_min;
    }
    snprintf(out, size, "%02u:%02u-%02u:%02u", lo / 60u, lo % 60u, hi / 60u, hi % 60u);
}

bool flap_set_curfew_window(flap_t *f, int n, const char *text)
{
    if (n < 0 || n > FLAP_CURFEW_EXTRA) return false;
    // the text of one window is that of a list of windows with one entry
    flap_cfg_t probe;
    memset(&probe, 0, sizeof probe);
    uint16_t lo = 0, hi = 0;
    bool on = text[0] != '\0';
    if (on) {
        char a[6], b[6];
        if (strlen(text) != 11 || text[5] != '-') return false;
        memcpy(a, text, 5);
        a[5] = '\0';
        memcpy(b, text + 6, 5);
        b[5] = '\0';
        if (!flap_parse_hhmm(a, &lo) || !flap_parse_hhmm(b, &hi)) return false;
    }
    if (n == 0) {
        // empty: no first window, only for a flap using records, which has the others
        if (!on && !f->st.records.key.valid) return false;
        flap_set_curfew_times(f, lo, hi);
        return true;
    }
    f->cfg.extra[n - 1].lock_min = lo;
    f->cfg.extra[n - 1].unlock_min = hi;
    f->cfg.extra[n - 1].on = on;
    f->cfg_dirty = true;
    f->curfew_retry_ms = 0;    // the hub curfew follows at once
    flog(f, "CURFEW window %d: %s", n + 1, on ? text : "not used");
    publish(f, FLAP_PUB_ALL, 0);
    return true;
}

bool flap_set_curfew_extra(flap_t *f, const char *spec)
{
    if (!flap_parse_curfew_extra(spec, &f->cfg)) return false;
    f->cfg_dirty = true;
    f->curfew_retry_ms = 0;    // the hub curfew follows at once
    char text[48];
    flap_format_curfew_extra(&f->cfg, text, sizeof text);
    flog(f, "CURFEW more windows: %s", text[0] ? text : "none");
    publish(f, FLAP_PUB_ALL, 0);
    return true;
}

bool flap_in_curfew(const flap_t *f, flap_time_t t)
{
    // a flap using records has no curfew but that of the hub
    if (f->st.records.key.valid && !f->st.hub_curfew) return false;
    if (f->st.flap_curfew != FLAP_CURFEW_UNKNOWN) return f->st.flap_curfew == FLAP_CURFEW_LOCKED;
    if (!t.valid) return false;
    uint16_t lo, hi, now = (uint16_t)(t.hour * 60 + t.min);
    flap_curfew_window(f, &lo, &hi);
    return in_window(lo, hi, now) || (f->st.records.key.valid && in_extra_windows(f, now));
}

// ---- init and session key ----

bool flap_state_size_ok(size_t size)
{
    // the state only grows at its end: one size per earlier layout
    return size == sizeof(flap_state_t) || size == offsetof(flap_state_t, hub_curfew) ||
           size == offsetof(flap_state_t, records) || size == offsetof(flap_state_t, chip_key);
}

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
    f->curfew_sent = f->curfew_applied = -1;    // applied again after a restart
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

// The 0x17 dialect carries the record bytes already in the clear (ChaCha20 is removed before
// they arrive here): use the zero key of session 0x1400 so the existing record decoders can
// read them, and keep a matching zero chip key so chip bytes are used as they are.
static void seed_plain_records(flap_t *f)
{
    static const uint8_t hdr[2] = { 0x14, 0x00 };
    bool changed = false;
    rec_key_t *key = &f->st.records.key;
    bool key_zero = true;
    for (int i = 0; i < REC_KEY_LEN; i++) if (key->k[i]) key_zero = false;
    if (!key->valid || key->hdr[0] != hdr[0] || key->hdr[1] != hdr[1] || key->raw5 || !key_zero) {
        uint16_t number = key->number;
        memset(key, 0, sizeof *key);
        key->valid = 1;
        key->hdr[0] = hdr[0];
        key->hdr[1] = hdr[1];
        key->number = number;
        changed = true;
    }
    int idx = find_session(f, hdr);
    if (idx >= 0) {
        flap_session_t *s = &f->st.sessions[idx];
        bool session_zero = true;
        for (int i = 0; i < FLAP_KEY_LEN; i++) if (s->k[i]) session_zero = false;
        if (!session_zero || s->known || s->has_chk12 || s->verified || s->hours) {
            memset(s->k, 0, sizeof s->k);
            s->known = 0;
            s->has_chk12 = false;
            s->chk12 = 0;
            s->hours = 0;
            s->verified = false;
            changed = true;
        }
        if (f->st.active != idx) {
            f->st.active = (int8_t)idx;
            changed = true;
        }
    }
    flap_chip_key_t *ck = &f->st.chip_key;
    uint32_t all = FLAP_LONG_RECORDS >= 32 ? 0xFFFFFFFFu : (1u << FLAP_LONG_RECORDS) - 1u;
    bool chip_zero = true;
    for (int pos = 0; pos < FLAP_LONG_RECORDS; pos++)
        for (int j = 0; j < FLAP_CHIP_LEN; j++)
            if (ck->key[pos][j]) chip_zero = false;
    if (memcmp(ck->hdr, hdr, 2) || ck->known != all || !chip_zero) {
        memcpy(ck->hdr, hdr, 2);
        ck->known = all;
        memset(ck->key, 0, sizeof ck->key);
        changed = true;
    }
    if (changed) f->dirty = true;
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

// Reports a command that was not sent: one already on its way keeps being followed.
static void reject_cmd(flap_t *f, const char *reason, int target)
{
    int pending = f->pending_target;
    fail_cmd(f, reason, target);
    f->pending_target = pending;
}

// ---- settings of a flap using records ----

#define NO_KEY "the flap has a new session: capture its key in listening mode"

// The value of such a flap for a lock mode, 0 if it cannot be set to it yet.
static uint8_t lock_value(int mode)
{
    switch (mode) {
    case FLAP_LOCK_UNLOCKED: return REC_UNLOCKED;
    case FLAP_LOCK_KEEP_IN:  return REC_KEEP_IN;
    case FLAP_LOCK_KEEP_OUT: return REC_KEEP_OUT;
    case FLAP_LOCK_LOCKED:   return REC_LOCKED;
    default:                 return 0;
    }
}

static int lock_of_value(uint8_t value)
{
    for (int mode = 0; mode < FLAP_LOCK_COUNT; mode++) {
        if (value && lock_value(mode) == value) return mode;
    }
    return -1;
}

bool flap_command_key_ready(const flap_t *f)
{
    const rec_key_t *key = &f->st.records.key;
    return key->valid && f->st.active >= 0 && !memcmp(f->st.sessions[f->st.active].hdr, key->hdr, 2);
}

static bool is_blank_number(const uint8_t *number)
{
    static const uint8_t none[FLAP_CHIP_LEN];
    return !memcmp(number, none, FLAP_CHIP_LEN);
}

// The entry of the chip of a pet, NULL if the flap has not shown it.
static const flap_access_t *access_of(const flap_t *f, int slot)
{
    if (slot < 1 || slot > FLAP_MAX_PETS || !(f->cfg.numbered & BIT_(slot - 1))) return NULL;
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        const flap_access_t *a = &f->st.records.chips[i];
        // the target is the chip number followed by its type
        if (a->access && !memcmp(a->target, f->cfg.numbers[slot - 1], FLAP_CHIP_LEN)) return a;
    }
    return NULL;
}

// the value of a setting for each access of a chip
static const uint8_t ACCESS_VALUES[FLAP_ACCESS_COUNT] = { REC_OUTDOOR, REC_INDOOR, REC_KEEP_OUT, REC_LOCKED };

static int access_of_value(uint8_t value)
{
    for (int access = 0; access < FLAP_ACCESS_COUNT; access++) {
        if (ACCESS_VALUES[access] == value) return access;
    }
    return -1;
}

static const char *ACCESS_NAMES[FLAP_ACCESS_COUNT] = { "Unlocked", "Indoor only", "Keep Out", "Locked" };

const char *flap_access_name(int access)
{
    return access >= 0 && access < FLAP_ACCESS_COUNT ? ACCESS_NAMES[access] : "unknown";
}

int flap_access_from_name(const char *name)
{
    for (int access = 0; access < FLAP_ACCESS_COUNT; access++) {
        if (!strcmp(name, ACCESS_NAMES[access])) return access;
    }
    return -1;
}

int flap_pet_access(const flap_t *f, int slot)
{
    const flap_access_t *a = access_of(f, slot);
    return a ? access_of_value(a->access) : -1;
}

// The flap no longer holds this chip.
static void forget_access(flap_t *f, const uint8_t *target)
{
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        flap_access_t *a = &f->st.records.chips[i];
        if (!a->access || memcmp(a->target, target, REC_TARGET_LEN)) continue;
        int slot = slot_of_number(f, target);
        memset(a, 0, sizeof *a);
        f->dirty = true;
        if (slot) publish(f, FLAP_PUB_PET, slot);
        return;
    }
}

// Remembers the place and the access of the chip of a setting, or that the flap lost the chip.
static void note_access(flap_t *f, const rec_setting_t *s)
{
    if (!memcmp(s->target, REC_FLAP, REC_TARGET_LEN)) return;
    if (s->value == REC_DELETED) {
        forget_access(f, s->target);
        return;
    }
    if (access_of_value(s->value) < 0) return;
    flap_access_t *entry = NULL;
    for (int i = 0; i < FLAP_MAX_PETS; i++) {    // the entry of the chip, else a free one
        flap_access_t *a = &f->st.records.chips[i];
        if (a->access && !memcmp(a->target, s->target, REC_TARGET_LEN)) {
            entry = a;
            break;
        }
        if (!entry && !a->access) entry = a;
    }
    if (!entry) return;
    memcpy(entry->target, s->target, REC_TARGET_LEN);
    entry->place = s->place;
    entry->access = s->value;
    f->dirty = true;
    int slot = slot_of_number(f, s->target);
    if (slot) publish(f, FLAP_PUB_PET, slot);
}

// The name of the access a setting of that value gives.
static const char *access_name(uint8_t value)
{
    return value == REC_DELETED ? "removed" : flap_access_name(access_of_value(value));
}

// Reports an access request which failed or cannot be sent.
static void report_pet_failure(flap_t *f, int slot, uint8_t access, const char *reason)
{
    char pet[FLAP_NAME_LEN], target[FLAP_NAME_LEN + 16];
    flap_pet_name(f, slot, pet, sizeof pet);
    snprintf(target, sizeof target, "%s %s", pet, access_name(access));
    snprintf(f->cmd_status, sizeof f->cmd_status, "failed: %s", reason);
    flog(f, "ACCESS COMMAND FAILED (%s): %s", target, reason);
    if (f->ops.command_failed) f->ops.command_failed(f->ops.ctx, target, reason);
    publish(f, FLAP_PUB_LOCK, 0);
    publish(f, FLAP_PUB_PET, slot);     // shows the access it still has
}

static void fail_pet(flap_t *f, const char *reason)
{
    int slot = f->pending_pet;
    f->pending_pet = 0;
    report_pet_failure(f, slot, f->pending_access, reason);
}

// ---- reading the memory of a flap using records ----

// Acknowledges the record last received, once the radio is free.
static void list_send_ack(flap_t *f)
{
    if (!f->list.ack_due || !f->utc || !flap_command_key_ready(f)) return;
    uint8_t frame[REC_ACK_LEN];
    rec_build_ack(&f->st.records.key, f->list.ack, f->utc, frame);
    if (f->ops.send_record && f->ops.send_record(f->ops.ctx, frame, sizeof frame, true)) f->list.ack_due = false;
}

// Starts a reading. Returns why it cannot, or NULL.
static const char *list_start(flap_t *f, int64_t now_ms)
{
    if (!flap_command_key_ready(f)) return "no command key for the session of the flap";
    if (!f->utc) return "the clock is not synchronised";
    if (f->pending_target >= 0 || f->pending_pet) return "another command is waiting";
    rec_key_t *key = &f->st.records.key;
    uint16_t number = (uint16_t)(key->number + 1);
    uint8_t frame[REC_REQUEST_LEN];
    rec_build_list_request(key, number, f->utc, frame);
    if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, true)) {
        return "another command is waiting";
    }
    key->number = number;
    f->dirty = true;
    f->list.wanted = false;
    f->list.step = 1;
    f->list.request = number;
    f->list.ack_due = f->list.last = false;
    f->list.chips = 0;
    f->list.deadline_ms = now_ms + FLAP_LIST_STEP_MS;
    snprintf(f->list.status, sizeof f->list.status, "reading");
    flog(f, "CHIPS: reading the memory of the flap");
    return NULL;
}

// A command of the user takes the radio: the reading starts again afterwards.
static void list_interrupt(flap_t *f, int64_t now_ms)
{
    if (!f->list.step) return;
    f->list.step = 0;
    f->list.ack_due = false;
    f->list.wanted = true;
    f->list.next_ms = now_ms + FLAP_LIST_STEP_MS;
    snprintf(f->list.status, sizeof f->list.status, "interrupted by a command, to be read again");
}

static bool own_curfew_active(const flap_own_job_t *j);   // defined below with the own-curfew jobs

static void list_tick(flap_t *f, flap_time_t t, int64_t now_ms)
{
    if (!f->list.step) {
        if (!f->list.wanted || now_ms < f->list.next_ms) return;
        // a curfew ask, an own-curfew job, a curfew command or its read-back is in flight: the
        // reading would block the read-back (flap_request_state refuses while list.step is set),
        // so it starts again once they are done
        if ((f->curfew_ask.wanted && !f->curfew_ask.missed) || f->curfew_clear.pending ||
            f->probe.pending || own_curfew_active(&f->own_curfew)) return;
        // silently tried again while it cannot start, e.g. in listening mode
        if (list_start(f, now_ms)) f->list.next_ms = now_ms + FLAP_LIST_STEP_MS;
        return;
    }
    list_send_ack(f);
    bool done = f->list.last && !f->list.ack_due;
    if (!done && now_ms < f->list.deadline_ms) return;
    if (f->list.step == 2) {        // the last place, or the flap has nothing more to say
        unsigned chips = 0;
        for (uint32_t bits = f->list.chips; bits; bits &= bits - 1) chips++;
        char at[16] = "";
        if (t.valid) snprintf(at, sizeof at, " at %02u:%02u", t.hour % 100u, t.min % 100u);
        snprintf(f->list.status, sizeof f->list.status, "%u chips read%s", chips, at);
        f->list.tries = 0;
    } else {
        snprintf(f->list.status, sizeof f->list.status, "failed: no answer from the flap");
        if (++f->list.tries < FLAP_LIST_TRIES) {
            f->list.wanted = true;
            f->list.next_ms = now_ms + FLAP_LIST_RETRY_MS;
        }
    }
    f->list.step = 0;
    f->list.ack_due = false;
    flog(f, "CHIPS: %s", f->list.status);
}

// Adds a chip of the flap that no pet has, under the default name of a free slot, unless it
// is that of a forgotten pet.
static void add_chip_pet(flap_t *f, const uint8_t number[FLAP_CHIP_LEN], unsigned place)
{
    if (ignored_index(&f->cfg, number) >= 0) {
        flog(f, "CHIPS: place %u holds an ignored chip", place);
        return;
    }
    // a number which cannot be written in the configuration would not survive a restart
    char text[FLAP_CHIP_TEXT];
    uint8_t back[FLAP_CHIP_LEN];
    flap_format_chip(number, text);
    if (!parse_chip(text, strlen(text), back) || memcmp(back, number, FLAP_CHIP_LEN)) {
        flog(f, "CHIPS: place %u holds a number which cannot be stored", place);
        return;
    }
    for (int slot = 1; slot <= FLAP_MAX_PETS; slot++) {
        if (flap_pet_known(f, slot)) continue;
        set_number(f, slot, number);
        flog(f, "CHIPS: new chip at place %u added as Pet %d", place, slot);
        return;
    }
    flog(f, "CHIPS: no free pet for the chip at place %u", place);
}

// What a place of the memory holds: a chip and its access, or nothing.
static void list_place(flap_t *f, const rec_setting_t *s)
{
    if (!s->place || s->place > REC_PLACES) return;
    // whatever the place held before has left it
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        flap_access_t *a = &f->st.records.chips[i];
        if (!a->access || a->place != s->place || !memcmp(a->target, s->target, REC_TARGET_LEN)) continue;
        int slot = slot_of_number(f, a->target);
        memset(a, 0, sizeof *a);
        f->dirty = true;
        if (slot) publish(f, FLAP_PUB_PET, slot);
    }
    if (!memcmp(s->target, REC_FLAP, REC_TARGET_LEN)) return;      // an empty place
    uint8_t type = s->target[REC_TARGET_LEN - 1];
    if ((type != 1 && type != 3) || access_of_value(s->value) < 0 || is_blank_number(s->target)) {
        flog(f, "CHIPS: place %u is not understood", s->place);
        return;
    }
    f->list.chips |= BIT_(s->place - 1);
    if (!slot_of_number(f, s->target)) add_chip_pet(f, s->target, s->place);
    note_access(f, s);
    int slot = slot_of_number(f, s->target);
    if (!slot) return;
    char pet[FLAP_NAME_LEN];
    flap_pet_name(f, slot, pet, sizeof pet);
    flog(f, "CHIPS: place %u: %s, %s", s->place, pet, access_name(s->value));
}

// Whether a report of this length holds one record of the memory: alone, or followed by
// those of passages made meanwhile. The reports of a change of setting have other lengths.
static bool is_list_length(size_t n)
{
    return n >= REC_LIST_LEN && (n - REC_LIST_LEN) % LONG_RECORD == 0;
}

// Keeps the time the flap wrote in a report, with the time the hub heard it.
static void note_record_clock(flap_t *f, const rec_setting_t *s, flap_time_t t)
{
    if (!s->time || !t.valid) return;
    f->record_clock.flap_utc = s->time;
    f->record_clock.heard_utc = t.utc;
}

// True if the report belongs to the reading.
static bool list_report(flap_t *f, const uint8_t *b, size_t n, int64_t now_ms, flap_time_t t)
{
    if (!f->list.step) return false;
    const rec_key_t *key = &f->st.records.key;
    rec_setting_t s;
    uint16_t record;
    if (rec_read_answer(key, b, n, f->list.request, &record)) {
        f->list.step = 2;       // place 0, the flap itself, only needs to be acknowledged
    } else if (f->list.step == 2 && is_list_length(n) && rec_read_report(key, b, n, &s) && !s.end) {
        record = s.number;
        note_record_clock(f, &s, t);
        list_place(f, &s);
        if (s.place >= REC_PLACES) f->list.last = true;
        // the key does not reach the records which follow
        if (n > REC_LIST_LEN) flog(f, "CHIPS: a passage sent with place %u cannot be read", s.place);
    } else {
        return false;
    }
    f->list.ack = record;
    f->list.ack_due = true;
    f->list.deadline_ms = now_ms + FLAP_LIST_STEP_MS;
    list_send_ack(f);
    return true;
}

void flap_connected(flap_t *f, int64_t now_ms)
{
    if (!f->st.records.key.valid) return;    // another kind of flap
    // ask for the curfew the flap keeps, so a schedule stored before the hub was (re)flashed is
    // replaced; the reading below waits for the first of these asks (curfew_ask_tick)
    if (!f->curfew_ask.heard && !f->curfew_ask.sent) {
        f->curfew_ask.wanted = true;
        f->curfew_ask.next_ms = now_ms;
    }
    if (f->list.step) return;
    f->list.wanted = true;
    f->list.tries = 0;
    f->list.next_ms = now_ms + FLAP_LIST_WAIT_MS;
}

void flap_refuse_chips(flap_t *f, const char *reason)
{
    snprintf(f->list.status, sizeof f->list.status, "failed: %s", reason);
    flog(f, "CHIPS: %s", f->list.status);
}

void flap_read_chips(flap_t *f, int64_t now_ms)
{
    if (f->list.step) return;       // already reading
    f->list.tries = 0;
    const char *why = list_start(f, now_ms);
    if (why) flap_refuse_chips(f, why);
}

// Sends a setting with the key of the session. Returns why it cannot, or NULL.
static const char *send_setting(flap_t *f, rec_setting_t *s, int64_t now_ms)
{
    if (!flap_command_key_ready(f)) return NO_KEY;
    if (!f->utc) return "the clock is not synchronised";
    if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending) return "another command is waiting";
    rec_key_t *key = &f->st.records.key;
    s->number = (uint16_t)(key->number + 1);
    uint8_t frame[REC_SETTING_LEN];
    rec_build(key, s, f->utc, frame);
    if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, false)) {
        return "another command is waiting";
    }
    list_interrupt(f, now_ms);
    key->number = s->number;
    f->dirty = true;
    return NULL;
}

void flap_refuse_time(flap_t *f, const char *reason)
{
    snprintf(f->time_set.status, sizeof f->time_set.status, "failed: %s", reason);
    flog(f, "TIME: %s", f->time_set.status);
}

// Asks the flap for a state. Returns why it cannot, or NULL.
static const char *send_state_request(flap_t *f, uint8_t type, int64_t now_ms)
{
    rec_key_t *key = &f->st.records.key;
    if (!flap_command_key_ready(f)) return NO_KEY;
    if (!f->utc) return "the clock is not synchronised";
    if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending || f->list.step || f->probe.pending)
        return "another command is waiting";
    uint16_t number = (uint16_t)(key->number + 1);
    uint8_t frame[REC_REQUEST_LEN];
    rec_build_state_request(key, number, f->utc, type, frame);
    if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, true)) {
        return "another command is waiting";
    }
    key->number = number;
    f->dirty = true;
    f->probe.pending = true;
    f->probe.type = type;
    f->probe.number = number;
    f->probe.acked = 0;
    f->probe.deadline_ms = now_ms + 60000;
    flog(f, "STATE: request %02x number %u sent", type, number);
    return NULL;
}

void flap_request_state(flap_t *f, uint8_t type, int64_t now_ms)
{
    const char *why = send_state_request(f, type, now_ms);
    if (why) flog(f, "STATE: not sent, %s", why);
}

// The plain bytes of a report of the session as far as the key goes, then the rest as received:
// what to log of a frame which is not understood. False if it is not a report of the session.
static bool describe_report(const flap_t *f, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN], char *text,
                            size_t size)
{
    size_t known = rec_plain(&f->st.records.key, b, n, p);
    if (!known) return false;
    // a record of the flap: its length at byte 6, its type at byte 7 (00 = an acknowledgement)
    size_t at = (size_t)snprintf(text, size, "%u bytes, record of %u, type %02x:", (unsigned)n, (unsigned)p[6], p[7]);
    for (size_t i = 4; i < n && at + 4 < size; i++) {
        // the key stops at REC_KEY_LEN: the rest is as received
        at += (size_t)snprintf(text + at, size - at, "%s%02x", i == REC_KEY_LEN ? " | " : i == 4 ? " " : "",
                               i < known ? p[i] : b[i]);
    }
    return true;
}

// The curfew a report of the flap stores itself (the record REC_CURFEW), decoded from the full
// plaintext frame of the active path: logged, with its four windows in UTC and their state (03
// keep-in, 06 not in use), and stored in st.curfew — the times the flap keeps itself, which the
// status JSON and the MQTT curfew topic already show — so curfew.flap stops being null on a flap
// using records. Read-only towards the flap: nothing is sent. True if it heard a curfew record.
static bool hear_curfew_record(flap_t *f, const uint8_t *b, size_t n)
{
    rec_curfew_t c;
    if (!rec_read_curfew_report(b, n, &c)) return false;
    // a curfew report was decoded: answer the connect ask (fix 1) and flag it for an own-curfew
    // job to confirm (fix 3). Both are set before the "same" early return below, so a save of
    // unchanged times still finishes.
    f->curfew_ask.heard = true;
    f->own_curfew.report_heard = true;
    char text[144];
    size_t used = 0;
    used += (size_t)snprintf(text, sizeof text, "record %u: ", (unsigned)c.number);
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const rec_curfew_entry_t *e = &c.entries[i];
        uint8_t sh, sm, eh, em;
        rec_unpack_curfew_time(e->start, &sh, &sm);
        rec_unpack_curfew_time(e->end, &eh, &em);
        char start[8], end[8];
        if (sh < 24 && sm < 60) snprintf(start, sizeof start, "%02u:%02u", (unsigned)sh, (unsigned)sm);
        else snprintf(start, sizeof start, "??:??");
        if (eh < 24 && em < 60) snprintf(end, sizeof end, "%02u:%02u", (unsigned)eh, (unsigned)em);
        else snprintf(end, sizeof end, "??:??");
        const char *name = e->state == REC_KEEP_IN ? "keep-in" : e->state == REC_UNLOCKED ? "unlocked" : NULL;
        if (name) {
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%d %s-%s %s",
                                     i ? "; " : "", i, start, end, name);
        } else {
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%d %s-%s %02x",
                                     i ? "; " : "", i, start, end, e->state);
        }
    }
    flog(f, "CURFEW: %s", text);
    // Store it for a flap using records: flap_curfew_window ignores st.curfew while the command
    // key is valid (the hub curfew applies there), so this cannot change what the flap enforces;
    // a flap on the legacy path fills st.curfew from register 519 itself.
    if (!f->st.records.key.valid) return true;
    // the window in force: the first keep-in one with usable times, else the first usable entry,
    // so the status shows the window the flap keeps even when that window is switched off
    const rec_curfew_entry_t *w = NULL;
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        if (c.entries[i].valid && c.entries[i].state == REC_KEEP_IN) { w = &c.entries[i]; break; }
    }
    for (int i = 0; i < REC_CURFEW_ENTRIES && !w; i++) {
        if (c.entries[i].valid) { w = &c.entries[i]; break; }
    }
    // what the record says, in the shapes the rest of the code uses: per entry its times and the
    // state codes the MQTT topic already knows (1 off, 2 on; a records keep-in window is on,
    // "not in use" is off, any other state passes through as it stands), and the window in force
    uint8_t st_code[REC_CURFEW_ENTRIES];
    uint16_t win_lock[REC_CURFEW_ENTRIES], win_unlock[REC_CURFEW_ENTRIES];
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const rec_curfew_entry_t *e = &c.entries[i];
        uint8_t sh = 0, sm = 0, eh = 0, em = 0;
        st_code[i] = e->state == REC_KEEP_IN ? 2 : e->state == REC_UNLOCKED ? 1 : e->state;
        win_lock[i] = win_unlock[i] = 0;
        if (!e->valid) continue;
        rec_unpack_curfew_time(e->start, &sh, &sm);
        rec_unpack_curfew_time(e->end, &eh, &em);
        if (sh < 24 && sm < 60) win_lock[i] = (uint16_t)(sh * 60 + sm);
        if (eh < 24 && em < 60) win_unlock[i] = (uint16_t)(eh * 60 + em);
    }
    uint8_t code = 0;
    uint16_t lock = 0, unlock = 0;
    if (w) {
        uint8_t sh, sm, eh, em;
        rec_unpack_curfew_time(w->start, &sh, &sm);
        rec_unpack_curfew_time(w->end, &eh, &em);
        code = w->state == REC_KEEP_IN ? 2 : w->state == REC_UNLOCKED ? 1 : w->state;
        lock = (uint16_t)(sh * 60 + sm);
        unlock = (uint16_t)(eh * 60 + em);
    }
    // compare against what is stored first, so a retransmit of the same schedule changes nothing:
    // the window in force AND all four windows must match, or one changed window is enough to
    // store and publish the report (a single matching window used to count as a retransmit)
    bool same = f->st.curfew.valid == (w != NULL) &&
        (!w || (f->st.curfew.state_code == code && f->st.curfew.lock_min == lock &&
               f->st.curfew.unlock_min == unlock));
    for (int i = 0; i < REC_CURFEW_ENTRIES && same; i++)
        same = f->curfew_windows[i].valid == c.entries[i].valid &&
            f->curfew_windows[i].state_code == st_code[i] &&
            f->curfew_windows[i].lock_min == win_lock[i] &&
            f->curfew_windows[i].unlock_min == win_unlock[i];
    if (same) return true;    // a retransmit of what is stored
    // store all four windows, as the flap keeps them, for the status JSON (curfew.flap_windows)
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        f->curfew_windows[i].valid = c.entries[i].valid;
        f->curfew_windows[i].state_code = st_code[i];
        f->curfew_windows[i].lock_min = win_lock[i];
        f->curfew_windows[i].unlock_min = win_unlock[i];
    }
    f->st.curfew.valid = w != NULL;
    f->st.curfew.state_code = code;
    f->st.curfew.lock_min = lock;
    f->st.curfew.unlock_min = unlock;
    f->dirty = true;
    publish(f, FLAP_PUB_ALL, 0);
    return true;
}

// Logs a report heard while a state was asked for, and acknowledges its record. True if the
// report gave the curfew of a curfew state request: the record stream walker then leaves that
// record alone, so the curfew is heard once per frame and not twice.
static bool probe_report(flap_t *f, const uint8_t *b, size_t n, int64_t now_ms)
{
    uint8_t p[REC_KEY_LEN] = { 0 };
    char text[160];
    bool heard = false;
    if (!describe_report(f, b, n, p, text, sizeof text)) return false;
    flog(f, "STATE: %s", text);
    if (f->probe.type == REC_CURFEW) {
        // the answer to a curfew state request acknowledges its first record, so the early
        // return below never looks at the record holding the curfew: decode and store it from
        // the full frame here first. On failure nothing changes and the ACK logic below runs
        // as before.
        heard = hear_curfew_record(f, b, n);
    }
    uint16_t record = (uint16_t)(p[10] << 8 | p[9]);
    if (p[7] == 0 || record == f->probe.acked || !f->utc) return heard;     // an acknowledgement needs none
    uint8_t frame[REC_ACK_LEN];
    rec_build_ack_of(&f->st.records.key, record, f->utc, p[7], frame);
    if (f->ops.send_record && f->ops.send_record(f->ops.ctx, frame, sizeof frame, true)) f->probe.acked = record;
    (void)now_ms;
    return heard;
}

void flap_set_time(flap_t *f, int64_t now_ms, int offset_min)
{
    const char *why = NULL;
    rec_key_t *key = &f->st.records.key;
    uint8_t frame[REC_TIME_LEN];
    if (!flap_command_key_ready(f)) why = NO_KEY;
    else if (!f->utc) why = "the clock is not synchronised";
    else if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending) why = "another command is waiting";
    if (!why) {
        rec_build_time(key, (uint16_t)(key->number + 1), f->utc + offset_min * 60, frame);
        if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, false)) {
            why = "another command is waiting";
        }
    }
    if (why) {
        flap_refuse_time(f, why);
        return;
    }
    list_interrupt(f, now_ms);
    key->number++;
    f->dirty = true;
    f->time_set.pending = true;
    f->time_set.number = key->number;
    f->time_set.deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    snprintf(f->time_set.status, sizeof f->time_set.status, "sent, waiting for the flap");
    flog(f, "TIME: command %u sent%s", (unsigned)key->number, offset_min ? " with an offset" : "");
}

// The acknowledgement of the time command in flight. True if the report is that.
static bool hear_time_ack(flap_t *f, const uint8_t *b, size_t n)
{
    if (!f->time_set.pending || !rec_read_ack_of(&f->st.records.key, b, n, f->time_set.number, REC_TIME)) {
        return false;
    }
    f->time_set.pending = false;
    unsigned day = (unsigned)(f->utc % 86400);
    snprintf(f->time_set.status, sizeof f->time_set.status, "acknowledged at %02u:%02u:%02u UTC", day / 3600,
             day / 60 % 60, day % 60);
    flog(f, "TIME: the flap acknowledged the command");
    return true;
}

void flap_refuse_curfew_clear(flap_t *f, const char *reason)
{
    flog(f, "CURFEW: not cleared, %s", reason);
}

void flap_refuse_curfew_write(flap_t *f, const char *reason)
{
    flog(f, "CURFEW WRITE: not written, %s", reason);
}

void flap_clear_curfew_memory(flap_t *f, int64_t now_ms)
{
    rec_key_t *key = &f->st.records.key;
    const char *why = NULL;
    if (!flap_command_key_ready(f)) why = NO_KEY;
    else if (!f->utc) why = "the clock is not synchronised";
    else if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending ||
             f->probe.pending || f->curfew_clear.pending) {
        why = "another command is waiting";
    }
    if (why) {
        flap_refuse_curfew_clear(f, why);
        return;
    }
    uint16_t number = (uint16_t)(key->number + 1);
    uint8_t frame[REC_CURFEW_LEN];
    rec_build_curfew_clear(key, number, f->utc, frame);
    if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, false)) {
        flap_refuse_curfew_clear(f, "another command is waiting");
        return;
    }
    list_interrupt(f, now_ms);
    key->number = number;
    f->dirty = true;
    f->curfew_clear.pending = true;
    f->curfew_clear.number = number;
    f->curfew_clear.deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    f->curfew_clear.readback = true;
    flog(f, "CURFEW: clearing command %u sent", (unsigned)number);
}

// Writes a real curfew into a flap using records, like flap_clear_curfew_memory but with the
// actual windows (rec_build_curfew). The flap answers a 0x12 write with a type-0x01 record, not
// the 0x12 echo hear_curfew_clear waits for, so the curfew_clear deadline is what ends it —
// confirm a write by reading the curfew back (state=12), not by this log.
void flap_write_curfew_memory(flap_t *f, const rec_curfew_win_t wins[REC_CURFEW_ENTRIES], int64_t now_ms)
{
    rec_key_t *key = &f->st.records.key;
    const char *why = NULL;
    if (!flap_command_key_ready(f)) why = NO_KEY;
    else if (!f->utc) why = "the clock is not synchronised";
    else if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending ||
             f->probe.pending || f->curfew_clear.pending) {
        why = "another command is waiting";
    }
    if (why) {
        flog(f, "CURFEW WRITE: not written, %s", why);
        return;
    }
    uint16_t number = (uint16_t)(key->number + 1);
    uint8_t frame[REC_CURFEW_LEN];
    rec_build_curfew(key, number, f->utc, wins, frame);
    if (!f->ops.send_record || !f->ops.send_record(f->ops.ctx, frame, sizeof frame, false)) {
        flog(f, "CURFEW WRITE: not written, another command is waiting");
        return;
    }
    list_interrupt(f, now_ms);
    key->number = number;
    f->dirty = true;
    f->curfew_clear.pending = true;
    f->curfew_clear.number = number;
    f->curfew_clear.deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    f->curfew_clear.readback = true;
    flog(f, "CURFEW WRITE: command %u sent", (unsigned)number);
}

// The flap's direct echo of the curfew-clearing command: a record of its own, not wrapped in an
// acknowledgement, since the flap always has some curfew to echo back whatever it writes. True
// if this was it, after acknowledging its record so the flap moves on.
static bool hear_curfew_clear(flap_t *f, const uint8_t *b, size_t n)
{
    rec_key_t *key = &f->st.records.key;
    if (!f->curfew_clear.pending || rec_report_type(key, b, n) != REC_CURFEW) return false;
    uint8_t p[REC_KEY_LEN];
    rec_plain(key, b, n, p);
    f->curfew_clear.pending = false;
    flog(f, "CURFEW: cleared, the flap echoed it");
    if (f->utc) {
        uint16_t record = (uint16_t)(p[10] << 8 | p[9]);
        uint8_t frame[REC_ACK_LEN];
        rec_build_ack_of(key, record, f->utc, REC_CURFEW, frame);
        if (f->ops.send_record) f->ops.send_record(f->ops.ctx, frame, sizeof frame, true);
    }
    return true;
}

// Sends a lock mode to a flap using records. Returns why it cannot, or NULL.
static const char *send_lock_setting(flap_t *f, int mode, int64_t now_ms)
{
    rec_setting_t s = { .value = lock_value(mode), .end = REC_FLAP_END };
    memcpy(s.target, REC_FLAP, REC_TARGET_LEN);
    const char *why = send_setting(f, &s, now_ms);
    if (why) return why;
    f->pending_target = mode;
    f->pending_deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    snprintf(f->cmd_status, sizeof f->cmd_status, "sending %s", flap_lock_name(mode));
    publish(f, FLAP_PUB_LOCK, 0);
    return NULL;
}

bool flap_curfew_enabled(const flap_t *f)
{
    return f->st.records.key.valid ? f->st.hub_curfew != 0 : f->st.lock_mode == FLAP_LOCK_CURFEW;
}

int flap_reported_lock(const flap_t *f)
{
    return f->st.records.key.valid && f->st.hub_curfew ? FLAP_LOCK_CURFEW : f->st.lock_mode;
}

static void set_hub_curfew(flap_t *f, bool on)
{
    if (f->st.hub_curfew == on) return;
    f->st.hub_curfew = on;
    f->curfew_sent = f->curfew_applied = -1;
    f->curfew_retry_ms = 0;
    f->dirty = true;
    flog(f, "CURFEW %s", on ? "on: applied by the hub" : "off");
    publish(f, FLAP_PUB_ALL, 0);
}

// ---- own-curfew jobs ----
// A Save or a Turn off of the flap's own curfew is a job (flap_own_job_t): the flap answers a
// 0x12 write with a record, not an echo, so the job is only done when a curfew report read back
// after the write matches it. Driven by own_curfew_tick from flap_tick; the bridge publishes the
// status text to curfew/own/status.

static bool own_curfew_active(const flap_own_job_t *j)
{
    return j->kind != FLAP_OWN_JOB_NONE &&
        (j->state == FLAP_OWN_JOB_WAIT || j->state == FLAP_OWN_JOB_SENT || j->state == FLAP_OWN_JOB_CHECK);
}

// Gives up on the job, with the reason for the user.
static void own_job_fail(flap_t *f, const char *reason)
{
    flap_own_job_t *j = &f->own_curfew;
    j->state = FLAP_OWN_JOB_FAIL;
    j->edited = false;      // shown until the next edit, even if one was made while it ran
    snprintf(j->status, sizeof j->status, "failed: %.220s", reason);
    flog(f, "CURFEW: %s", j->status);
}

// The job is done: a report read back after the write matches it.
static void own_job_ok(flap_t *f, flap_time_t t, int64_t now_ms)
{
    flap_own_job_t *j = &f->own_curfew;
    j->state = FLAP_OWN_JOB_OK;
    char at[16] = "";
    if (t.valid) snprintf(at, sizeof at, " %02u:%02u", t.hour % 100u, t.min % 100u);
    snprintf(j->status, sizeof j->status, "%s%s",
             j->kind == FLAP_OWN_JOB_WRITE ? "saved" : "turned off", at);
    flog(f, "CURFEW: %s", j->status);
    // one curfew at a time: a write which succeeded retires a hub-applied curfew, and the flap
    // may be in Keep In because of it: Unlocked is then sent until the flap confirms it
    if (j->kind == FLAP_OWN_JOB_WRITE && f->st.hub_curfew) {
        set_hub_curfew(f, false);
        memset(&f->hub_unlock, 0, sizeof f->hub_unlock);
        f->hub_unlock.pending = true;
        f->hub_unlock.next_ms = now_ms;
    }
}

// Sends the Unlocked owed after a hub curfew, until the flap confirms it (settle_hub_unlock) or
// the user chooses another mode. Apart from the jobs: a new one must not make it forgotten.
static void hub_unlock_tick(flap_t *f, int64_t now_ms)
{
    if (!f->hub_unlock.pending || f->pending_target >= 0 || now_ms < f->hub_unlock.next_ms) return;
    if (send_lock_setting(f, FLAP_LOCK_UNLOCKED, now_ms)) {
        f->hub_unlock.next_ms = now_ms + FLAP_OWN_RETRY_MS;      // the radio is busy
        return;
    }
    f->hub_unlock.sent = true;
    bool fast = f->hub_unlock.tries < FLAP_UNLOCK_FAST_TRIES;
    if (fast) f->hub_unlock.tries++;
    f->hub_unlock.next_ms = now_ms + (fast ? FLAP_CURFEW_RETRY_MS : FLAP_UNLOCK_SLOW_MS);
    flog(f, "CURFEW: the hub curfew ended, unlocking the flap");
}

// Whether the curfew the flap now keeps (curfew_windows, from the last report) matches the job:
// an on-window compares its state and times, an off-window only that it is off.
static bool own_curfew_matches(const flap_t *f, const flap_own_job_t *j)
{
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
        const flap_curfew_win_t *w = &f->curfew_windows[i];
        const rec_curfew_win_t *want = &j->wins[i];
        bool flap_off = !w->valid || w->state_code == 1;
        if (!want->on) {
            if (!flap_off) return false;
        } else {
            if (flap_off || w->state_code != 2) return false;
            if (w->lock_min != (uint16_t)(want->start_hour * 60u + want->start_min) ||
                w->unlock_min != (uint16_t)(want->end_hour * 60u + want->end_min)) return false;
        }
    }
    return true;
}

// After the flap connects: ask for the curfew it keeps until it tells, so a schedule stored before
// the hub was (re)flashed is replaced. A flap can leave a restarted hub unanswered for minutes, so
// one ask is not enough. The chip read of the connection only waits for the first one.
static void curfew_ask_tick(flap_t *f, int64_t now_ms)
{
    if (!f->curfew_ask.wanted) return;
    if (f->curfew_ask.heard) { f->curfew_ask.wanted = f->curfew_ask.sent = false; return; }
    if (f->curfew_ask.sent) {
        if (f->probe.pending && f->probe.type == REC_CURFEW) return;   // the answer is awaited
        f->curfew_ask.sent = false;     // the probe is over with no report: ask again later
        f->curfew_ask.missed = true;
        f->curfew_ask.next_ms = now_ms + FLAP_ASK_RETRY_MS;
        return;
    }
    if (now_ms < f->curfew_ask.next_ms) return;
    // silently tried again while it cannot be sent, e.g. in listening mode; a job reads the
    // curfew back itself
    if (own_curfew_active(&f->own_curfew) || f->curfew_clear.pending ||
        send_state_request(f, REC_CURFEW, now_ms)) {
        f->curfew_ask.next_ms = now_ms + FLAP_OWN_RETRY_MS;
        return;
    }
    f->curfew_ask.sent = true;
}

// Drives the own-curfew job (fix 3): send it when the radio is free, read the curfew back, and
// confirm it from a report heard after the write; resend once, then fail.
static void own_curfew_tick(flap_t *f, flap_time_t t, int64_t now_ms)
{
    flap_own_job_t *j = &f->own_curfew;
    if (j->kind == FLAP_OWN_JOB_NONE) return;
    if (!own_curfew_active(j)) return;   // OK / FAIL: nothing more until it is replaced
    if (now_ms >= j->expiry_ms) { own_job_fail(f, "timed out: no answer from the flap"); return; }

    if (j->state == FLAP_OWN_JOB_WAIT) {
        if (!flap_command_key_ready(f)) { own_job_fail(f, "no command key"); return; }
        if (!f->utc) { j->next_ms = now_ms + FLAP_OWN_RETRY_MS; return; }
        if (now_ms < j->next_ms) return;
        if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending ||
            f->probe.pending || f->curfew_clear.pending) {
            j->next_ms = now_ms + FLAP_OWN_RETRY_MS;   // something else is in flight: wait
            return;
        }
        if (j->kind == FLAP_OWN_JOB_CLEAR) flap_clear_curfew_memory(f, now_ms);
        else flap_write_curfew_memory(f, j->wins, now_ms);
        if (f->curfew_clear.pending) {   // sent: the functions set it only on a successful send
            j->state = FLAP_OWN_JOB_SENT;
            j->sends++;
            j->report_heard = false;
            // the time spent waiting for the radio does not count against the answer
            j->expiry_ms = now_ms + FLAP_OWN_JOB_EXPIRY_MS;
            snprintf(j->status, sizeof j->status, "saving");
        } else {
            j->next_ms = now_ms + FLAP_OWN_RETRY_MS;   // refused: try again
        }
        return;
    }

    if (j->state == FLAP_OWN_JOB_SENT) {
        if (f->curfew_clear.pending) return;   // the command is still in flight; its deadline ends it
        // the command ended (echoed or deadline). The read-back confirms it: take it when it is
        // out, again while the radio is busy (the deadline handler may have asked already).
        if (f->probe.pending && f->probe.type == REC_CURFEW) {
            j->state = FLAP_OWN_JOB_CHECK;
            snprintf(j->status, sizeof j->status, "checking");
            return;
        }
        if (now_ms < j->next_ms) return;
        if (f->pending_target >= 0 || f->pending_pet || f->time_set.pending ||
            f->list.step || f->probe.pending) {
            j->next_ms = now_ms + FLAP_OWN_RETRY_MS;
            return;
        }
        flap_request_state(f, REC_CURFEW, now_ms);
        if (f->probe.pending && f->probe.type == REC_CURFEW) {
            j->state = FLAP_OWN_JOB_CHECK;
            snprintf(j->status, sizeof j->status, "checking");
        } else {
            j->next_ms = now_ms + FLAP_OWN_RETRY_MS;   // refused: ask again
        }
        return;
    }

    // FLAP_OWN_JOB_CHECK: a curfew report heard after the write confirms the job or differs
    if (j->report_heard) {
        if (own_curfew_matches(f, j)) { own_job_ok(f, t, now_ms); return; }
        if (j->sends >= 2) { own_job_fail(f, "the flap keeps a different curfew"); return; }
    } else if (f->probe.pending) {
        return;   // the read-back is still awaited
    }
    // a differing report, or the read-back timed out with none: resend once, then fail
    if (j->sends >= 2) { own_job_fail(f, "no answer from the flap"); return; }
    j->state = FLAP_OWN_JOB_WAIT;
    j->report_heard = false;
    j->next_ms = now_ms;
    snprintf(j->status, sizeof j->status, "saving");
}

// Starts a job, replacing any other one. False if it failed at once.
static bool own_job_start(flap_t *f, uint8_t kind, int64_t now_ms)
{
    flap_own_job_t *j = &f->own_curfew;
    j->kind = kind;
    if (++j->id == 0) j->id = 1;
    j->state = FLAP_OWN_JOB_WAIT;
    j->sends = 0;
    j->report_heard = false;
    j->edited = false;
    j->next_ms = now_ms;
    j->expiry_ms = now_ms + FLAP_OWN_JOB_EXPIRY_MS;
    snprintf(j->status, sizeof j->status, "waiting for the flap");
    if (flap_command_key_ready(f)) return true;
    own_job_fail(f, "no command key");
    return false;
}

void flap_own_curfew_save(flap_t *f, const rec_curfew_win_t wins[REC_CURFEW_ENTRIES], int64_t now_ms)
{
    if (own_job_start(f, FLAP_OWN_JOB_WRITE, now_ms)) memcpy(f->own_curfew.wins, wins, sizeof f->own_curfew.wins);
}

void flap_own_curfew_clear(flap_t *f, int64_t now_ms)
{
    if (!own_job_start(f, FLAP_OWN_JOB_CLEAR, now_ms)) return;
    for (int i = 0; i < REC_CURFEW_ENTRIES; i++)
        f->own_curfew.wins[i] = (rec_curfew_win_t){ 12, 0, 12, 1, false };   // all off: a clear confirms off
}

bool flap_own_curfew_running(const flap_t *f)
{
    return own_curfew_active(&f->own_curfew);
}

void flap_own_curfew_edited(flap_t *f)
{
    f->own_curfew.edited = true;
}

void flap_own_status_text(const flap_t *f, const char *bad, const rec_curfew_win_t *staged,
                          char *out, size_t size)
{
    const flap_own_job_t *j = &f->own_curfew;
    bool job = j->kind != FLAP_OWN_JOB_NONE;
    if (own_curfew_active(j)) {
        snprintf(out, size, "%s", j->status);
    } else if (bad) {
        snprintf(out, size, "failed: %s", bad);
    } else if (job && j->state == FLAP_OWN_JOB_FAIL && !(staged && j->edited)) {
        snprintf(out, size, "%s", j->status);
    } else if (staged) {
        char wins[4 * 16] = "";
        size_t used = 0;
        for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
            const rec_curfew_win_t *w = &staged[i];
            if (w->on) {
                used += (size_t)snprintf(wins + used, sizeof wins - used, "%s%02u:%02u-%02u:%02u",
                                         used ? ", " : "", w->start_hour % 24u, w->start_min % 60u,
                                         w->end_hour % 24u, w->end_min % 60u);
            }
        }
        snprintf(out, size, "not saved yet: %s", used ? wins : "no window");
    } else {
        snprintf(out, size, "%s", job ? j->status : "idle");
    }
}

void flap_own_curfew_refuse(flap_t *f, const char *reason, int64_t now_ms)
{
    if (f->own_curfew.kind == FLAP_OWN_JOB_NONE) f->own_curfew.kind = FLAP_OWN_JOB_WRITE;
    own_job_fail(f, reason);
    (void)now_ms;
}

void flap_request_curfew(flap_t *f, bool on, int64_t now_ms)
{
    if (!f->st.records.key.valid) {     // the flap keeps its own curfew
        flap_request_lock(f, on ? FLAP_LOCK_CURFEW : FLAP_LOCK_UNLOCKED, now_ms);
    } else if (!on) {
        set_hub_curfew(f, false);
        flap_request_lock(f, FLAP_LOCK_UNLOCKED, now_ms);
    } else if (!flap_command_key_ready(f)) {
        reject_cmd(f, NO_KEY, FLAP_LOCK_CURFEW);
    } else {
        snprintf(f->cmd_status, sizeof f->cmd_status, "curfew on");
        f->hub_unlock.pending = false;
        set_hub_curfew(f, true);        // the next tick sends the lock mode of the moment
        publish(f, FLAP_PUB_LOCK, 0);
        // one curfew at a time: the flap's own stored schedule would run alongside the hub's, so
        // clear it (a job, retried until the flap confirms) when it holds a window on
        for (int i = 0; i < REC_CURFEW_ENTRIES; i++) {
            if (f->curfew_windows[i].valid && f->curfew_windows[i].state_code != 1) {
                flap_own_curfew_clear(f, now_ms);
                break;
            }
        }
    }
}

// Keeps the flap in during the curfew times and unlocks it otherwise. Only the changes are
// sent, and again until the flap confirms them.
static void curfew_tick(flap_t *f, flap_time_t t, int64_t now_ms)
{
    if (!f->st.hub_curfew || !f->st.records.key.valid || !t.valid) return;
    uint16_t lo, hi, now = (uint16_t)(t.hour * 60 + t.min);
    flap_curfew_window(f, &lo, &hi);
    bool inside = in_window(lo, hi, now) || in_extra_windows(f, now);
    int want = inside ? FLAP_LOCK_KEEP_IN : FLAP_LOCK_UNLOCKED;
    if (want == f->curfew_applied || f->pending_target >= 0 || f->pending_pet) return;
    if (want == f->curfew_sent && f->st.lock_mode == want) {
        f->curfew_applied = want;
        return;
    }
    if (now_ms < f->curfew_retry_ms) return;
    f->curfew_retry_ms = now_ms + FLAP_CURFEW_RETRY_MS;
    const char *why = send_lock_setting(f, want, now_ms);
    if (why) {
        flog(f, "CURFEW: cannot set %s: %s", flap_lock_name(want), why);
    } else {
        f->curfew_sent = want;
        flog(f, "CURFEW: %s", flap_lock_name(want));
    }
}

// The flap has just confirmed its lock mode: the Unlocked owed after a hub curfew is done if
// that is what it confirmed.
static void settle_hub_unlock(flap_t *f)
{
    if (f->hub_unlock.sent && f->st.lock_mode == FLAP_LOCK_UNLOCKED) f->hub_unlock.pending = false;
}

// A setting reported by the flap: what it is now set to.
static void handle_setting_report(flap_t *f, const rec_setting_t *s)
{
    if (!memcmp(s->target, REC_FLAP, REC_TARGET_LEN)) {
        if (s->place) return;       // an empty place of its memory, not its lock
        int mode = lock_of_value(s->value);
        if (mode < 0) {
            flog(f, "LOCK MODE: value %02x is not known", s->value);
            return;
        }
        f->st.lock_mode = (int8_t)mode;
        f->dirty = true;
        flog(f, "LOCK MODE -> %s", flap_lock_name(mode));
        if (f->pending_target >= 0 && mode != f->pending_target) {
            char reason[80];
            snprintf(reason, sizeof reason, "flap reported %s instead of %s", flap_lock_name(mode),
                     flap_lock_name(f->pending_target));
            fail_cmd(f, reason, -1);
            return;
        }
        f->pending_target = -1;
        settle_hub_unlock(f);
        snprintf(f->cmd_status, sizeof f->cmd_status, "confirmed");
        publish(f, FLAP_PUB_LOCK, 0);
        return;
    }
    note_access(f, s);
    int slot = slot_of_number(f, s->target);
    if (!slot) return;
    char pet[FLAP_NAME_LEN];
    flap_pet_name(f, slot, pet, sizeof pet);
    flog(f, "ACCESS: %s -> %s", pet, access_name(s->value));
    if (f->pending_pet != slot) return;
    if (s->value != f->pending_access) {
        fail_pet(f, "the flap reported another access");
        return;
    }
    f->pending_pet = 0;
    snprintf(f->cmd_status, sizeof f->cmd_status, "confirmed");
    publish(f, FLAP_PUB_LOCK, 0);
}

// A setting which changes nothing is only acknowledged. It is confirmed if the hub knew
// the flap to be set so already; another answer than that is left to the timeout. True if
// the report is the acknowledgement of the command in flight.
static bool hear_bare_ack(flap_t *f, const uint8_t *b, size_t n)
{
    // the number of the key is that of the latest command sent: the one in flight
    if ((f->pending_target < 0 && !f->pending_pet) ||
        !rec_read_ack(&f->st.records.key, b, n, f->st.records.key.number)) {
        return false;
    }
    if (f->pending_pet) {
        const flap_access_t *a = access_of(f, f->pending_pet);
        int slot = f->pending_pet;
        if (f->pending_access == REC_DELETED) {
            // the flap only acknowledges a removal: the chip is no longer in its memory
            uint8_t target[REC_TARGET_LEN];
            if (a) {
                memcpy(target, a->target, sizeof target);
                forget_access(f, target);
            }
            f->pending_pet = 0;
            flog(f, "ACCESS: removed from the flap");
            publish(f, FLAP_PUB_PET, slot);
        } else {
            if (!a || a->access != f->pending_access) return true;
            f->pending_pet = 0;
            flog(f, "ACCESS: unchanged, %s", access_name(a->access));
            publish(f, FLAP_PUB_PET, slot);
        }
    } else {
        if (f->st.lock_mode != f->pending_target) return true;
        f->pending_target = -1;
        settle_hub_unlock(f);
        flog(f, "LOCK MODE unchanged: %s", flap_lock_name(f->st.lock_mode));
    }
    snprintf(f->cmd_status, sizeof f->cmd_status, "confirmed");
    publish(f, FLAP_PUB_LOCK, 0);
    return true;
}

// True if the report gives a setting, which the current key can read.
static bool hear_report(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, bool plain)
{
    if (t.valid && !plain) rec_hear_report(&f->learn, b, n, t.utc);
    rec_setting_t s;
    if (!rec_read_report(&f->st.records.key, b, n, &s)) return false;
    note_record_clock(f, &s, t);
    handle_setting_report(f, &s);
    return true;
}

static const char *cmd_type_name(uint8_t type)
{
    switch (type) {
    case REC_TIME: return "time (type 0x07)";
    case REC_REGISTER: return "register (type 0x09)";
    case REC_CURFEW: return "curfew (type 0x12)";
    default: {
        static char text[24];
        snprintf(text, sizeof text, "type 0x%02x", type);
        return text;
    }
    }
}

// Keeps a frame of an unfamiliar kind for flap_replay_pending, whether or not the command key
// reaches it yet. Returns its slot.
static unsigned remember(flap_t *f, const char *tag, const uint8_t *b, size_t n)
{
    unsigned i = f->pending.next++ % FLAP_PENDING_FRAMES;
    capture_frame_t *fr = &f->pending.frame[i];
    memset(fr, 0, sizeof *fr);
    snprintf(fr->tag, sizeof fr->tag, "%s", tag);
    fr->len = n < CAPTURE_FRAME_MAX ? n : CAPTURE_FRAME_MAX;
    memcpy(fr->bytes, b, fr->len);
    f->pending.logged[i] = false;
    return i;
}

// The start of a curfew's first window, as far as bytes 22-24 go: the day, hour, minute and
// second are whole (the month and year are in the missing fourth byte), from the packed time of
// the first entry. Used when the key does not reach all of the command.
static void curfew_window1_hint(const uint8_t *p, char *out, size_t outsz)
{
    unsigned sec = p[22] & 0x3f;
    unsigned minute = ((unsigned)p[22] >> 6) | ((unsigned)(p[23] & 0x0f) << 2);
    unsigned hour = ((unsigned)p[23] >> 4 & 0x0f) | ((unsigned)(p[24] & 1) << 4);
    unsigned day = ((unsigned)p[24] >> 1) & 0x1f;
    if (hour > 23 || minute > 59 || sec > 59 || day < 1 || day > 31) return;
    snprintf(out, outsz, ", curfew window 1 start (partial): day %02u %02u:%02u:%02u UTC", day, hour, minute, sec);
}

// Decodes a kept frame as far as the key reaches, for diagnosis, and logs it if it does. True if
// it did, so the caller can mark it logged.
static bool try_log(flap_t *f, const rec_key_t *key, const capture_frame_t *fr, const char *note)
{
    uint8_t p[REC_KEY_LEN];
    size_t m = !strcmp(fr->tag, "txcmd") ? rec_plain_command(key, fr->bytes, fr->len, p)
                                         : rec_plain(key, fr->bytes, fr->len, p);
    if (m <= 6) return false;
    bool txcmd = !strcmp(fr->tag, "txcmd");
    rec_curfew_t curfew;
    bool curfew_full = txcmd && fr->len == REC_CURFEW_LEN && p[6] == REC_CURFEW &&
                       rec_read_curfew(key, fr->bytes, fr->len, &curfew);
    char hex[2 * REC_KEY_LEN + 1] = { 0 };
    for (size_t i = 4; i < m; i++) snprintf(hex + 2 * (i - 4), 3, "%02x", p[i]);
    char hint[80] = { 0 };
    if (txcmd && p[6] == REC_CURFEW && !curfew_full && m > 24) curfew_window1_hint(p, hint, sizeof hint);
    if (txcmd) {
        flog(f, "command %s (%u bytes)%s decoded up to byte %u: %s%s",
             cmd_type_name(p[6]), (unsigned)fr->len, note, (unsigned)(m - 1), hex, hint);
    } else {
        flog(f, "flap answered (%u bytes)%s decoded up to byte %u: %s",
             (unsigned)fr->len, note, (unsigned)(m - 1), hex);
    }
    if (curfew_full) {
        char text[280];
        if (rec_format_curfew(&curfew, text, sizeof text)) {
            flog(f, "curfew data (number %u): %s", (unsigned)curfew.number, text);
        }
    }
    return true;
}

// A key just learnt or renewed may explain frames kept earlier, from before the session it is
// of was known: the session of a curfew often rotates before the hub happens to send a plain
// setting to learn from.
static void replay_pending(flap_t *f)
{
    const rec_key_t *key = &f->st.records.key;
    if (!key->valid) return;
    for (int i = 0; i < FLAP_PENDING_FRAMES; i++) {
        if (!f->pending.logged[i] && f->pending.frame[i].len &&
            try_log(f, key, &f->pending.frame[i], " (replayed)")) {
            f->pending.logged[i] = true;
        }
    }
}

static void flap_hear_command_impl(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, bool plain)
{
    if (!plain && !t.valid) return;
    rec_key_t *current = &f->st.records.key, key;
    rec_setting_t s;
    if (plain) {
        seed_plain_records(f);
        if (rec_read_command(current, b, n, &s)) {
            if (s.number > current->number) current->number = s.number;
            f->dirty = true;
            handle_setting_report(f, &s);
        } else if (n == REC_ACK_LEN && b[4] == REC_ACK_LEN - 2 && b[6] == TYPE_ACK && !b[7]) {
            // an official hub acknowledging a flap record: nothing for us to do, and no need to
            // keep it as an unknown frame
            return;
        } else {
            unsigned i = remember(f, "txcmd", b, n);
            if (try_log(f, current, &f->pending.frame[i], "")) f->pending.logged[i] = true;
        }
        return;
    }
    if (rec_hear_command(&f->learn, b, n, t.utc, &key)) {
        bool changed = !current->valid || memcmp(current->hdr, key.hdr, 2) ||
                       memcmp(current->k, key.k, sizeof key.k);
        // the numbers go on from the highest one heard or sent
        if (current->valid && current->number > key.number) key.number = current->number;
        *current = key;
        f->dirty = true;
        if (changed) flog(f, "Command key learnt for session %02x%02x", key.hdr[0], key.hdr[1]);
        // the setting which taught it tells where the flap keeps its chip
        if (rec_read_command(current, f->learn.setting, REC_SETTING_LEN, &s)) note_access(f, &s);
        publish(f, FLAP_PUB_ALL, 0);
        replay_pending(f);
    } else if (rec_read_command(current, b, n, &s)) {
        if (s.number > current->number) current->number = s.number;
        f->dirty = true;
        note_access(f, &s);
    } else {
        // a command of a kind nothing above reads: kept for diagnosis (a curfew, say), decoded
        // right away if the key already reaches it, or later by replay_pending otherwise
        unsigned i = remember(f, "txcmd", b, n);
        if (current->valid && try_log(f, current, &f->pending.frame[i], "")) f->pending.logged[i] = true;
    }
}

void flap_hear_command(flap_t *f, const uint8_t *b, size_t n, flap_time_t t)
{
    flap_hear_command_impl(f, b, n, t, false);
}

void flap_hear_command_plain(flap_t *f, const uint8_t *b, size_t n, flap_time_t t)
{
    flap_hear_command_impl(f, b, n, t, true);
}

bool flap_solve_further(flap_t *f, const capture_frame_t *frames, int n)
{
    rec_deep_key_t best;
    uint8_t best_type = 0;
    bool found = false, tried = false;
    memset(&best, 0, sizeof best);
    // Try every command/report/acknowledgement triple in the retained rolling window instead
    // of only the longest command: a capture now keeps key announcements and undecodable 0x17
    // frames too, and a false or stale candidate must not hide a real triple. Prefer the valid
    // triple reaching furthest into its command (a curfew reaches further than a setting).
    for (int si = 0; si < n; si++) {
        if (strcmp(frames[si].tag, "txcmd") || frames[si].len < 18) continue;
        const capture_frame_t *s = &frames[si];
        for (int ri = si + 1; ri < n; ri++) {
            if (strcmp(frames[ri].tag, "data") || frames[ri].len < (size_t)s->len + 1) continue;
            const capture_frame_t *r = &frames[ri];
            for (int ai = ri + 1; ai < n; ai++) {
                const capture_frame_t *a = &frames[ai];
                if (strcmp(a->tag, "txcmd") || a->len != REC_ACK_LEN) continue;
                tried = true;
                rec_deep_key_t key;
                uint8_t type = 0;
                if (!rec_solve_further(s->bytes, s->len, s->at, r->bytes, r->len, r->at,
                                       a->bytes, a->len, a->at, &key, &type)) continue;
                if (!found || key.reach > best.reach) {
                    best = key;
                    best_type = type;
                    found = true;
                }
            }
        }
    }
    if (!found) {
        memset(&f->deep, 0, sizeof f->deep);
        snprintf(f->deep.status, sizeof f->deep.status,
                 tried ? "could not solve: the capture does not fit a command"
                       : "capture incomplete: a command, its report and its acknowledgement are needed");
        return false;
    }
    f->deep.key = best;
    f->deep.type = best_type;
    snprintf(f->deep.status, sizeof f->deep.status, "key known up to byte %u of command type 0x%02x",
             (unsigned)(best.reach - 1u), (unsigned)best_type);
    flog(f, "DEEP KEY: %s", f->deep.status);
    return true;
}

void flap_refuse_access(flap_t *f, int slot, int access, const char *reason)
{
    if (!flap_pet_known(f, slot) || access < 0 || access >= FLAP_ACCESS_COUNT) return;
    report_pet_failure(f, slot, ACCESS_VALUES[access], reason);
}

// Sends the setting of that value for the chip of a pet: an access, or its removal.
static void request_chip(flap_t *f, int slot, uint8_t access, int64_t now_ms)
{
    if (f->pending_pet == slot && f->pending_access == access) return;    // already on its way
    const flap_access_t *a = access_of(f, slot);
    const char *why = NULL;
    rec_setting_t s = { .value = access };
    if (!f->st.records.key.valid) {
        why = "no command key: capture it in listening mode";
    } else if (!a) {
        why = "the flap has not told where it keeps this chip";
    } else {
        memcpy(s.target, a->target, REC_TARGET_LEN);
        s.place = a->place;
        why = send_setting(f, &s, now_ms);
    }
    if (why) {
        report_pet_failure(f, slot, access, why);
        return;
    }
    f->pending_pet = slot;
    f->pending_access = access;
    f->pet_deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    char pet[FLAP_NAME_LEN];
    flap_pet_name(f, slot, pet, sizeof pet);
    if (access == REC_DELETED) snprintf(f->cmd_status, sizeof f->cmd_status, "removing %s from the flap", pet);
    else snprintf(f->cmd_status, sizeof f->cmd_status, "sending %s %s", pet, access_name(access));
    publish(f, FLAP_PUB_LOCK, 0);
}

void flap_request_access(flap_t *f, int slot, int mode, int64_t now_ms)
{
    if (!flap_pet_known(f, slot) || mode < 0 || mode >= FLAP_ACCESS_COUNT) return;
    request_chip(f, slot, ACCESS_VALUES[mode], now_ms);
}

void flap_refuse_removal(flap_t *f, int slot, const char *reason)
{
    if (flap_pet_known(f, slot)) report_pet_failure(f, slot, REC_DELETED, reason);
}

void flap_request_removal(flap_t *f, int slot, int64_t now_ms)
{
    if (flap_pet_known(f, slot)) request_chip(f, slot, REC_DELETED, now_ms);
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
    if (!t.valid || !flap_key_proven(f) || f->pending_target >= 0 || f->schedule.step ||
        now_ms < f->clock.next_ms) {
        return;
    }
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

// ---- curfew kept by the flap ----

static void schedule_fail(flap_t *f, const char *reason)
{
    f->schedule.step = 0;
    f->schedule.enable = false;
    snprintf(f->cmd_status, sizeof f->cmd_status, "failed: %s", reason);
    flog(f, "CURFEW times not written: %s", reason);
    if (f->ops.command_failed) f->ops.command_failed(f->ops.ctx, "curfew times", reason);
    publish(f, FLAP_PUB_LOCK, 0);
}

// Sends the write of the present step: the four times, then the state turning the curfew on.
static bool schedule_send(flap_t *f, int64_t now_ms)
{
    uint16_t lock = f->schedule.lock_min, unlock = f->schedule.unlock_min;
    const uint8_t times[4] = {
        (uint8_t)(lock / 60), (uint8_t)(lock % 60), (uint8_t)(unlock / 60), (uint8_t)(unlock % 60)
    };
    unsigned i = f->schedule.step - 1u;
    uint16_t reg = i < 4 ? (uint16_t)(FLAP_REG_LOCK_HOUR + i) : FLAP_REG_CURFEW;
    uint8_t value = i < 4 ? times[i] : FLAP_CURFEW_STATE_ON;
    f->schedule.acked = false;
    f->schedule.deadline_ms = now_ms + FLAP_CMD_TIMEOUT_MS;
    return f->ops.write_register && f->ops.write_register(f->ops.ctx, reg, value);
}

void flap_write_curfew(flap_t *f, int64_t now_ms)
{
    // while writing, the times of cfg are compared at the end
    if (f->st.records.key.valid || f->schedule.step) return;
    if (!flap_key_verified(f)) {
        schedule_fail(f, "waiting for key verification");
        return;
    }
    if (f->pending_target >= 0 || f->clock.step) {
        schedule_fail(f, "another command is waiting");
        return;
    }
    f->schedule.lock_min = f->cfg.fallback_lock_min;
    f->schedule.unlock_min = f->cfg.fallback_unlock_min;
    f->schedule.step = 1;
    if (!schedule_send(f, now_ms)) {
        schedule_fail(f, "the radio cannot send them now");
        return;
    }
    snprintf(f->cmd_status, sizeof f->cmd_status, "sending curfew times");
    publish(f, FLAP_PUB_LOCK, 0);
}

static void schedule_tick(flap_t *f, int64_t now_ms)
{
    if (!f->schedule.step) return;
    if (!f->schedule.acked) {
        if (now_ms >= f->schedule.deadline_ms) schedule_fail(f, "no answer from the flap");
        return;
    }
    if (f->schedule.step < (f->schedule.enable ? 5 : 4)) {
        f->schedule.step++;
        if (!schedule_send(f, now_ms)) schedule_fail(f, "the radio cannot send them now");
        return;
    }
    f->schedule.step = 0;
    if (f->schedule.lock_min != f->cfg.fallback_lock_min ||
        f->schedule.unlock_min != f->cfg.fallback_unlock_min) {
        flap_write_curfew(f, now_ms);       // saved again meanwhile
        return;
    }
    snprintf(f->cmd_status, sizeof f->cmd_status, "curfew times written");
    flog(f, "CURFEW times written into the flap");
    publish(f, FLAP_PUB_LOCK, 0);
    if (f->schedule.enable) {
        f->schedule.enable = false;
        flap_request_lock(f, FLAP_LOCK_CURFEW, now_ms);
    }
}

// ---- commands ----

void flap_command_progress(flap_t *f, bool acked)
{
    // a write of the clock or of the curfew is not a lock command: leave its status alone
    if (f->clock.step) {
        if (acked) f->clock.acked = true;
        return;
    }
    if (f->schedule.step) {
        if (acked) f->schedule.acked = true;
        return;
    }
    snprintf(f->cmd_status, sizeof f->cmd_status, "%s", acked ? "acked" : "transmitted");
    publish(f, FLAP_PUB_LOCK, 0);
}

void flap_request_lock(flap_t *f, int mode, int64_t now_ms)
{
    if (mode < 0 || mode >= FLAP_LOCK_COUNT) return;
    if (f->clock.step) clock_abort(f, "a lock command takes priority");
    if (f->schedule.step) {
        if (mode == FLAP_LOCK_CURFEW) {
            f->schedule.enable = true;      // once its times are written
            return;
        }
        schedule_fail(f, "a lock command takes priority");
    }
    if (f->st.records.key.valid) {      // a flap using records
        if (mode == FLAP_LOCK_CURFEW) {
            flap_request_curfew(f, true, now_ms);
            return;
        }
        // asked again while on its way
        if (mode == f->pending_target) return;
        const char *why = send_lock_setting(f, mode, now_ms);
        if (why) {
            reject_cmd(f, why, mode);
            return;
        }
        set_hub_curfew(f, false);       // a mode chosen by hand ends the curfew
        f->hub_unlock.pending = false;  // and replaces the Unlocked still owed after one
        return;
    }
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
    f->utc = t.valid ? t.utc : 0;
    if (f->pending_pet && now_ms >= f->pet_deadline_ms) fail_pet(f, "timeout waiting for flap");
    if (f->pending_target >= 0 && now_ms >= f->pending_deadline_ms) {
        char reason[64];
        snprintf(reason, sizeof reason, "timeout waiting for flap (%s)", flap_lock_name(f->pending_target));
        fail_cmd(f, reason, -1);
    }
    if (f->probe.pending && now_ms >= f->probe.deadline_ms) {
        f->probe.pending = false;
        flog(f, "STATE: no more answers logged");
    }
    if (f->time_set.pending && now_ms >= f->time_set.deadline_ms) {
        f->time_set.pending = false;
        snprintf(f->time_set.status, sizeof f->time_set.status, "failed: no answer from the flap");
        flog(f, "TIME: %s", f->time_set.status);
    }
    if (f->curfew_clear.pending && now_ms >= f->curfew_clear.deadline_ms) {
        f->curfew_clear.pending = false;
        // the flap answers a 0x12 write with a type-0x01 record, not the 0x12 echo, so this deadline
        // ends even a write that landed; an own-curfew job confirms it by reading the schedule back
        flog(f, "CURFEW: command %u ended without an echo", (unsigned)f->curfew_clear.number);
        // the flap answers a curfew command with its own record, not an echo: read the schedule
        // back once the command is done, so the page shows what the flap now keeps
        if (f->curfew_clear.readback) {
            f->curfew_clear.readback = false;
            flap_request_state(f, REC_CURFEW, now_ms);
        }
    }
    schedule_tick(f, now_ms);
    clock_tick(f, t, now_ms);
    curfew_tick(f, t, now_ms);
    curfew_ask_tick(f, now_ms);
    own_curfew_tick(f, t, now_ms);
    hub_unlock_tick(f, now_ms);
    list_tick(f, t, now_ms);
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

bool flap_set_pet_location(flap_t *f, int slot, int location, flap_time_t t)
{
    if (!flap_pet_known(f, slot) || (location != FLAP_LOC_INSIDE && location != FLAP_LOC_OUTSIDE)) return false;
    // an unchanged location keeps its time
    if (f->st.location[slot - 1] != location) correct_location(f, slot, (flap_location_t)location, t, "SET");
    publish(f, FLAP_PUB_PET, slot);
    return true;
}

// read: the flap told the direction itself (command key), so the lock mode and the curfew
// do not question it.
static void emit_pet(flap_t *f, flap_time_t t, flap_dir_t dir, int slot, const char *flap_time, bool read)
{
    bool inferred = false;
    int lock = f->st.lock_mode;
    if (!read && dir == FLAP_DIR_OUT && flap_in_curfew(f, t) &&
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

static bool is_long_report(size_t n)
{
    return n >= LONG_HEADER + LONG_RECORD + 1 && (n - LONG_HEADER - 1) % LONG_RECORD == 0;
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
    if (!flap_passage_number(f, p, number)) return 0;
    return is_blank(number) ? FLAP_NOT_A_PET : slot_of_number(f, number);
}

// The direction bytes of a passage in the clear (REC_WENT_OUT...), from the calibration of
// its position: going out is zero, so what was received then is their key. False without it.
static bool calibrated_way(const flap_t *f, const flap_passage_t *p, unsigned *way)
{
    const flap_calib_t *c = &f->st.calib;
    if (memcmp(c->hdr, p->hdr, 2) || !(c->out_known & BIT_(p->pos))) return false;
    const uint8_t *out = c->out[p->pos];
    *way = (unsigned)((p->code[0] ^ out[0]) << 8 | (p->code[1] ^ out[1]));
    return true;
}

// What direction bytes in the clear tell, -1 for a record without a chip: another value
// still tells that the pet did not go through.
static int dir_of_way(unsigned way)
{
    switch (way) {
    case REC_WENT_OUT:   return FLAP_DIR_OUT;
    case REC_CAME_IN:    return FLAP_DIR_IN;
    case REC_STAYED_IN:  return FLAP_DIR_STAYED_IN;
    case REC_STAYED_OUT: return FLAP_DIR_STAYED_OUT;
    default:             return (way & 0xff) == REC_NO_CHIP ? -1 : FLAP_DIR_NOT_THROUGH;
    }
}

int flap_passage_dir(const flap_t *f, const flap_passage_t *p)
{
    if (p->dir_read) return p->dir;
    unsigned way;
    return calibrated_way(f, p, &way) ? dir_of_way(way) : -1;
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

// Gives a chip number to a pet slot and takes it away from any other, or from the ignored ones.
static void set_number(flap_t *f, int slot, const uint8_t number[FLAP_CHIP_LEN])
{
    uint8_t copy[FLAP_CHIP_LEN];
    memcpy(copy, number, FLAP_CHIP_LEN);    // number may lie in what is cleared below
    unignore_chip(&f->cfg, copy);
    for (int i = 0; i < FLAP_MAX_PETS; i++) {
        if ((f->cfg.numbered & BIT_(i)) && !memcmp(f->cfg.numbers[i], copy, FLAP_CHIP_LEN)) {
            f->cfg.numbered &= (uint8_t)~BIT_(i);
            memset(f->cfg.numbers[i], 0, FLAP_CHIP_LEN);
        }
    }
    memcpy(f->cfg.numbers[slot - 1], copy, FLAP_CHIP_LEN);
    f->cfg.numbered |= (uint8_t)BIT_(slot - 1);
    f->cfg_dirty = true;
}

bool flap_label_passage(flap_t *f, uint32_t id, flap_dir_t dir)
{
    const flap_passage_t *p = passage_by_id(f, id);
    unsigned way;
    switch (dir) {
    case FLAP_DIR_OUT:        way = REC_WENT_OUT; break;
    case FLAP_DIR_IN:         way = REC_CAME_IN; break;
    case FLAP_DIR_STAYED_IN:  way = REC_STAYED_IN; break;
    case FLAP_DIR_STAYED_OUT: way = REC_STAYED_OUT; break;
    default:                  return false;
    }
    // other records have direction bytes that mean nothing: they must not calibrate
    if (!p || flap_passage_dir(f, p) >= 0 || !is_pet(flap_passage_slot(f, p))) return false;
    flap_calib_t *c = calib_for(f, p);
    // going out is zero: its value is the key of the direction bytes
    c->out[p->pos][0] = p->code[0] ^ (uint8_t)(way >> 8);
    c->out[p->pos][1] = p->code[1] ^ (uint8_t)way;
    c->out_known |= (uint8_t)BIT_(p->pos);
    flog(f, "Passage %u told as %s: direction of record %u calibrated", (unsigned)id, flap_dir_name(dir),
         p->pos + 1u);
    return true;
}

void flap_reset_calibration(flap_t *f)
{
    memset(&f->st.calib, 0, sizeof f->st.calib);
    memset(&f->st.chip_key, 0, sizeof f->st.chip_key);
    memset(f->seen, 0, sizeof f->seen);
    memset(&f->pair, 0, sizeof f->pair);
    f->dirty = true;
    flog(f, "Directions and chip keys forgotten");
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

// Sets the key of the chip bytes of a position, forgetting those of another session.
// Returns true if it has just changed.
static bool set_chip_key(flap_t *f, const uint8_t *hdr, unsigned pos, const uint8_t key[FLAP_CHIP_LEN])
{
    flap_chip_key_t *k = &f->st.chip_key;
    if (memcmp(k->hdr, hdr, 2)) {
        k->known = 0;
        memcpy(k->hdr, hdr, 2);
    } else if ((k->known & BIT_(pos)) && !memcmp(k->key[pos], key, FLAP_CHIP_LEN)) {
        return false;
    }
    memcpy(k->key[pos], key, FLAP_CHIP_LEN);
    k->known |= BIT_(pos);
    f->dirty = true;
    flog(f, "Chip numbers of record %u can now be read", pos + 1u);
    return true;
}

// Without a chip the flap sends an empty number, so those bytes are the key of the
// position. Where the command key cannot tell such a record, that value is recognised
// because it turns others into configured numbers. Returns true if the key of the position
// has just changed.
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
    const flap_chip_key_t *k = &f->st.chip_key;
    bool known = !memcmp(k->hdr, hdr, 2) && (k->known & BIT_(pos));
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
    return set_chip_key(f, hdr, pos, best->chip);
}

// The command key does not reach a second record. One which is the same after two different
// pets went through has no chip: it is a detection following the passage, so its chip bytes
// are the key of its position. Returns true if that key has just changed.
static bool learn_second_key(flap_t *f, const flap_passage_t *p, const uint8_t *first_chip, int first_way)
{
    if (first_way != REC_WENT_OUT && first_way != REC_CAME_IN) return false;
    bool blank = !memcmp(f->pair.hdr, p->hdr, 2) && !memcmp(f->pair.second, p->chip, FLAP_CHIP_LEN) &&
                 memcmp(f->pair.first, first_chip, FLAP_CHIP_LEN);
    memcpy(f->pair.hdr, p->hdr, 2);
    memcpy(f->pair.first, first_chip, FLAP_CHIP_LEN);
    memcpy(f->pair.second, p->chip, FLAP_CHIP_LEN);
    return blank && set_chip_key(f, p->hdr, p->pos, p->chip);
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
            if (is_blank(number) || slot_of_number(f, number) || ignored_index(&f->cfg, number) >= 0) continue;
            bool listed = false;
            for (int j = 0; j < count; j++) listed = listed || !memcmp(out[j], number, FLAP_CHIP_LEN);
            if (!listed) memcpy(out[count++], number, FLAP_CHIP_LEN);
        }
    }
    return count;
}

int flap_add_pet(flap_t *f, const uint8_t number[FLAP_CHIP_LEN], const char *name)
{
    if (is_blank(number) || !name[strspn(name, " ")]) return 0;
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

// Moves the pet of a passage, once, if its chip and direction are known. A pet which did not
// go through stays where it was, and the event tells it.
static void apply_passage(flap_t *f, flap_passage_t *p, flap_time_t t)
{
    int slot = flap_passage_slot(f, p), dir = flap_passage_dir(f, p);
    if (p->applied || !is_pet(slot) || dir < 0) return;
    p->applied = true;
    // read with the command key or the calibration: nothing is inferred
    emit_pet(f, t, (flap_dir_t)dir, slot, "", true);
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

static void handle_passage_record(flap_t *f, const uint8_t *r, const uint8_t *hdr, unsigned pos,
                                  flap_time_t t, bool plain, int first_way)
{
    if (passage_seen(f, hdr, pos, r + 3)) return;
    flap_passage_t *p = &f->passages[f->passage_id % FLAP_PASSAGES];
    memset(p, 0, sizeof *p);
    p->id = ++f->passage_id;
    memcpy(p->hdr, hdr, 2);
    p->pos = (uint8_t)pos;
    memcpy(p->stamp, r + 3, sizeof p->stamp);
    memcpy(p->code, r + 17, sizeof p->code);
    memcpy(p->chip, r + 19, FLAP_CHIP_LEN);
    format_time(p->time, t);
    // in the clear every record carries its own direction bytes
    int way = plain ? (int)((p->code[0] << 8) | p->code[1]) : (pos ? -1 : first_way);
    p->dir_read = way >= 0;
    p->dir = way < 0 ? -1 : dir_of_way((unsigned)way);
    note_chip(f, p);
    // With the command key, only what is read tells a record without a chip, as
    // comparing values may take a pet passing often for it
    bool learnt = false;
    if (!plain) {
        if (first_way < 0) {
            learnt = learn_chip_key(f, p->hdr, pos);
        } else if (!pos) {
            learnt = (way & 0xff) == REC_NO_CHIP && set_chip_key(f, p->hdr, pos, p->chip);
        } else {
            learnt = learn_second_key(f, p, hdr + 23, first_way);
        }
    }
    if (learnt) {
        // the passages received just before the key was found, oldest first
        for (uint32_t age = FLAP_PASSAGES - 1; age > 0; age--) {
            if (p->id <= age) continue;
            flap_passage_t *q = &f->passages[(p->id - age - 1) % FLAP_PASSAGES];
            if (q->pos == pos && !memcmp(q->hdr, p->hdr, 2)) apply_passage(f, q, t);
        }
    }
    int slot = flap_passage_slot(f, p), dir = flap_passage_dir(f, p);
    char who[12] = "no chip";
    if (slot != FLAP_NOT_A_PET) snprintf(who, sizeof who, "pet %d", slot);
    flog(f, "Passage %u (record %u): chip %02x%02x%02x%02x%02x%02x code %02x%02x, %s, %s",
         (unsigned)p->id, pos + 1u, p->chip[0], p->chip[1], p->chip[2], p->chip[3], p->chip[4], p->chip[5],
         p->code[0], p->code[1], who, dir < 0 ? "no direction" : flap_dir_name(dir));
    // a record without a chip follows most passages and tells nothing of the pets: it is
    // kept to recognise its repetitions, and only goes to the log
    if (slot == FLAP_NOT_A_PET) return;
    publish(f, FLAP_PUB_PASSAGE, slot);
    apply_passage(f, p, t);
}

static void handle_long_report(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, bool plain)
{
    size_t records = (n - LONG_HEADER - 1) / LONG_RECORD;
    // the command key reaches the direction of the first record only
    int first_way = rec_read_direction(&f->st.records.key, b, n);
    for (unsigned pos = 0; pos < records && pos < FLAP_LONG_RECORDS; pos++) {
        handle_passage_record(f, b + LONG_HEADER + LONG_RECORD * pos, b + 2, pos, t, plain, first_way);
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

static void apply_battery(flap_t *f, uint16_t millivolts, flap_time_t t)
{
    f->st.battery.valid = true;
    f->st.battery.adc = 0;
    f->st.battery_mv = millivolts;
    f->st.battery.clock[0] = '\0';
    format_time(f->st.battery.time, t);
    f->dirty = true;
    flog(f, "BATTERY %.2fV (%d%%)", flap_battery_volts(f), flap_battery_pct(f));
    publish(f, FLAP_PUB_BATTERY, 0);
}

// True if the report gives the battery of a flap using records.
static bool hear_battery(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms)
{
    uint16_t millivolts;
    if (!rec_read_battery(&f->st.records.key, b, n, &millivolts)) return false;
    if (is_duplicate(f, b + 4, n - 4, now_ms)) return true;
    apply_battery(f, millivolts, t);
    return true;
}

// A plain report can hold several records, each starting with its length. Walk all of them so
// later battery, setting and status records are not lost after the first record. Only plain
// frames are walked: an encrypted record key reaches no further than the first 25 bytes.
static bool hear_record_stream(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms,
                               bool curfew_heard)
{
    if (n < 19 || n > 127 || b[0] != 0x01 || b[2] != 0x14 || b[3] || b[5] ||
        b[4] != (uint8_t)(n - 2)) {
        return false;
    }
    size_t end = n - 1, r = 6;
    unsigned passages = 0, records = 0;
    while (r < end) {
        if (r + 1 > end) return false;
        uint8_t len = b[r];
        if (len < 11 || r + 1u + len > end) return false;
        const uint8_t *q = b + r;
        uint8_t type = q[1];
        bool duplicate = false;
        if (type != REC_PASSAGE && type != TYPE_ACK && type != REC_CURFEW) {
            duplicate = is_duplicate(f, q, 1u + len, now_ms);
        }
        if (!duplicate) {
            if (type == TYPE_SETTING && len >= 18 && !q[2]) {
                rec_setting_t s = { 0 };
                s.number = (uint16_t)(q[3] | q[4] << 8);
                s.time = rec_unpack_time(q + 5);
                memcpy(s.target, q + 9, REC_TARGET_LEN);
                s.value = q[16];
                s.place = q[17];
                s.end = q[18];
                note_record_clock(f, &s, t);
                handle_setting_report(f, &s);
            } else if (type == TYPE_BATTERY && len >= 24 && !q[2]) {
                uint32_t millivolts = (uint32_t)q[9] | (uint32_t)q[10] << 8 |
                                      (uint32_t)q[11] << 16 | (uint32_t)q[12] << 24;
                if (millivolts >= BATTERY_MIN && millivolts <= BATTERY_MAX) {
                    apply_battery(f, (uint16_t)millivolts, t);
                }
            } else if (type == TYPE_STATUS && len >= 30 && !q[2]) {
                int mode = lock_of_value(q[29]);
                if (mode >= 0) {
                    rec_setting_t s = { 0 };
                    memcpy(s.target, REC_FLAP, REC_TARGET_LEN);
                    s.number = (uint16_t)(q[3] | q[4] << 8);
                    s.time = rec_unpack_time(q + 5);
                    s.value = q[29];
                    s.place = 0;
                    note_record_clock(f, &s, t);
                    if (f->st.lock_mode != mode || f->pending_target == mode) {
                        handle_setting_report(f, &s);
                    }
                }
            } else if (type == REC_PASSAGE && len >= 30 && !q[2]) {
                handle_passage_record(f, q, b + 2, passages++, t, true, -1);
            } else if (type == REC_LEARNT && !q[2]) {
                flog(f, "CHIPS: a pet was added at the flap");
                flap_connected(f, now_ms);
            } else if (type == REC_CURFEW && len >= 52 && !q[2]) {
                // the curfew the flap keeps itself, reported in the clear: decode it from the
                // full frame, log it and store it, read-only. 52 is the length of a curfew
                // record; the parser walks the chain, so a record at any position is found.
                // While a curfew state request is pending, probe_report has already heard this
                // very frame's curfew: skip it there so nothing is logged or stored twice.
                if (!curfew_heard) hear_curfew_record(f, b, n);
            }
        }
        r += 1u + len;
        records++;
    }
    return r == end && records > 0;
}

static void flap_handle_frame_impl(flap_t *f, const uint8_t *b, size_t n, flap_time_t t,
                                   int64_t now_ms, bool plain)
{
    if (n < 12 || n > 127 || b[0] != 0x01) return;
    flap_session_t dummy;
    flap_session_t *s;
    if (plain) {
        seed_plain_records(f);
        memset(&dummy, 0, sizeof dummy);
        dummy.used = true;
        dummy.hdr[0] = 0x14;
        dummy.hdr[1] = 0x00;
        dummy.known = 0xFFFFFFFFu;
        s = &dummy;
    } else {
        s = learn_key(f, b, n, t);
    }
    bool curfew_heard = false;
    if (f->probe.pending) curfew_heard = probe_report(f, b, n, now_ms);
    if (list_report(f, b, n, now_ms, t)) return;
    if (f->list.step && now_ms >= f->list.shown_ms) {
        // the flap answers a reading with something else: tell what, at most every 5 s
        uint8_t p[REC_KEY_LEN] = { 0 };
        char text[160];
        if (describe_report(f, b, n, p, text, sizeof text)) {
            f->list.shown_ms = now_ms + 5000;
            flog(f, "CHIPS: answer not understood, %s", text);
        }
    }
    if (hear_time_ack(f, b, n)) return;
    if (hear_curfew_clear(f, b, n)) return;
    if (hear_bare_ack(f, b, n)) return;
    if (plain && hear_record_stream(f, b, n, t, now_ms, curfew_heard)) return;
    if (hear_report(f, b, n, t, plain)) return;    // a setting, not passages
    if (hear_battery(f, b, n, t, now_ms)) return;
    if (rec_report_type(&f->st.records.key, b, n) == REC_LEARNT) {
        // a pet was added with the button of the flap, which then reports its chip: reading the
        // memory gives its place and access, and adds it as a pet
        flog(f, "CHIPS: a pet was added at the flap");
        flap_connected(f, now_ms);
        return;
    }
    if (is_long_report(n)) {
        // with the command key, other records are told apart from passages
        int type = rec_report_type(&f->st.records.key, b, n);
        if (type >= 0 && type != REC_PASSAGE) return;
        // without the key of the session, a setting command heard just before still tells the
        // echo of a setting from a passage
        if (type < 0 && rec_first_record(&f->learn, b, n) == REC_FIRST_OTHER) return;
        // learn_key made this session the active one; its byte 4 gives the length
        if (b[4] == (uint8_t)((n - 2) ^ f->st.sessions[f->st.active].k[4]))
            handle_long_report(f, b, n, t, plain);
        return;
    }
    {
        // a report of a kind nothing above reads: kept for diagnosis, decoded right away if the
        // key already reaches it, or later by replay_pending otherwise
        unsigned i = remember(f, "data", b, n);
        if (f->st.records.key.valid && try_log(f, &f->st.records.key, &f->pending.frame[i], "")) {
            f->pending.logged[i] = true;
            return;
        }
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
        f->st.battery_mv = 0;
        if (hr < 24 && mn < 60) snprintf(f->st.battery.clock, sizeof f->st.battery.clock, "%02u:%02u", hr, mn);
        else f->st.battery.clock[0] = '\0';
        format_time(f->st.battery.time, t);
        f->dirty = true;
        flog(f, "BATTERY %.2fV (%d%%, adc=%u) clock=%s", flap_battery_volts(f), flap_battery_pct(f),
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
        emit_pet(f, t, dir, (int)slot, f->last24_time[0] ? f->last24_time : "??:??", false);
        return;
    }

    // 20B unknown pet exit (reg 621)
    if (n == 20 && reg == 621 && rlen == 9 && has_k(s, 10) && has_k(s, 11)) {
        unsigned hr = b[10] ^ k[10], mn = b[11] ^ k[11];
        if (hr < 24) {
            char ft[6];
            if (mn < 60) snprintf(ft, sizeof ft, "%02u:%02u", hr, mn);
            else snprintf(ft, sizeof ft, "%02u:??", hr);
            emit_pet(f, t, FLAP_DIR_OUT, 0, ft, false);
        }
    }
}

void flap_handle_frame(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms)
{
    flap_handle_frame_impl(f, b, n, t, now_ms, false);
}

void flap_handle_frame_plain(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms)
{
    flap_handle_frame_impl(f, b, n, t, now_ms, true);
}
