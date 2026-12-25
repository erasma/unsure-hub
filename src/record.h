// The records of some flaps (see "Records" in docs/PROTOCOL.md): the settings sent to the
// flap, the key of a session needed to send them, learnt while listening to another hub, and
// what that key reads in the reports of the flap.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_record.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REC_SETTING_LEN  25      // a setting command
#define REC_ACK_LEN      18      // the command acknowledging a record of the flap
#define REC_REQUEST_LEN  18      // the command asking the flap for its memory
#define REC_LIST_LEN     26      // a report holding one record of that memory
#define REC_BARE_ACK_LEN 19      // a report which only acknowledges a command
#define REC_PLACES       32      // chips the flap can hold, from place 1; place 0 is itself
#define REC_PASSAGE      0x13    // type of the record of a passage
// types of the other records the official hub and the flap exchange (see "Records" and
// "Pairing and deleting a pet" in docs/PROTOCOL.md)
#define REC_TIME         0x07    // command, data 00 00 00 00 03: what the hub sends after a change
#define REC_REGISTER     0x09    // command, data 0b f4 01 00 00 seen; the flap echoes it
#define REC_CURFEW       0x12    // command and echo, 4 entries of start, end, state
#define REC_CURFEW_LEN   59      // the command above: header, 8 unread bytes, 4 entries of 9
#define REC_CURFEW_ENTRIES 4
#define REC_CURFEW_ENTRY_LEN 9
#define REC_LEARNT       0x16    // sent by the flap when a pet is added with its button
#define REC_TIME_LEN     20      // the command above
#define REC_TARGET_LEN   7       // chip number and chip type, or the flap itself
#define REC_KEY_LEN      25      // keystream bytes of a setting command; 0..3 and 5 unused

// value of a setting of the flap (its lock) or of a chip (its access)
#define REC_KEEP_IN      0x03
#define REC_LOCKED       0x04     // from PetHubLocal
#define REC_KEEP_OUT     0x05
#define REC_UNLOCKED     0x06
#define REC_OUTDOOR      0x02
#define REC_INDOOR       0x03     // as REC_KEEP_IN
// the value of the setting which removes a chip from the memory of the flap, as the official hub
// writes it. Only the XOR of this byte and the last one (0) was read in three captures: it is
// 0x19, taken as the value with a last byte of 0 like any setting of a chip. Sent from this hub
// for the chip of a pet on 2026-12-08, the flap reported the setting with that value, and the
// chip was learnt again when the button of the flap added it back
#define REC_DELETED      0x19
// a chip also takes REC_KEEP_OUT and REC_LOCKED: never seen from another hub, tried from
// this one

// direction of a passage
#define REC_WENT_OUT     0x0000
#define REC_CAME_IN      0x0101
// a pet read at the flap which did not go through: looking out, or kept in
#define REC_STAYED_IN    0x0200
// looking in, or kept out
#define REC_STAYED_OUT   0x0201
#define REC_NO_CHIP      0x02     // its low byte in every record seen without a chip

// the target of the settings of the flap itself, and the byte ending them
extern const uint8_t REC_FLAP[REC_TARGET_LEN];
#define REC_FLAP_END     0x02

typedef struct {
    uint8_t valid;
    uint8_t hdr[2];             // session, as in the frames of the flap
    uint8_t raw5;               // byte 5, the same in every frame of the session
    uint8_t k[REC_KEY_LEN];     // keystream
    uint16_t number;            // of the latest setting command heard or sent
} rec_key_t;

// A key reaching further than a setting's, for a command captured on purpose (a curfew, say):
// never saved, since a session does not survive a reboot any better once this is known. 90
// covers a curfew (59 bytes long) with margin for a longer command not met yet.
#define REC_DEEP_KEY_LEN 90
typedef struct {
    uint8_t valid;
    uint8_t hdr[2];
    uint8_t raw5;
    uint8_t k[REC_DEEP_KEY_LEN];
    uint8_t reach;              // bytes 4..reach-1 of k are known
    uint16_t number;
} rec_deep_key_t;

typedef struct {
    uint8_t target[REC_TARGET_LEN];
    uint8_t value;
    uint8_t place;              // of the chip in the memory of the flap, 0 for the flap
    uint8_t end;                // REC_FLAP_END for the flap, 0 for a chip
    uint16_t number;            // of the command, or of the record of the report
    int64_t time;               // written by the flap in the record of a report (UTC), 0 otherwise
} rec_setting_t;

