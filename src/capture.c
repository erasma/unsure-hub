#include "capture.h"

#include <stdio.h>
#include <string.h>

void capture_arm(capture_t *c)
{
    memset(c, 0, sizeof *c);
    c->armed = true;
}

void capture_resume(capture_t *c)
{
    c->armed = true;
}

void capture_clear(capture_t *c)
{
    memset(c, 0, sizeof *c);
}

// Frames carrying the session in bytes[2..3] of the synthetic plaintext. A command of the other
// hub carries it XORed with 07; a report of the flap carries it unmodified. Ordinary traffic of
// one session, and a command/report/ack triplet, belongs to the session; key announcements and
// undecrypted 0x17 frames do not carry a readable session and survive a rotation.
static bool is_session_tag(const char *tag)
{
    return !strcmp(tag, "txcmd") || !strcmp(tag, "data");
}

// The tags of listen.c carry a trailing space, meant for the log. "txcmd-ack " is only the
// radio-level acknowledgement of either one, a few bytes with nothing to read, so it is not
// worth a slot. Unknown frames are kept whatever their opcode: a late 0x0E key notice or a
// retained key may decrypt them offline, and the short unknown frames seen live are exactly
// the kind of traffic worth keeping while the dialect is still being worked out.
static bool wanted(const char *tag, const uint8_t *bytes, size_t len)
{
    if (!strcmp(tag, "txcmd") || !strcmp(tag, "data")) return true;
    if (!strcmp(tag, "txkey") || !strcmp(tag, "rxkey")) return len > 0;
    if (!strcmp(tag, "unknown") || !strcmp(tag, "raw") || !strcmp(tag, "txunknown"))
        return len > 0 && bytes;
    return false;
}

// The session a frame is of, as the frames of the flap give it: a command of a hub carries it
// XORed with 07. Only meaningful for is_session_tag() frames with at least 4 bytes.
static void session_of(bool from_hub, const uint8_t *bytes, uint8_t hdr[2])
{
    hdr[0] = from_hub ? (uint8_t)(bytes[2] ^ 0x07) : bytes[2];
    hdr[1] = bytes[3];
}

static bool frame_is_session(const capture_frame_t *f)
{
    return is_session_tag(f->tag);
}

static void drop_old_session(capture_t *c)
{
    uint8_t out = 0;
    for (uint8_t i = 0; i < c->count; i++) {
        if (!frame_is_session(&c->frames[i])) {
            if (out != i) c->frames[out] = c->frames[i];
            out++;
        }
    }
    c->count = out;
}

void capture_add_ex(capture_t *c, const char *tag, const uint8_t *bytes, size_t len,
                    const uint8_t *wire, size_t wire_len, const uint8_t *src, const uint8_t *dst,
                    int rssi, int64_t at)
{
    // Log tags carry a trailing space; the stored tag does not, so that flap_solve_further()
    // and callers keep comparing plain names.
    char name[12];
    snprintf(name, sizeof name, "%s", tag ? tag : "");
    size_t nl = strlen(name);
    if (nl && name[nl - 1] == ' ') name[nl - 1] = '\0';
    if (!c->armed || !bytes || !wanted(name, bytes, len)) return;
    bool session_frame = is_session_tag(name);
    if (session_frame) {
        if (len < 4) return;
        uint8_t hdr[2];
        session_of(!strcmp(name, "txcmd"), bytes, hdr);
        if (!c->has_session) {
            c->has_session = true;
            c->session[0] = hdr[0];
            c->session[1] = hdr[1];
        } else if (hdr[0] != c->session[0] || hdr[1] != c->session[1]) {
            // The session rotated: keep key announcements and undecrypted frames from the old
            // session (they may still be needed to decode what was missed), drop old commands
            // and reports, and start collecting the new session.
            drop_old_session(c);
            c->session[0] = hdr[0];
            c->session[1] = hdr[1];
        }
    }
    capture_frame_t *f;
    if (c->count < CAPTURE_FRAMES) {
        f = &c->frames[c->count++];
    } else {
        // Keep the most recent frames: a long check-in or a memory read can fill all
        // slots with ordinary traffic, and the setting command worth solving may come
        // much later. The triplet command/report/ack is short enough to fit in a
        // rolling window of the last CAPTURE_FRAMES frames.
        memmove(&c->frames[0], &c->frames[1],
                (CAPTURE_FRAMES - 1) * sizeof(c->frames[0]));
        f = &c->frames[CAPTURE_FRAMES - 1];
    }
    memset(f, 0, sizeof *f);
    snprintf(f->tag, sizeof f->tag, "%s", name);
    if (len > CAPTURE_FRAME_MAX) len = CAPTURE_FRAME_MAX;
    memcpy(f->bytes, bytes, len);
    f->len = (uint8_t)len;
    if (wire && wire_len) {
        if (wire_len > CAPTURE_FRAME_MAX) wire_len = CAPTURE_FRAME_MAX;
        memcpy(f->wire, wire, wire_len);
        f->wire_len = (uint8_t)wire_len;
        f->flags |= CAPTURE_HAS_WIRE;
    }
    if (src) {
        memcpy(f->src, src, 8);
        f->flags |= CAPTURE_HAS_SRC;
    }
    if (dst) {
        memcpy(f->dst, dst, 8);
        f->flags |= CAPTURE_HAS_DST;
    }
    f->rssi = (int8_t)rssi;
    f->at = at;
}

void capture_add(capture_t *c, const char *tag, const uint8_t *bytes, size_t len, int64_t at)
{
    capture_add_ex(c, tag, bytes, len, NULL, 0, NULL, NULL, 0, at);
}
