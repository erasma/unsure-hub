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
#define REC_TARGET_LEN   7       // chip number and chip type, or the flap itself
#define REC_KEY_LEN      25      // keystream bytes of a setting command; 0..3 and 5 unused

// value of a setting of the flap (its lock) or of a chip (its access)
#define REC_KEEP_IN      0x03
#define REC_LOCKED       0x04     // from PetHubLocal
#define REC_KEEP_OUT     0x05
#define REC_UNLOCKED     0x06
#define REC_OUTDOOR      0x02
#define REC_INDOOR       0x03     // as REC_KEEP_IN
// a chip also takes REC_KEEP_OUT and REC_LOCKED: never seen from another hub, tried from
// this one

// direction of a passage
#define REC_WENT_OUT     0x0000
#define REC_CAME_IN      0x0101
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

typedef struct {
    uint8_t target[REC_TARGET_LEN];
    uint8_t value;
    uint8_t place;              // of the chip in the memory of the flap, 0 for the flap
    uint8_t end;                // REC_FLAP_END for the flap, 0 for a chip
    uint16_t number;            // of the command, or of the record of the report
} rec_setting_t;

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
} rec_learn_t;

// A report of the flap heard at utc (seconds since 1970).
void rec_hear_report(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc);
// A command of the other hub heard at utc. True if it completes the key of its session,
// then stored in key: it takes a setting command, the report of the flap answering it and
// the acknowledgement of that report.
bool rec_hear_command(rec_learn_t *l, const uint8_t *b, size_t n, int64_t utc, rec_key_t *key);

// The setting of a command to the flap. False for any other frame or another session.
bool rec_read_command(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out);
// The setting a report of the flap starts with. False for any other frame or another session.
bool rec_read_report(const rec_key_t *key, const uint8_t *b, size_t n, rec_setting_t *out);
// The command applying a setting, made at utc. Byte 1, its sequence number, is left to zero.
void rec_build(const rec_key_t *key, const rec_setting_t *s, int64_t utc, uint8_t out[REC_SETTING_LEN]);

// The command asking the flap for its memory. It answers with the record of a setting per
// place, from place 0, and sends the next one once the previous one is acknowledged.
void rec_build_list_request(const rec_key_t *key, uint16_t number, int64_t utc, uint8_t out[REC_REQUEST_LEN]);
// The command acknowledging the record of a setting of that number.
void rec_build_ack(const rec_key_t *key, uint16_t record, int64_t utc, uint8_t out[REC_ACK_LEN]);
// The first answer to the request of that number: its acknowledgement, then the record of
// place 0, of which the key only gives the number, stored in record.
bool rec_read_answer(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number, uint16_t *record);
// Whether a report only acknowledges the setting command of that number: all the flap
// answers to a setting which changes nothing.
bool rec_read_ack(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t number);
// The type of the first record of a report, -1 if it cannot be read.
int rec_report_type(const rec_key_t *key, const uint8_t *b, size_t n);
// The direction of the passage a report starts with, its bytes 23..24: REC_WENT_OUT,
// REC_CAME_IN, or another value when no pet went through. -1 if the report does not start
// with a passage of the session of the key.
int rec_read_direction(const rec_key_t *key, const uint8_t *b, size_t n);
// The battery voltage a report starts with. False for any other report or another session.
bool rec_read_battery(const rec_key_t *key, const uint8_t *b, size_t n, uint16_t *millivolts);

// The time as the flap writes it: little endian year-2000:6, month:4, day:5, hour:5,
// minute:6, second:6, in UTC.
void rec_pack_time(int64_t utc, uint8_t out[4]);
