// Listening mode: the flap talks to another hub. Its frames and those of that hub are told
// apart here, to be logged like the ones this hub receives and sends.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_listen.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    LISTEN_IGNORED,    // another network, a radio acknowledgement or a frame too short
    LISTEN_FLAP,       // sent by the flap
    LISTEN_HUB,        // sent by the other hub
    LISTEN_UNKNOWN,    // of the network, but its sender cannot be told yet
} listen_from_t;

// What the frames heard so far have told. All zero before the first one.
typedef struct {
    uint8_t flap[8], hub[8];    // radio addresses, in the order of the bytes on air
    bool has_flap, has_hub;
    bool cmd_pending;           // the hub sent a command the flap has not acknowledged yet
} listen_t;

typedef struct {
    listen_from_t from;
    const char *tag;            // debug log tag; "tx..." for the frames of the hub
    const uint8_t *payload;     // the whole frame if the sender is unknown
    size_t len;
    bool report;                // data frame of the flap, to decode
    bool new_hub;               // first frame heard from this hub: see listen_t.hub
} listen_frame_t;

// Reads a frame without its checksum, of the network pan.
listen_frame_t listen_parse(listen_t *l, const uint8_t *frame, size_t len, uint16_t pan);
