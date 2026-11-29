#include "listen.h"

#include <string.h>

// frame control field: frame type, addressing modes
enum { MAC_BEACON = 0, MAC_DATA = 1, MAC_COMMAND = 3 };
enum { ADDR_NONE = 0, ADDR_SHORT = 2, ADDR_LONG = 3 };

typedef struct {
    unsigned type;
    const uint8_t *dst, *src;    // long addresses; dst is NULL for any other destination
    const uint8_t *payload;
    size_t len;
} mac_t;

// Reads the header of a frame of the network: the flap and its hub both send with their
// long address. False for any other frame.
static bool parse_mac(const uint8_t *d, size_t len, uint16_t pan, mac_t *m)
{
    if (len < 3) return false;
    unsigned fcf = d[0] | (d[1] << 8);
    unsigned dam = (fcf >> 10) & 3, sam = (fcf >> 14) & 3;
    bool compressed = (fcf & 0x40) != 0;    // no source network: that of the destination
    m->type = fcf & 7;
    if (m->type != MAC_BEACON && m->type != MAC_DATA && m->type != MAC_COMMAND) return false;
    if (sam != ADDR_LONG || (dam != ADDR_NONE && dam != ADDR_SHORT && dam != ADDR_LONG)) return false;
    size_t o = 3;
    int dst_pan = -1, src_pan = -1;
    m->dst = NULL;
    if (dam != ADDR_NONE) {
        size_t size = dam == ADDR_SHORT ? 2 : 8;
        if (o + 2 + size > len) return false;
        dst_pan = d[o] | (d[o + 1] << 8);
        if (dam == ADDR_LONG) m->dst = d + o + 2;
        o += 2 + size;
    }
    if (!compressed) {
        if (o + 2 > len) return false;
        src_pan = d[o] | (d[o + 1] << 8);
        o += 2;
    }
    if (o + 8 >= len) return false;    // at least one byte of payload
    m->src = d + o;
    m->payload = d + o + 8;
    m->len = len - o - 8;
    // the flap may look for its hub with the broadcast network
    return dst_pan == pan || src_pan == pan || (dst_pan == 0xffff && m->payload[0] == 0x07);
}

static bool is(bool known, const uint8_t *address, const uint8_t *other)
{
    return known && other && !memcmp(address, other, 8);
}

static listen_from_t sender(const listen_t *l, const mac_t *m)
{
    uint8_t op = m->payload[0];
    // messages only one side sends
    if (m->type == MAC_BEACON) return LISTEN_HUB;
    if (op == 0x07 || (m->type == MAC_COMMAND && op == 0x01)) return LISTEN_FLAP;
    if (m->type == MAC_COMMAND && op == 0x02) return LISTEN_HUB;
    if (m->type == MAC_DATA && (op == 0x08 || op == 0x13)) return LISTEN_FLAP;
    if (m->type == MAC_DATA && (op == 0x09 || op == 0x14)) return LISTEN_HUB;
    // the others (0x01, 0x02, 0x0a...) go both ways: the addresses tell
    if (is(l->has_hub, l->hub, m->src)) return LISTEN_HUB;
    if (is(l->has_flap, l->flap, m->src)) return LISTEN_FLAP;
    if (is(l->has_flap, l->flap, m->dst)) return LISTEN_HUB;
    if (is(l->has_hub, l->hub, m->dst)) return LISTEN_FLAP;
    return LISTEN_UNKNOWN;
}

// The tags of the frames this hub receives.
static const char *flap_tag(listen_t *l, const mac_t *m)
{
    uint8_t op = m->payload[0];
    if (op == 0x07) return "beaconreq ";
    if (m->type == MAC_COMMAND) return op == 0x01 ? "assoc " : "unknown ";
    switch (op) {
    case 0x01: return "data ";
    case 0x08: return "online ";
    case 0x0a: return "resync ";
    case 0x13: return "start ";
    case 0x02: {
        bool command = l->cmd_pending;
        l->cmd_pending = false;
        return command ? "txcmd-ack " : "ack ";
    }
    default: return "unknown ";
    }
}

// The frames this hub would send.
static const char *hub_tag(listen_t *l, const mac_t *m)
{
    uint8_t op = m->payload[0];
    if (m->type == MAC_BEACON) return "txbeacon ";
    if (m->type == MAC_COMMAND) return op == 0x02 ? "txassoc " : "txunknown ";
    switch (op) {
    case 0x01: l->cmd_pending = true; return "txcmd ";
    case 0x02: return "txack ";
    case 0x09: return "txwake ";     // stay awake, data pending
    case 0x0a: return "txsleep ";    // nothing to send
    case 0x14: return "txstart ";
    default: return "txunknown ";
    }
}

listen_frame_t listen_parse(listen_t *l, const uint8_t *frame, size_t len, uint16_t pan)
{
    listen_frame_t f = { .from = LISTEN_IGNORED };
    mac_t m;
    if (!parse_mac(frame, len, pan, &m)) return f;
    f.from = sender(l, &m);
    f.payload = m.payload;
    f.len = m.len;
    if (f.from == LISTEN_FLAP) {
        f.tag = flap_tag(l, &m);
        f.report = m.type == MAC_DATA && m.payload[0] == 0x01 && m.len > 2;
        memcpy(l->flap, m.src, 8);
        l->has_flap = true;
    } else if (f.from == LISTEN_HUB) {
        f.tag = hub_tag(l, &m);
        f.new_hub = !is(l->has_hub, l->hub, m.src);
        memcpy(l->hub, m.src, 8);
        l->has_hub = true;
    } else {
        f.tag = "raw ";    // nothing is lost: logged as heard
        f.payload = frame;
        f.len = len;
    }
    return f;
}
