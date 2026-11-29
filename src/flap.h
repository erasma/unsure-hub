// SureFlap protocol decoding, session keystream auto-learning and pet state machine.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_flap.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FLAP_MAX_PETS        8
#define FLAP_MAX_SESSIONS    4
#define FLAP_NAME_LEN        32
#define FLAP_KEY_LEN         27
#define FLAP_DEDUP_SLOTS     32
#define FLAP_CMD_TIMEOUT_MS  30000
#define FLAP_STATE_VERSION   2
// long reports (38, 69... bytes): see "Long reports" in docs/PROTOCOL.md
#define FLAP_LONG_RECORDS    2      // records decoded in one report
#define FLAP_CHIP_LEN        6
#define FLAP_MAX_CHIPS       24
#define FLAP_PASSAGES        16     // latest records, kept in memory
#define FLAP_CHIP_TEXT       16     // 15 digits and the terminator
#define FLAP_SEEN_CHIPS      8      // chip values compared to find a key, per record position
#define FLAP_NOT_A_PET       (FLAP_MAX_PETS + 1)    // slot of a chip value to ignore
// flap clock synchronisation
#define FLAP_CLOCK_PERIOD_MS (24 * 3600000LL)   // routine resynchronisation (drift)
#define FLAP_CLOCK_WRONG_MS  3600000LL          // minimum delay when the flap hour is wrong
#define FLAP_CLOCK_RETRY_MS  600000LL           // after an unanswered write
#define FLAP_CLOCK_BUSY_MS   60000LL            // radio busy with another command
#define FLAP_REG_HOUR        34
#define FLAP_REG_MINUTE      35

enum {
    FLAP_LOCK_UNKNOWN = -1,
    FLAP_LOCK_UNLOCKED,
    FLAP_LOCK_KEEP_IN,
    FLAP_LOCK_KEEP_OUT,
    FLAP_LOCK_LOCKED,
    FLAP_LOCK_CURFEW,
    FLAP_LOCK_COUNT
};

typedef enum { FLAP_LOC_UNKNOWN, FLAP_LOC_INSIDE, FLAP_LOC_OUTSIDE } flap_location_t;
typedef enum { FLAP_DIR_IN, FLAP_DIR_OUT, FLAP_DIR_TRIED_OUT, FLAP_DIR_LOOKED_IN } flap_dir_t;
typedef enum { FLAP_CURFEW_UNKNOWN, FLAP_CURFEW_OPEN, FLAP_CURFEW_LOCKED } flap_curfew_t;

typedef enum {
    FLAP_PUB_EVENT,     // a new movement: event + last_event
    FLAP_PUB_PET,       // one pet (slot)
    FLAP_PUB_LOCK,
    FLAP_PUB_BATTERY,
    FLAP_PUB_ALL,       // every retained state
    FLAP_PUB_PASSAGE,   // a new record of a long report: the newest of passages[]
} flap_pub_t;

typedef struct {
    char pets[FLAP_MAX_PETS][FLAP_NAME_LEN];    // index = pet slot - 1, "" = not configured
    bool toggle_on_in;
    uint16_t fallback_lock_min;                 // minutes after midnight
    uint16_t fallback_unlock_min;
    uint8_t numbers[FLAP_MAX_PETS][FLAP_CHIP_LEN];    // chip number of each slot, see flap_parse_chips
    uint8_t numbered;                           // bit slot-1 set = the slot has a chip number
    uint16_t home_country;                      // see flap_country_number, 0 = unknown
} flap_cfg_t;

// Local wall-clock time. valid = false until the clock is synchronised.
typedef struct {
    bool valid;
    uint8_t hour, min, sec;
    bool dst;           // daylight saving time in effect
} flap_time_t;

typedef struct {
    uint8_t slot;           // 0 = unknown pet
    uint8_t dir;            // flap_dir_t
    bool inferred;
    char flap_time[6];      // "HH:MM" from the flap
    char time[9];           // local "HH:MM:SS", "" if the clock was not synchronised
} flap_event_t;

typedef struct {
    bool used;
    bool verified;          // clock key confirmed across an even and an odd hour
    bool has_chk12;
    uint8_t chk12;
    uint8_t hdr[2];
    uint8_t k[FLAP_KEY_LEN];
    uint32_t known;         // bit i set = k[i] known
    uint32_t hours;         // bit h set = k[11] observed matching at hour h
} flap_session_t;

// A record of a long report is encrypted: with the key of a session, a chip and a
// direction keep the same bytes at a given position in the report. The key of the chip
// bytes is found from the configured chip numbers; chips without a number and directions
// are named by the user. All of it only holds for one session.
typedef struct {
    uint8_t slot;           // pet slot or FLAP_NOT_A_PET, 0 = free entry
    uint8_t pos;            // position of the record in its report
    uint8_t chip[FLAP_CHIP_LEN];
} flap_chip_t;

