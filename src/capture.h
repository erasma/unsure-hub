// A small buffer to freeze specific frames heard in listening mode: a command of a hub, the
// report of the flap answering it, and the acknowledgement of that report (itself a short
// command, sent the same way as any other). A setting that reaches further than the command key
// (a curfew, say) needs these three kept whole, which the log cannot promise: its 60 lines fill
// up with the check-in cycle (online, resync) every few seconds, and even this buffer must
// tolerate the other hub's own ordinary commands (acknowledging the flap's other reports,
// polling its state) arriving between the three frames of interest.
//
// The same buffer also keeps key announcements (txkey/rxkey) and any unrecognised frame
// ("unknown"/"raw"/"txunknown"), so a late key or an offline key history can still open them, along
// with the raw wire bytes, addresses and RSSI of every kept frame.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_capture.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAPTURE_FRAMES     32
#define CAPTURE_FRAME_MAX  127  // an 802.15.4 MAC payload is at most 127 bytes

// Flags of capture_frame_t: which pieces of metadata were present when it was kept.
#define CAPTURE_HAS_SRC    1u
#define CAPTURE_HAS_DST    2u
#define CAPTURE_HAS_WIRE   4u

typedef struct {
    char tag[12];                        // without its trailing space, e.g. "txcmd"
    uint8_t bytes[CAPTURE_FRAME_MAX];    // plaintext when decrypted, raw payload otherwise
    uint8_t wire[CAPTURE_FRAME_MAX];     // original on-air payload when bytes are decrypted
    uint8_t src[8];
    uint8_t dst[8];
    uint8_t len;
    uint8_t wire_len;
    int8_t rssi;
    uint8_t flags;
    int64_t at;
} capture_frame_t;

typedef struct {
    bool armed;
    bool has_session;
    uint8_t session[2];
    uint8_t count;
    capture_frame_t frames[CAPTURE_FRAMES];
} capture_t;

// Starts a capture, clearing any frames of a previous one.
void capture_arm(capture_t *c);
// Keeps the capture armed without dropping what it already holds.
void capture_resume(capture_t *c);
// Clears a capture and stops it.
void capture_clear(capture_t *c);
// Keeps a frame if a capture is armed. A command of a hub ("txcmd"), a report of the flap
// ("data"), key announcements ("txkey"/"rxkey") and unrecognised frames ("unknown"/"raw"/
// "txunknown") are kept; the rest is the noise of the check-in cycle, repeating every few seconds,
// and would fill the buffer before the frames of interest arrive. The window rolls over once full,
// keeping the most recent frames. When a session changes, frames of the old session ("txcmd"/"data")
// are dropped while key announcements and unrecognised frames are preserved.
void capture_add(capture_t *c, const char *tag, const uint8_t *bytes, size_t len, int64_t at);
// Like capture_add, and also keeps the original wire payload and address/RSSI metadata.
void capture_add_ex(capture_t *c, const char *tag, const uint8_t *bytes, size_t len,
                    const uint8_t *wire, size_t wire_len, const uint8_t *src, const uint8_t *dst,
                    int rssi, int64_t at);