// One of the four windows of a curfew command or echo. The start and end are packed times
// (see rec_pack_time), in UTC; the state is 03 when the window applies the keep-in lock and 06
// when the window is not in use.
typedef struct {
    uint8_t start[4];
    uint8_t end[4];
    uint8_t state;
    bool valid;
} rec_curfew_entry_t;

typedef struct {
    uint16_t number;
    int64_t time;               // creation time of the command in UTC, 0 if unreadable
    rec_curfew_entry_t entries[REC_CURFEW_ENTRIES];
} rec_curfew_t;

// What was heard of a change made through another hub. All zero before the first frame.
#define REC_REPORTS 3
typedef struct {
    uint8_t setting[REC_SETTING_LEN];
    int64_t setting_at;
    bool has_setting;
    struct {
        uint8_t b[REC_SETTING_LEN];     // the start of a report that followed the setting
        int64_t at;
        bool used;
    } reports[REC_REPORTS];
    unsigned next;
    struct {                    // what the setting command gives of the key, before it is solved
        bool valid;
        uint8_t k4, k6, k7;     // the bytes hiding the length, the length of the first record and its type
    } head;
} rec_learn_t;

// The first record of a report of the session of the setting command heard last, told without
// the key: a setting command is always a record of type 11, so it gives the bytes of the key
// which hide the length and the type of the first record of the reports of that session. This
// tells a passage from the echo of a setting, which no passage has to be made of.
#define REC_FIRST_PASSAGE 0
#define REC_FIRST_OTHER   1
// -1 if it is not a report of that session, or its first record is of an unknown kind.
int rec_first_record(const rec_learn_t *l, const uint8_t *b, size_t n);
// A report of the flap heard at utc (seconds since 1970).
void rec_hear_report(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc);
// A command of the other hub heard at utc. True if it completes the key of its session,
// then stored in key: it takes a setting command, the report of the flap answering it and
// the acknowledgement of that report.
bool rec_hear_command(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc, rec_key_t *key);

// Solves the keystream of a command reaching further than a plain setting (a curfew, say), from
// the command itself, the report of the flap answering it, and the hub's acknowledgement of
// that report: a capture made on purpose, of one command whose content need not be known, kept
// whole by the listening page (see capture.h) while nothing else may reach that far. Fills
// key->reach up to the command's own length, less one: the flap does not always echo a
// setting's very last data byte faithfully (see solve() in record.c), which is not assumed to
// hold for an unfamiliar command, so that byte is left out. True if every check this allows
// agrees; type, if not NULL, is set to the type of the command decoded along the way.
bool rec_solve_further(const uint8_t *s, size_t sn, int64_t s_at, const uint8_t *r, size_t rn, int64_t r_at,
                       const uint8_t *a, size_t an, int64_t a_at, rec_deep_key_t *key, uint8_t *type);

// The setting of a command to the flap. False for any other frame or another session.
bool rec_read_command(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out);
// The curfew command of the flap, with its four windows. The checksum covers the whole command,
// so this only succeeds when the key in use reaches all of it (the plain synthetic frames of the
// listening mode) or when it is the known keystream of the session.
bool rec_read_curfew(const rec_key_t *key, const uint8_t *b, size_t n, rec_curfew_t *out);
// The curfew a report of the flap stores, decoded from the full plaintext frame of the active
// path (already decrypted: no key, no XOR to apply). Walks the chain of records from byte 6, so
// both report shapes work: the echo of a curfew write, and the answer to a state request, an
// acknowledgement first. The start and end of each entry are then the 3 packed bytes of a curfew
// time (read them with rec_unpack_curfew_time), not the 4-byte date of rec_pack_time, and the
// 0x6b marker bytes of an entry are ignored as time. False if the frame is no report of the flap
// or holds no record of type REC_CURFEW; out is filled only on success.
bool rec_read_curfew_report(const uint8_t *b, size_t n, rec_curfew_t *out);
// The reverse of the 3-byte packed curfew time of a report's curfew record: the hour (0..23) and
// the minute (0..59) in UTC.
void rec_unpack_curfew_time(const uint8_t in[3], uint8_t *hour, uint8_t *minute);
// The setting a report of the flap starts with. False for any other frame or another session.
bool rec_read_report(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out);
// The command applying a setting, made at utc. Byte 1, its sequence number, is left to zero.
void rec_build(const rec_key_t *key, const rec_setting_t *s, int64_t utc, uint8_t out[REC_SETTING_LEN]);

// The command asking the flap for its memory. It answers with the record of a setting per
// place, from place 0, and sends the next one once the previous one is acknowledged.
void rec_build_list_request(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_REQUEST_LEN]);
// The command asking the flap for the state of that type (0b = what it says of itself, 0c = the
// battery...): the data are the type, 00 and ff as for the memory.
void rec_build_state_request(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t type,
                             uint8_t out[REC_REQUEST_LEN]);
