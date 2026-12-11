// A small buffer to freeze specific frames heard in listening mode: a command of a hub, the
// report of the flap answering it, and the acknowledgement of that report (itself a short
// command, sent the same way as any other). A setting that reaches further than the command key
// (a curfew, say) needs these three kept whole, which the log cannot promise: its 60 lines fill
// up with the check-in cycle (online, resync) every few seconds, and even this buffer must
// tolerate the other hub's own ordinary commands (acknowledging the flap's other reports,
// polling its state) arriving between the three frames of interest.
//
// Plain C without any ESP-IDF dependency, so it is also unit tested on the host
// (test/test_capture.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAPTURE_FRAMES     16
#define CAPTURE_FRAME_MAX  90   // longer than any frame of this protocol seen so far

typedef struct {
    char tag[12];                        // without its trailing space, e.g. "txcmd"
    uint8_t bytes[CAPTURE_FRAME_MAX];
    size_t len;
    int64_t at;
} capture_frame_t;

typedef struct {
    bool armed;
    uint8_t count;
    capture_frame_t frames[CAPTURE_FRAMES];
} capture_t;

// Starts a capture, clearing any frames of a previous one.
void capture_arm(capture_t *c);
// Clears a capture and stops it.
void capture_clear(capture_t *c);
// Keeps a frame if a capture is armed and there is room. Only a command of a hub ("txcmd") and
// a report of the flap ("data") are kept, the acknowledgement of a report being itself a
// command, sent the same way: the rest is the noise of the check-in cycle, repeating every few
// seconds, and would fill the buffer before the frames of interest arrive. Stops itself once
// full. Starts over, kept frames dropped, if a frame of a different session arrives: a session
// often rotates before a command reaching further than the command key is answered.
void capture_add(capture_t *c, const char *tag, const uint8_t *bytes, size_t len, int64_t at);
