// Services of the radio side (main.c) used by the embedded bridge.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Install the session keystream used to encrypt commands.
void hub_set_key(const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12);
// Queue "write reg 36" for the next flap check-in. False if no session key is set, or in
// listening mode.
bool hub_queue_lock(uint8_t mode);
// Queue a one byte register write. False if no key is set, a command is still waiting, or
// in listening mode.
bool hub_queue_write(uint16_t reg, uint8_t value);
// Forget the session key.
void hub_clear_key(void);
// Queue a command made with record.h, sent as the reply to the next check-in. False if a
// command is still waiting, or in listening mode. A background command gives way to the
// next one, and its progress is not reported to the bridge.
bool hub_queue_record(const uint8_t *frame, size_t n, bool background);
// Text log line, kept for the status page.
void hub_log_str(const char *ev, const char *t);

typedef struct {
    bool started;
    uint8_t channel;
    int8_t last_rssi;                // meaningful once a frame was received
    uint32_t frames, dropped;        // received
    uint32_t tx_done, tx_failed;     // sent
    int32_t last_tx_us;              // time taken by the last transmission
} hub_radio_t;

// State and counters of the 802.15.4 radio.
void hub_get_radio(hub_radio_t *out);

// Listening mode, kept across restarts: the hub sends nothing, and logs the exchanges of
// the flap with another hub.
void hub_set_listening(bool on);
bool hub_listening(void);