// The command acknowledging the record of that number and type, as rec_build_ack does for a setting.
void rec_build_ack_of(const rec_key_t *key, uint16_t record, int64_t utc, uint8_t type, uint8_t out[REC_ACK_LEN]);
// The plain bytes of a report of the session as far as the key goes (bytes 4 up to REC_KEY_LEN);
// returns how many of them are in p, 0 if the frame is not a report of the session.
size_t rec_plain(const rec_key_t *key, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN]);
// The plain bytes of a command of the session (sent by a hub) as far as the key goes, whatever
// its own type or length: for a command no other function here recognizes. Returns how many of
// them are in p, 0 if the frame is not a command of the session.
size_t rec_plain_command(const rec_key_t *key, const uint8_t *b, size_t n, uint8_t p[REC_KEY_LEN]);
// The command acknowledging the record of a setting of that number.
void rec_build_ack(const rec_key_t *key, uint16_t record, int64_t utc, uint8_t out[REC_ACK_LEN]);
// The first answer to the request of that number: its acknowledgement, then the record of
// place 0, of which the key only gives the number, stored in record.
bool rec_read_answer(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number, uint16_t *record);
// Whether a report only acknowledges the setting command of that number: all the flap
// answers to a setting which changes nothing.
bool rec_read_ack(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number);
// The same for a command of another type, such as REC_TIME: the flap answers it with that
// acknowledgement, which names the type of the command.
bool rec_read_ack_of(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number, uint8_t type);
// The type of the first record of a report, -1 if it cannot be read.
int rec_report_type(const rec_key_t *key, const uint8_t *b, size_t n);
// The direction of the passage a report starts with, its bytes 23..24: REC_WENT_OUT,
// REC_CAME_IN, or another value when no pet went through. -1 if the report does not start
// with a passage of the session of the key.
int rec_read_direction(const rec_key_t *key, const uint8_t *b, size_t n);
// The battery voltage a report starts with. False for any other report or another session.
bool rec_read_battery(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t *millivolts);

// The command the official hub sends to the flap after a change of its time zone or of its
// curfew: a record of type REC_TIME whose data are 00 00 00 00 03. The meaning of the last byte
// is not known, and the time of the record is that of the hub, in UTC.
void rec_build_time(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_TIME_LEN]);

// A command the shape of a curfew write, to get an answer long enough for a capture
// (hub_capture) to solve the command key past byte 24 with rec_solve_further. Bytes 25..57 (the
// entries) are sent unencrypted, since the command key does not reach them: the flap decodes
// them with its own real keystream, so whatever it ends up storing there is not under control
// and not the four disabled windows chosen here -- this does not reliably clear the curfew, and
// the flap may instead reject the command outright if it checks the checksum, which is only
// correct for the keystream known here. Overwrites the current curfew of the flap either way.
void rec_build_curfew_clear(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_CURFEW_LEN]);

// One curfew window to write into a flap that keeps its own curfew (rec_build_curfew): the start
// and end as UTC hour and minute, and whether the flap is kept IN (true) inside it. Separate from
// rec_curfew_entry_t, which is what a report is read into.
typedef struct {
    uint8_t start_hour, start_min, end_hour, end_min;
    bool on;
} rec_curfew_win_t;

// The command writing these four windows into the flap (rec_curfew_win_t[REC_CURFEW_ENTRIES]).
// Bytes 25..57 are sent as plaintext: on the 0x17 path the flap stores the decrypted plaintext as
// it is (verified 2026-12-24), so the entries land verbatim. Bytes 4..24 use the session keystream.
void rec_build_curfew(const rec_key_t *key, uint16_t number, int64_t utc,
                      const rec_curfew_win_t wins[REC_CURFEW_ENTRIES], uint8_t out[REC_CURFEW_LEN]);

// The time as the flap writes it: little endian year-2000:6, month:4, day:5, hour:5,
// minute:6, second:6, in UTC.
void rec_pack_time(int64_t utc, uint8_t out[4]);
// The reverse: seconds since 1970 of a time packed that way, 0 if the bytes are no date.
int64_t rec_unpack_time(const uint8_t in[4]);
// The same as text "YYYY-MM-DD HH:MM:SS", false if the bytes are no date or out is too small.
bool rec_format_time(const uint8_t in[4], char *out, size_t outsz);
// The four windows as text for the log, false if out is too small.
bool rec_format_curfew(const rec_curfew_t *c, char *out, size_t outsz);
