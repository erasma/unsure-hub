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

// The radio addresses heard so far, in the order of the bytes on air.
#define LISTEN_PEERS 8

typedef enum { LISTEN_ROLE_UNKNOWN, LISTEN_ROLE_FLAP, LISTEN_ROLE_HUB } listen_role_t;

typedef struct {
    uint8_t addr[8];
    uint8_t role;               // listen_role_t
    uint32_t frames;            // sent by this address
    int64_t last;               // when the last one was heard, as given to listen_parse
} listen_peer_t;

// What the frames heard so far have told. All zero before the first one.
typedef struct {
    listen_peer_t peer[LISTEN_PEERS];
    uint8_t count;              // addresses in peer; those heard when it is full are not kept
    bool cmd_pending;           // a hub sent a command the flap has not acknowledged yet
} listen_t;

typedef struct {
    listen_from_t from;
    const char *tag;            // debug log tag; "tx..." for the frames of the hub
    const uint8_t *payload;     // the whole frame if the sender is unknown
    size_t len;
    bool report;                // data frame of the flap, to decode
    bool new_hub;               // first frame heard from this hub: see listen_t.peer
    const uint8_t *src, *dst;   // radio addresses in the frame, as given to listen_parse; dst is
                                // NULL when the frame is not sent to a long address
} listen_frame_t;

// Reads a frame without its checksum, of the network pan, heard at time now.
listen_frame_t listen_parse(listen_t *l, const uint8_t *frame, size_t len, uint16_t pan, int64_t now);
// Whether a frame is sent by or to that address: what the log of one hub shows.
bool listen_involves(const listen_frame_t *f, const uint8_t addr[8]);