typedef struct {
    uint8_t hdr[2];         // session of the values
    uint8_t out_known;      // bit pos set = out[pos] is known
    uint8_t out[FLAP_LONG_RECORDS][2];    // direction bytes of a pet going out
    flap_chip_t chips[FLAP_MAX_CHIPS];
} flap_calib_t;

typedef struct {
    uint32_t id;            // 0 = none
    uint8_t hdr[2];
    uint8_t pos;
    uint8_t stamp[6];       // counter and time of the flap, encrypted: identify the record
    uint8_t code[2];        // direction bytes
    uint8_t chip[FLAP_CHIP_LEN];
    char time[9];           // reception, local "HH:MM:SS"
    bool applied;           // already moved its pet
} flap_passage_t;

// The key of the chip bytes, per record position.
typedef struct {
    uint32_t known;         // bit pos set = key[pos] is known
    uint8_t hdr[2];         // session of the key
    uint8_t key[FLAP_LONG_RECORDS][FLAP_CHIP_LEN];
} flap_chip_key_t;

typedef struct {
    uint8_t chip[FLAP_CHIP_LEN];    // as received
    uint16_t count;                 // 0 = free entry
    uint32_t last;                  // id of the latest passage with this value
} flap_seen_t;

// Everything that survives a reboot.
typedef struct {
    uint32_t version;
    flap_session_t sessions[FLAP_MAX_SESSIONS];
    uint8_t next_session;
    int8_t active;          // index in sessions, -1 = none
    int8_t lock_mode;       // FLAP_LOCK_*
    struct {
        bool valid;
        uint8_t adc;
        char clock[6];
        char time[9];
    } battery;
    struct {
        bool valid;
        uint8_t state_code;
        uint16_t lock_min, unlock_min;
    } curfew;
    uint8_t flap_curfew;    // flap_curfew_t
    bool has_event;
    flap_event_t last_event;
    uint8_t location[FLAP_MAX_PETS];    // flap_location_t
    char since[FLAP_MAX_PETS][9];
    flap_calib_t calib;
    flap_chip_key_t chip_key;   // keep last: states saved before it existed end here
} flap_state_t;

typedef struct {
    void *ctx;
    void (*publish)(void *ctx, flap_pub_t what, int slot);
    // Queue a lock command on the radio; false if the radio has no session key.
    bool (*send_lock)(void *ctx, int mode);
    void (*set_key)(void *ctx, const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12);
    void (*command_failed)(void *ctx, const char *target, const char *reason);
    // Queue a one byte register write; false if there is no key or a command is waiting.
    bool (*write_register)(void *ctx, uint16_t reg, uint8_t value);
    // The key given by set_key turned out to be wrong.
    void (*revoke_key)(void *ctx);
    void (*log)(void *ctx, const char *msg);
} flap_ops_t;

typedef struct {
    flap_cfg_t cfg;
    flap_ops_t ops;
    flap_state_t st;
    bool dirty;             // st changed since the caller last cleared this flag
    struct { uint32_t hash; int64_t ms; bool used; } dedup[FLAP_DEDUP_SLOTS];
    char last24_time[6];
    int last24_dir;         // -1 = unknown
    int pending_unknown_exits;
    char cmd_status[112];
    int pending_target;     // FLAP_LOCK_*, -1 = no command in flight
    int64_t pending_deadline_ms;
    struct {
        uint8_t step;           // 0 = idle, 1 = minute written, 2 = hour written
        bool acked;             // the flap acknowledged the current step
        bool synced;            // done at least once since boot
        bool dst;               // daylight saving state at the last synchronisation
        bool flap_wrong;        // a frame showed that the flap hour is wrong
        int64_t synced_ms, next_ms, deadline_ms;
        char synced_at[9];      // local "HH:MM:SS" of the last synchronisation
    } clock;
    flap_passage_t passages[FLAP_PASSAGES];     // ring buffer, newest id = passage_id
    uint32_t passage_id;
    uint8_t seen_hdr[2];    // session of the values below
    flap_seen_t seen[FLAP_LONG_RECORDS][FLAP_SEEN_CHIPS];
    bool cfg_dirty;         // pet names or chip numbers of cfg changed: to be saved
} flap_t;

// saved may be NULL (or of another version): start from an empty state.
void flap_init(flap_t *f, const flap_cfg_t *cfg, const flap_ops_t *ops, const flap_state_t *saved);
// Push the active session key to the radio, if it is complete and verified.
void flap_sync_key(flap_t *f);
// One application frame (payload starting with 0x01) received from the flap.
void flap_handle_frame(flap_t *f, const uint8_t *b, size_t n, flap_time_t t, int64_t now_ms);
void flap_command_progress(flap_t *f, bool acked);
void flap_request_lock(flap_t *f, int mode, int64_t now_ms);
// Reports a lock request that cannot be sent at all.
void flap_refuse_lock(flap_t *f, int mode, const char *reason);
void flap_flip_pet(flap_t *f, int slot, flap_time_t t);
// Sets the location of a known pet by hand, e.g. after it used another door. False if the pet
// is unknown or the location is neither FLAP_LOC_INSIDE nor FLAP_LOC_OUTSIDE.
bool flap_set_pet_location(flap_t *f, int slot, int location, flap_time_t t);
// Call regularly and after every event: command timeout and flap clock synchronisation.
void flap_tick(flap_t *f, flap_time_t t, int64_t now_ms);

