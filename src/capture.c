#include "capture.h"

#include <stdio.h>
#include <string.h>

void capture_arm(capture_t *c)
{
    memset(c, 0, sizeof *c);
    c->armed = true;
}

void capture_clear(capture_t *c)
{
    memset(c, 0, sizeof *c);
}

// The tags of listen.c carry a trailing space, meant for the log. A command of the other hub
// and the acknowledgement of a report are both "txcmd " (the acknowledgement is itself a short
// command, sent the same way): the length tells them apart later. "txcmd-ack " is only the
// radio-level acknowledgement of either one, a few bytes with nothing to read, so it is not
// worth a slot.
static bool wanted(const char *tag)
{
    return !strcmp(tag, "txcmd ") || !strcmp(tag, "data ");
}

// The session a frame is of, as the frames of the flap give it: a command of a hub carries it
// XORed with 07.
static void session_of(bool from_hub, const uint8_t *bytes, uint8_t hdr[2])
{
    hdr[0] = from_hub ? (uint8_t)(bytes[2] ^ 0x07) : bytes[2];
    hdr[1] = bytes[3];
}

void capture_add(capture_t *c, const char *tag, const uint8_t *bytes, size_t len, int64_t at)
{
    if (!c->armed || !wanted(tag) || len < 4) return;
    if (c->count) {
        uint8_t hdr[2], first_hdr[2];
        session_of(!strcmp(tag, "txcmd "), bytes, hdr);
        session_of(!strcmp(c->frames[0].tag, "txcmd"), c->frames[0].bytes, first_hdr);
        if (hdr[0] != first_hdr[0] || hdr[1] != first_hdr[1]) {
            // the session changed before a solve could be attempted: start over with this
            // frame, since nothing already kept can match it any longer
            memset(c, 0, sizeof *c);
            c->armed = true;
        }
    }
    if (c->count >= CAPTURE_FRAMES) return;
    capture_frame_t *f = &c->frames[c->count++];
    snprintf(f->tag, sizeof f->tag, "%s", tag);
    size_t trimmed = strlen(f->tag);
    if (trimmed && f->tag[trimmed - 1] == ' ') f->tag[trimmed - 1] = '\0';
    if (len > CAPTURE_FRAME_MAX) len = CAPTURE_FRAME_MAX;
    memcpy(f->bytes, bytes, len);
    f->len = len;
    f->at = at;
    if (c->count >= CAPTURE_FRAMES) c->armed = false;
}