// The pet slot of the chip of a passage (from its number, else as named by the user),
// FLAP_NOT_A_PET (no chip, or named so), or 0 if it is unknown.
int flap_passage_slot(const flap_t *f, const flap_passage_t *p);
// The chip number of a passage, all zero without a chip. False until the key is found.
bool flap_passage_number(const flap_t *f, const flap_passage_t *p, uint8_t number[FLAP_CHIP_LEN]);
// FLAP_DIR_IN or FLAP_DIR_OUT, -1 if the record says neither or is not calibrated.
int flap_passage_dir(const flap_t *f, const flap_passage_t *p);
// Names the chip of a recent passage: a pet slot, FLAP_NOT_A_PET, or 0 to forget it.
// A chip number which can be read goes with the pet slot (cfg), for every session; other
// values only hold for the session. Applies to the next passages. False if the passage is
// no longer kept, the slot is invalid or the chip list is full.
bool flap_assign_chip(flap_t *f, uint32_t id, int slot);
// Tells that a recent passage was a pet going out (FLAP_DIR_OUT) or coming in
// (FLAP_DIR_IN), which calibrates the direction of its position. Applies to the next ones.
// Only for a passage whose chip is named as a pet.
bool flap_label_passage(flap_t *f, uint32_t id, flap_dir_t dir);
// Forgets every chip name, direction and chip key.
void flap_reset_calibration(flap_t *f);
// "1:250268500000001,2:0a1b2c3d4e" -> cfg->numbers: 15 digits for a microchip (country
// and number), 10 hexadecimal digits for another tag; spaces, dots and dashes are
// ignored. False on a malformed entry, a bad slot or a number used twice.
bool flap_parse_chips(const char *spec, flap_cfg_t *cfg);
// One chip number in either form.
bool flap_parse_chip(const char *text, uint8_t number[FLAP_CHIP_LEN]);
// cfg->numbers -> "1:250268500000001,2:0a1b2c3d4e", the inverse of flap_parse_chips.
void flap_format_chips(const flap_cfg_t *cfg, char *out, size_t len);
// The numeric ISO 3166 code starting the microchip numbers of a country ("FR" -> 250),
// 0 if unknown.
uint16_t flap_country_number(const char *alpha2);
// The chip numbers read from the flap that no pet has yet: at most max, returns the count.
int flap_new_chips(const flap_t *f, uint8_t out[][FLAP_CHIP_LEN], int max);
// Adds the pet of a chip number: to the slot already holding it, else to the pet of that
// name without a number, else to a free slot. Returns the slot, 0 if refused.
int flap_add_pet(flap_t *f, const uint8_t number[FLAP_CHIP_LEN], const char *name);
// A chip number as written on its papers, in one of the two forms above.
void flap_format_chip(const uint8_t number[FLAP_CHIP_LEN], char out[FLAP_CHIP_TEXT]);

bool flap_key_verified(const flap_t *f);
// True once no whole hour offset of the flap clock could explain the observations. Only
// then is the clock written automatically.
bool flap_key_proven(const flap_t *f);
bool flap_in_curfew(const flap_t *f, flap_time_t t);
void flap_curfew_window(const flap_t *f, uint16_t *lock_min, uint16_t *unlock_min);
const char *flap_lock_name(int mode);               // "Unknown" for an invalid mode
int flap_lock_from_name(const char *name);          // -1 if not a mode name
const char *flap_dir_name(int dir);
const char *flap_location_name(int location);
int flap_location_from_name(const char *name);      // "inside" or "outside", -1 for any other name
// A pet exists when its slot (1..8) has a name or the flap has reported its location.
bool flap_pet_known(const flap_t *f, int slot);
// The configured name, "Pet <slot>" without one, "unknown" for slot 0.
void flap_pet_name(const flap_t *f, int slot, char *out, size_t len);
// Name a pet; "" or the default name removes it. False if the slot or the name is invalid
// (31 bytes at most, no comma nor control character).
bool flap_rename_pet(flap_t *f, int slot, const char *name);
// pets[] -> "1:Luna,2:Milo", the inverse of flap_parse_pets.
void flap_format_pets(const flap_cfg_t *cfg, char *out, size_t len);
void flap_format_event(const flap_t *f, const flap_event_t *ev, char *out, size_t len);
double flap_battery_volts(uint8_t adc);
int flap_battery_pct(uint8_t adc);
// "1:Luna,2:Milo" -> pets[]. Returns false on a malformed entry or a bad slot.
bool flap_parse_pets(const char *spec, char pets[FLAP_MAX_PETS][FLAP_NAME_LEN]);
bool flap_parse_hhmm(const char *s, uint16_t *minutes);
