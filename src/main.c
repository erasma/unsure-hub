// SureFlap Local Hub for ESP32-C5 (ESP-IDF v5.5+)
//
// Universal, NVS-configurable IEEE 802.15.4 / MiWi coordinator for SureFlap Microchip
// Pet Door / Cat Flap Connect on Channel 15 (PAN 0x3421).
//
// This file is the radio side. The protocol is decoded on board (flap.c) and published
// directly to MQTT / Home Assistant (bridge.c); settings are on the web interface
// (web_ui.c) and firmware updates use the ArduinoOTA protocol (ota.c).
//
// First boot (empty NVS):
//   Starts open Wi-Fi AP "SureFlap-hub" -> http://192.168.4.1/ to configure
//   Wi-Fi, MQTT and time zone (persisted in NVS across OTAs).

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_ieee802154.h"
#include "esp_coexist.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_task_wdt.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"

#include "bridge.h"
#include "cipher.h"
#include "debug_log.h"
#include "hub.h"
#include "hub_config.h"
#include <time.h>

#include "capture.h"
#include "listen.h"
#include "ota.h"
#include "status_led.h"
#include "web_ui.h"

#define HUB_PAN     0x3421
#define HUB_CHANNEL 15
// the flap misses a reply sent at once: it did not associate with 0 ms, it did with 3 ms
#define TX_DELAY_US 3000
// from the 0x09 which keeps the flap awake to the command, inside its ~200 ms window
#define COMMAND_DELAY_MS 15
// the flap checks in every 5 s: heard again after this long, it has connected anew
#define RECONNECT_US 120000000LL

static const char *TAG = "sureflap_hub";

typedef struct {
    uint8_t len;
    int8_t rssi;
    uint8_t d[127];
} rxf_t;

static QueueHandle_t q;
static volatile uint32_t dropped, total;
static volatile uint32_t short_frames, ignored_frames, key_frames, enc_ok, enc_fail;
static volatile bool wifi_up = false;
static int fails;
static RTC_NOINIT_ATTR volatile uint8_t fail5, fail5_magic;    // boots without Wi-Fi
static RTC_NOINIT_ATTR volatile uint8_t crumb[4];
static uint8_t prev_crumb[4];
static RTC_NOINIT_ATTR volatile uint8_t disc_last, disc_cnt;
static uint8_t prev_disc[2];

static uint8_t hub_mac[8] = { 0x80, 0x1f, 0x12, 0xff, 0xfe, 0x00, 0x01, 0x02 };
static volatile bool r154_started;
// Listening mode: the flap talks to another hub. Nothing is sent, not even the radio
// acknowledgements (promiscuous mode), and the frames of both are logged like our own.
static volatile bool listening;
static listen_t heard;
static portMUX_TYPE heard_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t listen_filter[8];     // the hub the log follows, while has_filter
static volatile bool has_filter;
static capture_t capture;            // guarded by heard_mux, like the rest of listening mode
static uint8_t capture_session[2];   // session of the last report heard, while listening
static bool capture_session_valid;   // guarded by heard_mux

// Active listening (hub_arm_inject): a short window during which the flap's own check-in, which
// every hub shares, is answered like outside listening mode, if something was queued meanwhile.
#define INJECT_WINDOW_US (20 * 1000000LL)
static volatile int64_t inject_until_us;

void hub_arm_inject(void)
{
    inject_until_us = esp_timer_get_time() + INJECT_WINDOW_US;
}

static bool inject_active(void)
{
    int64_t until = inject_until_us;
    return until != 0 && esp_timer_get_time() < until;
}

static volatile bool dev_online;
static volatile int64_t last_beacon_us;

static volatile uint32_t tx_ok, tx_fail;
static volatile int last_tx_err;   // esp_ieee802154_transmit_failed reason
static volatile int last_tx_ret;   // synchronous esp_ieee802154_transmit return code
static volatile int64_t tx_start_us;
static volatile int32_t tx_us;    // from the last transmit request to its completion
static volatile int8_t last_rssi;
static uint8_t hub_seq, hub_txseq, dev_ctr;

// Per-session XOR keystream of the register frames.
// Set by the embedded bridge (flap.c) once verified.
static portMUX_TYPE cmd_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t sess_hdr[2] = { 0x00, 0x00 };
static uint8_t sess_k[12]  = { 0 };
static uint8_t sess_chk12  = 0x00;
static bool sess_valid = false;

// Outbound command queue (delivered on the flap's next 0x08 check-in after 0x09 stay-awake)
static uint8_t cmd_buf[64];
static int cmd_len = 0;
static int cmd_retries = 0;
static bool cmd_waiting_ack = false;
// a command of record.h: sent as the reply to the check-in itself, as an official hub does
static bool cmd_direct = false;
// reading the flap: gives way to any other command, and its progress is not reported
static bool cmd_background = false;

// Security keys of the new 0x17 (ChaCha20) dialect, keyed by the flap's long address.
// The hub announces a key with a 0x0E frame; every flap report/command in that session is
// encrypted with ChaCha20(SecretKey, SecurityKey[0..11], counter = frame seq).
#define HUB_KEY_RING 64
#define HUB_KEY_VERSION 2
#define HUB_KEY_SLOT_BYTES (1 + 8 + 16 + 32)
#define HUB_KEY_BLOB_BYTES (2 + HUB_KEY_RING * HUB_KEY_SLOT_BYTES)
typedef struct {
    bool used;
    uint8_t flap[8];
    uint8_t sk[16];
    uint8_t key32[32];
} hub_key_t;
// Oldest to newest: hub_key_learn() appends, evicting the oldest when full, so decryption tries
// the newest key first and TX always uses the newest key of the flap.
static hub_key_t key_ring[HUB_KEY_RING];
static uint8_t key_count;
static portMUX_TYPE key_mux = portMUX_INITIALIZER_UNLOCKED;

// Recently heard hub sequence numbers and those of frames this board sent. When the flap
// acknowledges a seq (0x02 PACKET_DATA_ACK or 0x03 PACKET_ACK), a missing entry means the frame
// did not reach this board's log. A matching 0x17 entry which failed to decrypt is a key miss
// even though the wire frame itself was heard. Only frames the flap could be acknowledging (hub
// traffic and this board's own transmissions) are recorded, never the flap's own reports.
#define SEQ_HISTORY 64
typedef struct {
    int64_t us;
    uint8_t seq;
    uint8_t type;
    bool ok;
    bool own;
} seq_seen_t;
static seq_seen_t seq_seen[SEQ_HISTORY];
static int seq_seen_next;
static portMUX_TYPE seq_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t miss_last_seq;
static int64_t miss_last_us;

static void seq_seen_note(uint8_t seq, uint8_t type, bool ok, bool own)
{
    taskENTER_CRITICAL(&seq_mux);
    seq_seen_t *s = &seq_seen[seq_seen_next];
    s->us = esp_timer_get_time();
    s->seq = seq;
    s->type = type;
    s->ok = ok;
    s->own = own;
    seq_seen_next = (seq_seen_next + 1) % SEQ_HISTORY;
    taskEXIT_CRITICAL(&seq_mux);
}

// Called for a flap PACKET_DATA_ACK (0x02) or PACKET_ACK (0x03) whose acknowledged seq is p[2].
// It is a diagnostic: the flap ACKs every hub frame it hears, so an ACK without a matching heard
// (or own transmitted) frame, or with a matching 0x17 that failed to decrypt, exposes a missed
// key/frame. Repeated retries of the same ACK are logged once per two seconds.
static void key_miss_check(const uint8_t *p, int n)
{
    if (!p || n <= 3) return;
    uint8_t ack = p[2];
    int64_t now = esp_timer_get_time();
    bool found_ok = false, found_fail = false;
    int64_t newest_us = 0;
    taskENTER_CRITICAL(&seq_mux);
    for (int i = 0; i < SEQ_HISTORY; i++) {
        if (!seq_seen[i].us) continue;
        int64_t age = now - seq_seen[i].us;
        if (age < 0 || age > 60LL * 1000000LL) continue;
        if (seq_seen[i].seq != ack) continue;
        if (seq_seen[i].us <= newest_us) continue;
        newest_us = seq_seen[i].us;
        found_ok = seq_seen[i].ok;
        found_fail = !seq_seen[i].ok;
    }
    bool recent = miss_last_seq == ack && now - miss_last_us < 2LL * 1000000LL;
    if (found_ok || recent) {
        taskEXIT_CRITICAL(&seq_mux);
        return;
    }
    miss_last_seq = ack;
    miss_last_us = now;
    taskEXIT_CRITICAL(&seq_mux);
    char t[64];
    if (found_fail)
        snprintf(t, sizeof t, "flap acked hub seq %02x, decrypt failed", ack);
    else
        snprintf(t, sizeof t, "flap acked hub seq %02x, frame not heard", ack);
    hub_log_str("keymiss ", t);
}

static void hub_keys_save(void);

// The ring survives a reboot so listening mode can decrypt a session before the hub repeats its
// 0x0e key. Version 1 held 8 slots after a one-byte version; version 2 holds a count followed
// by HUB_KEY_RING slots. Version 1 is loaded (and migrated on the next save) so an OTA keeps the
// key already learned under the old firmware.
static bool hub_keys_load(void)
{
    uint8_t *key_blob = malloc(HUB_KEY_BLOB_BYTES);
    if (!key_blob) return false;
    nvs_handle_t h;
    size_t len = HUB_KEY_BLOB_BYTES;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        free(key_blob);
        return false;
    }
    esp_err_t err = nvs_get_blob(h, "keys", key_blob, &len);
    nvs_close(h);
    if (err != ESP_OK || len < 1) {
        free(key_blob);
        return false;
    }

    memset(key_ring, 0, sizeof key_ring);
    key_count = 0;
    bool old_v1 = false;
    bool any = false;
    taskENTER_CRITICAL(&key_mux);
    if (key_blob[0] == HUB_KEY_VERSION && len == HUB_KEY_BLOB_BYTES) {
        unsigned n = key_blob[1];
        if (n > HUB_KEY_RING) n = HUB_KEY_RING;
        for (unsigned i = 0; i < n; i++) {
            const uint8_t *p = key_blob + 2 + i * HUB_KEY_SLOT_BYTES;
            if (!p[0]) continue;
            hub_key_t *k = &key_ring[key_count++];
            k->used = true;
            memcpy(k->flap, p + 1, 8);
            memcpy(k->sk, p + 9, 16);
            memcpy(k->key32, p + 25, 32);
        }
        any = key_count > 0;
    } else if (key_blob[0] == 1 && len >= 1 && (len - 1) % HUB_KEY_SLOT_BYTES == 0) {
        unsigned old_slots = (unsigned)((len - 1) / HUB_KEY_SLOT_BYTES);
        if (old_slots > HUB_KEY_RING) old_slots = HUB_KEY_RING;
        for (unsigned i = 0; i < old_slots; i++) {
            const uint8_t *p = key_blob + 1 + i * HUB_KEY_SLOT_BYTES;
            if (!p[0]) continue;
            hub_key_t *k = &key_ring[key_count++];
            k->used = true;
            memcpy(k->flap, p + 1, 8);
            memcpy(k->sk, p + 9, 16);
            memcpy(k->key32, p + 25, 32);
        }
        any = key_count > 0;
        old_v1 = any;
    } else {
        // old version 1 blob with ring size mismatch, or unrecognised layout
        key_count = 0;
    }
    taskEXIT_CRITICAL(&key_mux);
    free(key_blob);
    if (old_v1) hub_keys_save(); // migrate to v2 immediately
    return any;
}

static void hub_keys_save(void)
{
    uint8_t *key_blob = malloc(HUB_KEY_BLOB_BYTES);
    if (!key_blob) {
        hub_log_str("key-save ", "failed: no memory");
        hub_heap_watch("keysave");
        return;
    }
    memset(key_blob, 0, HUB_KEY_BLOB_BYTES);
    key_blob[0] = HUB_KEY_VERSION;
    taskENTER_CRITICAL(&key_mux);
    unsigned n = key_count;
    if (n > HUB_KEY_RING) n = HUB_KEY_RING;
    key_blob[1] = (uint8_t)n;
    for (unsigned i = 0; i < n; i++) {
        uint8_t *p = key_blob + 2 + i * HUB_KEY_SLOT_BYTES;
        p[0] = 1;
        memcpy(p + 1, key_ring[i].flap, 8);
        memcpy(p + 9, key_ring[i].sk, 16);
        memcpy(p + 25, key_ring[i].key32, 32);
    }
    taskEXIT_CRITICAL(&key_mux);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        free(key_blob);
        char t[64];
        snprintf(t, sizeof t, "failed: nvs open %d", (int)err);
        hub_log_str("key-save ", t);
        hub_heap_watch("keysave");
        return;
    }
    err = nvs_set_blob(h, "keys", key_blob, HUB_KEY_BLOB_BYTES);
    esp_err_t cerr = nvs_commit(h);
    nvs_close(h);
    free(key_blob);
    if (err != ESP_OK || cerr != ESP_OK) {
        char t[64];
        snprintf(t, sizeof t, "failed: set %d commit %d", (int)err, (int)cerr);
        hub_log_str("key-save ", t);
    }
    hub_heap_watch("keysave");
}

// Learns a key. True when it was not already in the ring (so old undecryptable frames may now
// be recoverable), false when it was already known and merely moved to newest.
static bool hub_key_learn(const uint8_t flap[8], const uint8_t sk[16])
{
    uint8_t k32[32];
    cipher_secret_key(flap, k32);
    bool changed = false, added = false;
    taskENTER_CRITICAL(&key_mux);
    int found = -1;
    for (int i = 0; i < (int)key_count; i++) {
        if (key_ring[i].used && !memcmp(key_ring[i].flap, flap, 8) &&
            !memcmp(key_ring[i].sk, sk, 16)) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        // Already known: move it to newest so repeated announcements do not lose its place
        // and a re-announced old key does not cause a save when already newest.
        if (found != (int)key_count - 1) {
            hub_key_t tmp = key_ring[found];
            memmove(&key_ring[found], &key_ring[found + 1],
                    (size_t)(key_count - found - 1) * sizeof(key_ring[0]));
            key_ring[key_count - 1] = tmp;
            changed = true;
        }
    } else {
        if (key_count >= HUB_KEY_RING) {
            memmove(&key_ring[0], &key_ring[1],
                    (HUB_KEY_RING - 1) * sizeof(key_ring[0]));
            key_count = HUB_KEY_RING - 1;
        }
        hub_key_t *k = &key_ring[key_count++];
        k->used = true;
        memcpy(k->flap, flap, 8);
        memcpy(k->sk, sk, 16);
        memcpy(k->key32, k32, 32);
        changed = true;
        added = true;
    }
    taskEXIT_CRITICAL(&key_mux);
    if (changed) hub_keys_save();
    return added;
}

static bool hub_key_get(const uint8_t flap[8], uint8_t sk[16], uint8_t key32[32])
{
    if (!flap) return false;
    bool ok = false;
    taskENTER_CRITICAL(&key_mux);
    for (int i = (int)key_count - 1; i >= 0; i--) {
        if (key_ring[i].used && !memcmp(key_ring[i].flap, flap, 8)) {
            memcpy(sk, key_ring[i].sk, 16);
            memcpy(key32, key_ring[i].key32, 32);
            ok = true;
            break;
        }
    }
    taskEXIT_CRITICAL(&key_mux);
    return ok;
}

// Learns a 0x0E PACKET_ENCRYPTION_KEY payload: {0x0e, seq, key[0..15] ^ scramble}.
static bool hub_key_learn_frame(const uint8_t flap[8], const uint8_t *p, int n)
{
    if (!flap || n < 18 || p[0] != 0x0e) return false;
    static const char scramble[16] = "IrViNeCeNtReDrYd";
    uint8_t sk[16];
    for (int i = 0; i < 16; i++) sk[i] = p[2 + i] ^ (uint8_t)scramble[i];
    bool added = hub_key_learn(flap, sk);
    char t[48];
    snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x..%02x%02x",
             flap[0], flap[1], flap[2], flap[3], flap[4], flap[5], flap[6], flap[7],
             sk[0], sk[15]);
    hub_log_str("key-learned ", t);
    return added;
}

// Checks the synthetic plaintext frame b = [0x01, seq] + T_MESSAGE.
static bool synthetic_ok(const uint8_t *b, int n)
{
    if (n < 12 || n > 127 || b[0] != 0x01 || b[3] != 0 || b[5] != 0) return false;
    if (b[4] != (uint8_t)(n - 2)) return false;
    uint8_t x = 0;
    for (int i = 4; i < n; i++)
        if (i != 5) x ^= b[i];
    if (b[2] == 0x13) return x == 0xb9;    // hub command
    if (b[2] == 0x14) return x == 0xbe;    // flap report
    return false;
}

static bool synthetic_is_cmd(const uint8_t *b, int n)
{
    if (!b || n < 12 || n > 127 || b[0] != 0x01 || b[2] != 0x13) return false;
    return synthetic_ok(b, n);
}

// Decrypts a 0x17 frame into the synthetic record frame the rest of the fork expects.
static int decrypt17(const uint8_t sk[16], const uint8_t key32[32], const uint8_t *wire, size_t n,
                     uint8_t *b)
{
    if (n < 2 || n > 127) return 0;
    uint8_t ks[128];
    size_t clen = n - 2;
    cipher_keystream_a(key32, sk, wire[1], ks, clen);
    b[0] = 0x01;
    b[1] = wire[1];
    for (size_t i = 0; i < clen; i++) b[2 + i] = wire[2 + i] ^ ks[i];
    int blen = (int)n;
    return synthetic_ok(b, blen) ? blen : 0;
}

static int decrypt17_for_keys(const uint8_t *flap, const uint8_t *wire, size_t n, uint8_t *b,
                              uint8_t used_sk[16])
{
    if (!flap) return 0;
    int blen = 0;
    taskENTER_CRITICAL(&key_mux);
    for (int i = (int)key_count - 1; i >= 0; i--) {
        if (!key_ring[i].used || memcmp(key_ring[i].flap, flap, 8)) continue;
        blen = decrypt17(key_ring[i].sk, key_ring[i].key32, wire, n, b);
        if (blen > 0) {
            if (used_sk) memcpy(used_sk, key_ring[i].sk, 16);
            break;
        }
    }
    taskEXIT_CRITICAL(&key_mux);
    // The stored keys of this flap are tried newest first; b is only left valid on success.
    return blen;
}

static int decrypt17_for(const uint8_t *dst, const uint8_t *src, const uint8_t *wire, size_t n,
                         uint8_t *b, uint8_t used_sk[16])
{
    int blen = decrypt17_for_keys(dst, wire, n, b, used_sk);
    if (blen <= 0 && src && (!dst || memcmp(src, dst, 8)))
        blen = decrypt17_for_keys(src, wire, n, b, used_sk);
    return blen;
}

static void log_scan(void)
{
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 20) n = 20;
    static wifi_ap_record_t r[20];
    esp_wifi_scan_get_ap_records(&n, r);
    ESP_LOGW(TAG, "scan: %d APs", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGW(TAG, "  ap '%s' ch=%d rssi=%d auth=%d", r[i].ssid, r[i].primary, r[i].rssi, r[i].authmode);
    }
}

void IRAM_ATTR esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *info)
{
    rxf_t f;
    f.len = frame[0] > 127 ? 127 : frame[0];
    f.rssi = info->rssi;
    memcpy(f.d, frame + 1, f.len);
    esp_ieee802154_receive_handle_done(frame);
    BaseType_t hp = pdFALSE;
    if (xQueueSendFromISR(q, &f, &hp) != pdTRUE) dropped++;
    total++;
    if (hp) portYIELD_FROM_ISR();
}

void IRAM_ATTR esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack, esp_ieee802154_frame_info_t *ack_info)
{
    tx_ok++;
    tx_us = (int32_t)(esp_timer_get_time() - tx_start_us);
    if (ack) esp_ieee802154_receive_handle_done((uint8_t *)ack);
}

void IRAM_ATTR esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    last_tx_err = (int)error;
    tx_fail++;
}

static void start_154(void)
{
    if (r154_started) return;
    r154_started = true;
    // Wi-Fi and 802.15.4 share the only radio: without arbitration, Wi-Fi misses most packets
    ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());
    ESP_ERROR_CHECK(esp_ieee802154_enable());
    // set before the first reception: a listening hub must not even acknowledge a frame
    ESP_ERROR_CHECK(esp_ieee802154_set_promiscuous(listening));
    ESP_ERROR_CHECK(esp_ieee802154_set_panid(HUB_PAN));
    ESP_ERROR_CHECK(esp_ieee802154_set_extended_address(hub_mac));
    ESP_ERROR_CHECK(esp_ieee802154_set_coordinator(true));
    ESP_ERROR_CHECK(esp_ieee802154_set_short_address(0xfffe));
    ESP_ERROR_CHECK(esp_ieee802154_set_rx_when_idle(true));
    esp_ieee802154_set_channel(HUB_CHANNEL);
    esp_ieee802154_receive();
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    ESP_LOGW(TAG, "802.15.4 started on ch %u PAN 0x%04x", HUB_CHANNEL, HUB_PAN);
    char t[48];
    snprintf(t, sizeof t, "802.15.4 on ch %u PAN 0x%04x", HUB_CHANNEL, HUB_PAN);
    hub_log_str("started ", t);
#ifdef CIPHER_PIN
    // on-device proof that the ChaCha20 core matches the Node-verified vector
    hub_log_str("cipher_selftest ", cipher_selftest() == 0 ? "ok" : "MISMATCH");
#endif
    if (listening) hub_log_str("listen ", "on: nothing is sent");
}

bool hub_listening(void)
{
    return listening;
}

int hub_heard(listen_peer_t *out, int max)
{
    taskENTER_CRITICAL(&heard_mux);
    int n = heard.count < max ? heard.count : max;
    memcpy(out, heard.peer, (size_t)n * sizeof *out);
    taskEXIT_CRITICAL(&heard_mux);
    return n;
}

void hub_capture_arm(void)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_arm(&capture);
    taskEXIT_CRITICAL(&heard_mux);
}

void hub_capture_clear(void)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_clear(&capture);
    taskEXIT_CRITICAL(&heard_mux);
}

int hub_capture(capture_frame_t *out, int max, bool *armed)
{
    taskENTER_CRITICAL(&heard_mux);
    int n = capture.count < max ? capture.count : max;
    memcpy(out, capture.frames, (size_t)n * sizeof *out);
    *armed = capture.armed;
    taskEXIT_CRITICAL(&heard_mux);
    return n;
}

int hub_capture_info(bool *armed)
{
    taskENTER_CRITICAL(&heard_mux);
    int n = capture.count;
    if (armed) *armed = capture.armed;
    taskEXIT_CRITICAL(&heard_mux);
    return n;
}

bool hub_capture_frame(int index, capture_frame_t *out)
{
    bool ok = false;
    taskENTER_CRITICAL(&heard_mux);
    if (index >= 0 && index < capture.count) {
        *out = capture.frames[index];
        ok = true;
    }
    taskEXIT_CRITICAL(&heard_mux);
    return ok;
}

bool hub_get_listen_filter(uint8_t out[8])
{
    taskENTER_CRITICAL(&heard_mux);
    bool on = has_filter;
    if (on) memcpy(out, listen_filter, 8);
    taskEXIT_CRITICAL(&heard_mux);
    return on;
}

void hub_set_listen_filter(const uint8_t addr[8])
{
    taskENTER_CRITICAL(&heard_mux);
    has_filter = addr != NULL;
    if (addr) memcpy(listen_filter, addr, 8);
    taskEXIT_CRITICAL(&heard_mux);
    if (addr) {
        char t[24];
        snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], addr[6], addr[7]);
        hub_log_str("listen ", t);
    }
}

void hub_get_address(uint8_t out[8])
{
    memcpy(out, hub_mac, 8);
}

void hub_default_address(uint8_t out[8])
{
    cfg_default_address(out);
}

void hub_set_address(const uint8_t addr[8])
{
    memcpy(hub_mac, addr, 8);
    memcpy(g_cfg.hub_mac, addr, 8);
    if (r154_started) esp_ieee802154_set_extended_address(hub_mac);
    cfg_save();
    char t[24];
    snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], addr[6], addr[7]);
    hub_log_str("address ", t);
}

void hub_set_listening(bool on)
{
    if (on == listening) return;
    if (on) {
        taskENTER_CRITICAL(&heard_mux);
        memset(&heard, 0, sizeof heard);
        has_filter = false;
        // armed from the start: a lost session (listen_frame) rearms it again on its own
        capture_arm(&capture);
        capture_session_valid = false;
        taskEXIT_CRITICAL(&heard_mux);
    }
    listening = on;         // first: nothing may be sent from now on
    taskENTER_CRITICAL(&cmd_mux);
    cmd_retries = 0;
    cmd_waiting_ack = false;
    taskEXIT_CRITICAL(&cmd_mux);
    dev_online = false;     // the flap may have joined the other hub meanwhile
    last_beacon_us = 0;     // its next check-in counts as a new connection
    if (r154_started) {     // otherwise start_154 applies it
        esp_ieee802154_set_promiscuous(on);
        esp_ieee802154_receive();
    }
    g_cfg.listen = on;      // kept across restarts
    cfg_save();
    hub_log_str("listen ", on ? "on: nothing is sent" : "off: answering the flap");
}

void hub_get_radio(hub_radio_t *out)
{
    *out = (hub_radio_t){
        .started = r154_started,
        .channel = HUB_CHANNEL,
        .last_rssi = last_rssi,
        .frames = total,
        .dropped = dropped,
        .short_frames = short_frames,
        .ignored_frames = ignored_frames,
        .key_frames = key_frames,
        .enc_ok = enc_ok,
        .enc_fail = enc_fail,
        .tx_done = tx_ok,
        .tx_failed = tx_fail,
        .last_tx_err = last_tx_err,
        .last_tx_ret = last_tx_ret,
        .last_tx_us = tx_us,
    };
}

static void wifi_ev(void *a, esp_event_base_t b, int32_t id, void *d)
{
    if (b == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_set_band_mode(WIFI_BAND_MODE_5G_ONLY);
        esp_wifi_connect();
    } else if (b == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = d;
        wifi_up = false;
        disc_last = e->reason;
        if (disc_cnt < 255) disc_cnt++;
        ESP_LOGW(TAG, "wifi down reason=%d fails=%d", e->reason, fails);
        ++fails;
        if (fails % 3 == 1) esp_wifi_scan_start(NULL, false);
        else esp_wifi_connect();
    } else if (b == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        log_scan();
        esp_wifi_connect();
    } else if (b == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wifi_up = true;
        ip_event_got_ip_t *e = d;
        ESP_LOGW(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta, HUB_HOSTNAME);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    if (esp_wifi_set_country_code(g_cfg.country, true) != ESP_OK) {
        ESP_LOGW(TAG, "Invalid Wi-Fi country '%s', falling back to GB", g_cfg.country);
        esp_wifi_set_country_code("GB", true);
    }
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev, NULL));
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, g_cfg.wifi5_ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, g_cfg.wifi5_pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = wc.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    // modem sleep leaves the radio shared with 802.15.4 to it
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void hub_log(const char *ev, const uint8_t *p, int n)
{
    char hex[DEBUG_LOG_TEXT] = "";
    for (int i = 0, k = 0; i < n && k < (int)sizeof hex - 2; i++) k += snprintf(hex + k, sizeof hex - k, "%02x", p[i]);
    debug_log_add(ev, hex);
}

// Feeds a capture armed on the listening page (capture.h) from this hub's own commands too, not
// only from one heard while listening: a command of ours reaching further than the command key
// (a curfew, say) needs the same three frames captured whole to solve its deep key.
static void capture_note_ex(const char *tag, const uint8_t *b, size_t n,
                            const uint8_t *wire, size_t wire_len,
                            const uint8_t *src, const uint8_t *dst, int rssi)
{
    taskENTER_CRITICAL(&heard_mux);
    capture_add_ex(&capture, tag, b, n, wire, wire_len, src, dst, rssi, (int64_t)time(NULL));
    taskEXIT_CRITICAL(&heard_mux);
}

static void capture_note(const char *tag, const uint8_t *b, size_t n)
{
    capture_note_ex(tag, b, n, NULL, 0, NULL, NULL, 0);
}

void hub_log_str(const char *ev, const char *t)
{
    debug_log_add(ev, t);
}

static void wire_addr_hex(const uint8_t *a, char out[17])
{
    if (!a) {
        snprintf(out, 17, "--------");
        return;
    }
    for (int i = 0; i < 8; i++) snprintf(out + 2 * i, 3, "%02x", a[i]);
}

// Records the wire-level facts that the decrypted txcmd/data line and the log's tag cannot show:
// sender role, wire opcode/seq, addresses, RSSI, length, and which stored SecurityKey decrypted
// it (when it did). Kept to one line so the 60-line log is not flooded.
static void log_wire_meta(char role, const uint8_t *src, const uint8_t *dst, const uint8_t *p,
                          int n, int rssi, const uint8_t *used_sk)
{
    char s[17], d[17], t[160];
    wire_addr_hex(src, s);
    wire_addr_hex(dst, d);
    int k = snprintf(t, sizeof t, "role=%c op=%02x seq=%02x src=%s dst=%s rssi=%d len=%d",
                     role, n > 0 ? p[0] : 0, n > 1 ? p[1] : 0, s, d, rssi, n);
    if (used_sk && k > 0 && k < (int)sizeof t)
        snprintf(t + k, sizeof t - (size_t)k, " key=%02x%02x", used_sk[0], used_sk[15]);
    hub_log_str("wiremeta ", t);
}

// A frame from another session means the flap re-paired: the current key is obsolete.
static void check_session(const uint8_t *p, int n)
{
    if (n < 12 || p[0] != 0x01) return;
    taskENTER_CRITICAL(&cmd_mux);
    if (sess_valid && (p[2] != sess_hdr[0] || p[3] != sess_hdr[1])) sess_valid = false;
    taskEXIT_CRITICAL(&cmd_mux);
}

void hub_set_key(const uint8_t hdr[2], const uint8_t k4_11[8], uint8_t chk12)
{
    taskENTER_CRITICAL(&cmd_mux);
    sess_hdr[0] = hdr[0];
    sess_hdr[1] = hdr[1];
    memcpy(sess_k + 4, k4_11, 8);
    sess_chk12 = chk12;
    sess_valid = true;
    taskEXIT_CRITICAL(&cmd_mux);
}

void hub_clear_key(void)
{
    taskENTER_CRITICAL(&cmd_mux);
    sess_valid = false;
    cmd_retries = 0;
    cmd_waiting_ack = false;
    taskEXIT_CRITICAL(&cmd_mux);
}

static bool queue_writereg1(uint16_t reg, uint8_t val)
{
    uint8_t pkt[12];
    taskENTER_CRITICAL(&cmd_mux);
    if (!sess_valid || listening) {
        taskEXIT_CRITICAL(&cmd_mux);
        return false;
    }
    pkt[0]  = 0x01;
    pkt[1]  = 0x00;                       // stamped with hub_txseq++ at TX time
    pkt[2]  = sess_hdr[0];
    pkt[3]  = sess_hdr[1];
    pkt[4]  = 10 ^ sess_k[4];             // len - 2 = 10
    pkt[5]  = 0x02 ^ sess_k[5];           // opcode: write register
    pkt[6]  = (uint8_t)(reg >> 8) ^ sess_k[6];
    pkt[7]  = (uint8_t)(reg & 0xff) ^ sess_k[7];
    pkt[8]  = 0x00 ^ sess_k[8];
    pkt[9]  = 0x01 ^ sess_k[9];           // rlen = 1
    pkt[10] = val ^ sess_k[10];
    uint8_t x = sess_chk12;
    for (int i = 4; i <= 10; i++) x ^= pkt[i];
    pkt[11] = x;                          // preserves XOR(pkt[4..11]) == sess_chk12
    memcpy(cmd_buf, pkt, 12);
    cmd_len = 12;
    cmd_retries = 3;
    cmd_waiting_ack = false;
    cmd_direct = false;
    cmd_background = false;
    taskEXIT_CRITICAL(&cmd_mux);
    hub_log("cmd-queued ", pkt, 12);
    return true;
}

bool hub_queue_lock(uint8_t mode)
{
    return queue_writereg1(36, mode);
}

bool hub_queue_write(uint16_t reg, uint8_t value)
{
    taskENTER_CRITICAL(&cmd_mux);
    bool busy = cmd_retries > 0;
    taskEXIT_CRITICAL(&cmd_mux);
    return !busy && queue_writereg1(reg, value);
}

bool hub_queue_record(const uint8_t *frame, size_t n, bool background)
{
    if (n > sizeof cmd_buf) return false;
    taskENTER_CRITICAL(&cmd_mux);
    bool free = (!listening || inject_active()) && (cmd_retries == 0 || cmd_background);
    if (free) {
        memcpy(cmd_buf, frame, n);
        cmd_len = (int)n;
        cmd_retries = 3;
        cmd_waiting_ack = false;
        cmd_direct = true;
        cmd_background = background;
    }
    taskEXIT_CRITICAL(&cmd_mux);
    if (free) hub_log("cmd-queued ", frame, (int)n);
    return free;
}

static void hub_tx(uint8_t type, bool ack, const uint8_t *dst, const uint8_t *pl, int n)
{
    if (listening && !inject_active()) return;
    static uint8_t txb[4][128];
    static unsigned txi;
    uint8_t *f = txb[txi++ & 3];
    int i = 1;
    uint16_t fcf = type | (1 << 14) | (1 << 15);
    if (dst) fcf |= (1 << 6) | (ack ? 1 << 5 : 0) | (3 << 10);
    f[i++] = fcf & 0xff;
    f[i++] = fcf >> 8;
    f[i++] = hub_seq++;
    f[i++] = HUB_PAN & 0xff;
    f[i++] = HUB_PAN >> 8;
    if (dst) { memcpy(f + i, dst, 8); i += 8; }
    memcpy(f + i, hub_mac, 8);
    i += 8;
    // A synthetic record frame from the records path is sent encrypted as 0x17 when a
    // SecurityKey is known for the flap. The MAC header and frame length are unchanged.
    uint8_t enc[128];
    bool encrypted = false;
    if (dst && synthetic_is_cmd(pl, n)) {
        uint8_t sk[16], key32[32], ks[128];
        if (hub_key_get(dst, sk, key32)) {
            size_t clen = (size_t)(n - 2);
            cipher_keystream_a(key32, sk, pl[1], ks, clen);
            enc[0] = 0x17;
            enc[1] = pl[1];
            for (size_t j = 0; j < clen; j++) enc[2 + j] = pl[2 + j] ^ ks[j];
            pl = enc;
            encrypted = true;
        }
    }
    memcpy(f + i, pl, n);
    i += n;
    f[0] = i - 1 + 2; // PHR includes 2-byte hardware FCS
    if (n >= 2) seq_seen_note(pl[1], encrypted ? 0x17 : pl[0], true, true);
    esp_rom_delay_us(TX_DELAY_US);    // the flap is not listening yet just after its own frame
    crumb[0] = 20;
    tx_start_us = esp_timer_get_time();
    int tr = (int)esp_ieee802154_transmit(f, false);
    if (tr != 0) {
        last_tx_ret = tr;
        char t[24];
        snprintf(t, sizeof t, "ret %d", tr);
        hub_log_str("txerr ", t);
    }
    crumb[0] = 21;
}

// A 0x17 frame which no stored key could decrypt is kept briefly so it can be decoded and
// dispatched if the hub announces a fresh key right afterwards (the live missed-key case:
// unknown commands followed by a 0x0e that fixes them). Small fixed ring, no allocations.
#define FAILED17_MAX 8
typedef struct {
    bool used;
    uint8_t wire[127];
    uint16_t len;
    uint8_t src[8], dst[8];
    int8_t rssi;
    int64_t us;
} failed17_t;
static failed17_t failed17[FAILED17_MAX];
static int failed17_next;

static void failed17_note(const uint8_t *wire, size_t len,
                          const uint8_t *src, const uint8_t *dst, int8_t rssi)
{
    if (!wire || len < 2 || len > sizeof failed17[0].wire || wire[0] != 0x17) return;
    failed17_t *f = &failed17[failed17_next];
    f->used = true;
    f->len = (uint16_t)len;
    memcpy(f->wire, wire, len);
    if (src) memcpy(f->src, src, 8); else memset(f->src, 0, 8);
    if (dst) memcpy(f->dst, dst, 8); else memset(f->dst, 0, 8);
    f->rssi = rssi;
    f->us = esp_timer_get_time();
    failed17_next = (failed17_next + 1) % FAILED17_MAX;
}

static void retry_failed17(void)
{
    for (int i = 0; i < FAILED17_MAX; i++) {
        failed17_t *f = &failed17[i];
        if (!f->used) continue;
        uint8_t b[128], used_sk[16] = { 0 };
        int blen = decrypt17_for(f->dst, f->src, f->wire, f->len, b, used_sk);
        if (blen <= 0 || b[2] == 0) continue;
        hub_log("wire ", f->wire, f->len);
        if (b[2] == 0x13) {
            hub_log("txcmd ", b, blen);
            capture_note_ex("txcmd ", b, (size_t)blen, f->wire, f->len, f->src, f->dst, f->rssi);
            bridge_on_hub_frame_plain(b, blen);
            seq_seen_note(f->wire[1], 0x17, true, false);
            bridge_solve_further();
        } else if (b[2] == 0x14) {
            hub_log("data ", b, blen);
            capture_note_ex("data ", b, (size_t)blen, f->wire, f->len, f->src, f->dst, f->rssi);
            // mirror the live handler: acknowledge the recovered report
            uint8_t out[4] = { 0x02, hub_txseq++, f->wire[1], 0 };
            hub_tx(1, false, f->src, out, 4);
            check_session(b, blen);
            bridge_on_frame_plain(b, blen);
        } else {
            continue;
        }
        char t[80];
        snprintf(t, sizeof t, "seq %02x type %02x decrypted after a new key was learnt",
                 f->wire[1], b[2]);
        hub_log_str("key-recovered ", t);
        enc_ok++;
        if (enc_fail) enc_fail--;
        f->used = false;
    }
}

// Answer to a periodic check-in: 0x09 stay awake (with encryption type CHACHA), 0x0a go back to sleep.
static void reply_checkin(const uint8_t *dst, uint8_t type)
{
    if (type == 0x09) {
        uint8_t out[4] = { type, hub_txseq++, dev_ctr, 0x01 };
        hub_tx(1, false, dst, out, 4);
    } else {
        uint8_t out[3] = { type, hub_txseq++, dev_ctr };
        hub_tx(1, false, dst, out, 3);
    }
}

#ifdef CIPHER_PIN
// --- answer a key renewal request (DEVICE_SEND_KEY) with our own PACKET_ENCRYPTION_KEY.
// The flap sends 0x08 online with device_data_status=3 when it wants a fresh SecurityKey
// (see Devices.h DEVICE_SEND_KEY). The official hub generates a random 16-byte key and sends
// it as the first packet of the conversation, then waits for the flap's app ACK (0x03).
// Fork v3 only sent a fixed PIN key once after boot, so a lost or ignored 0x0e left the flap
// asking forever. Now every status-3 check-in gets a 0x0e (same fresh key on retries, a new
// random key once the old one was ACKed), and the queued command waits for the key handshake.
static uint8_t pin_security_key[16];
static const char pin_scramble[16] = "IrViNeCeNtReDrYd";
static bool pin_key_ready = false;
static bool pin_acked = false;       // flap ACKed the current key with 0x03
static bool pin_sent = false;
static uint8_t pin_seq;              // app seq of the most recent 0x0e
static uint8_t pin_recent[4];        // recent 0x0e seqs, to recognise a matching 0x03
static uint8_t pin_recent_n = 0;
static int pin_checkins = 0;
static int pin_join_left = 0;        // proactive sends after a flap rejoin
#define PIN_SEND_AT 4   // the 4th check-in after boot when no SEND_KEY was seen
#define PIN_JOIN_SENDS 6 // the official hub opened six sessions in the first minute of a pairing

static void pin_new_key(void)
{
    esp_fill_random(pin_security_key, sizeof pin_security_key);
    pin_key_ready = true;
    pin_acked = false;
    pin_recent_n = 0;
    char t[24];
    snprintf(t, sizeof t, "%02x..%02x", pin_security_key[0], pin_security_key[15]);
    hub_log_str("keygen ", t);
}

static bool pin_ack_matches(uint8_t seq)
{
    for (int i = 0; i < pin_recent_n; i++)
        if (pin_recent[i] == seq) return true;
    return false;
}

// Called from the session-start handler: a flap rejoin is the moment the official hub
// opens sessions with the 0x0E. The sends themselves ride the check-ins, where the flap
// is awake and listening for our reply.
static void pin_on_join(void)
{
    pin_join_left = PIN_JOIN_SENDS;
}

// Returns true when it answered this check-in itself with our 0x0E key.
static bool pin_maybe_send(const uint8_t *src, uint8_t status)
{
    bool requested = (status == 0x03);   // DEVICE_SEND_KEY
    bool join = pin_join_left > 0;
    if (join)
        pin_join_left--;
    pin_checkins++;
    if (pin_acked) {
        if (!requested) return false;
        pin_new_key();                  // a later renewal: generate a fresh key
    }
    if (!requested && !join && pin_sent) return false;
    if (!requested && !join && pin_checkins < PIN_SEND_AT) return false;
    if (!pin_key_ready) pin_new_key();
    pin_sent = true;
    hub_key_learn(src, pin_security_key);
    capture_clear(&capture);
    capture_arm(&capture);  // only the frames of the session the 0x0E creates are wanted
    uint8_t pin_tx[18] = { 0x0e, 0 };
    pin_seq = hub_txseq++;
    pin_tx[1] = pin_seq;
    for (int i = 0; i < 16; i++)
        pin_tx[2 + i] = pin_security_key[i] ^ (uint8_t)pin_scramble[i];
    for (int i = 3; i > 0; i--) pin_recent[i] = pin_recent[i - 1];
    pin_recent[0] = pin_seq;
    if (pin_recent_n < 4) pin_recent_n++;
    // Direct reply to the check-in, as the official hub does for a key renewal: no 0x09
    // wake frame first. request_ack=false (SureNet.c:1448); the flap answers with 0x03.
    hub_tx(1, false, src, pin_tx, (int)sizeof pin_tx);
    hub_log("sk0x0e ", pin_tx, (int)sizeof pin_tx);
    char t[24];
    snprintf(t, sizeof t, "%02x%02x%02x%02x%02x%02x%02x%02x",
             src[0], src[1], src[2], src[3], src[4], src[5], src[6], src[7]);
    hub_log_str("flapmac ", t);
    return true;
}
#endif

static void hub_handle(const rxf_t *r)
{
    last_rssi = r->rssi;
    const uint8_t *d = r->d;
    int len = r->len - 2; // strip FCS
    if (len < 4) { short_frames++; return; }
    uint16_t fcf = d[0] | (d[1] << 8);
    int dam = (fcf >> 10) & 3, sam = (fcf >> 14) & 3, panc = (fcf >> 6) & 1;
    const uint8_t *dst = (dam == 3 && len >= 13) ? d + 5 : NULL;
    int o = 3;
    if (dam) o += 2 + (dam == 2 ? 2 : 8);
    if (!sam) { ignored_frames++; return; }
    if (!panc) o += 2;
    if (sam != 3 || o + 8 > len) { ignored_frames++; return; }
    const uint8_t *src = d + o;
    o += 8;
    const uint8_t *p = d + o;
    int n = len - o;
    if (n < 1) { ignored_frames++; return; }

    uint8_t out[8];
    // Unambiguous hub-originated frames (the ESP32 is normally the hub itself, but an official
    // hub may be heard too): note their seqs so a flap ACK for them is not called a lost frame.
    if (n > 1 && (p[0] == 0x09 || p[0] == 0x14)) seq_seen_note(p[1], p[0], true, false);
    crumb[1] = 20;            // hub_handle op dispatch
    if (p[0] == 0x07) { // Beacon Request -> Coordinator Beacon
        crumb[1] = 21;
        dev_online = false;
        uint8_t b[7] = { 0xff, 0x4f, 0x00, 0x00, 0x7e, 0x02, 0x00 };
        if (n > 1 && p[1] == 0x0f) b[5] = 0x01;
        else if (n > 1 && p[1] == 0x2f) b[5] = 0x02;
        hub_tx(0, false, NULL, b, 7);
        hub_log("beaconreq ", p, n);
    } else if (p[0] == 0x01 && !dev_online && (fcf & 7) == 3) { // Association Request
        // association response: short address given to the flap, then status
        crumb[1] = 22;
        uint8_t a[4] = { 0x02, 0x01, 0x00, 0x00 };
        hub_tx(3, true, src, a, 4);
        hub_log("assoc ", p, n);
    } else if (p[0] == 0x13 && n > 1) { // Session Start -> Online
        crumb[1] = 23;
        dev_online = true;
        dev_ctr = p[1];
        out[0] = 0x14;
        out[1] = hub_txseq++;
        out[2] = p[1];
        out[3] = 0;
        hub_tx(1, true, src, out, 4);
        hub_log("start ", p, n);
#ifdef CIPHER_PIN
        pin_on_join(); // the flap just (re)joined: repeat the 0x0E from the next check-in on
#endif
    } else if (p[0] == 0x08 && n > 2) { // 5.56 s Periodic Online Beacon
        crumb[1] = 24;
        int64_t previous = last_beacon_us;
        last_beacon_us = esp_timer_get_time();
        if (!previous || last_beacon_us - previous > RECONNECT_US) bridge_on_connect();
        dev_online = true;
#ifdef CIPHER_PIN
        if (p[2] == 0x03) { // DEVICE_SEND_KEY: renew the key before any queued command
            crumb[1] = 24;
            pin_maybe_send(src, p[2]);
            hub_log("online ", p, n);
            return;
        }
#endif
        uint8_t txpkt[64];
        int txlen = 0;
        bool direct = false, background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_retries > 0 && cmd_len > 0) {
            txlen = cmd_len;
            memcpy(txpkt, cmd_buf, txlen);
            direct = cmd_direct;
            background = cmd_background;
            cmd_retries--;
            cmd_waiting_ack = true;
        }
        taskEXIT_CRITICAL(&cmd_mux);

        if (txlen > 0 && direct) {
            // the flap's acknowledgement is then answered with 0x0a, as after any command
            crumb[1] = 25;
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, src, txpkt, txlen);
            hub_log("online ", p, n);
            hub_log("txcmd ", txpkt, txlen);
            capture_note_ex("txcmd ", txpkt, (size_t)txlen, NULL, 0, hub_mac, src, r->rssi);
            if (!background) bridge_on_tx(false);
        } else if (txlen > 0) {
            // Tell flap to stay awake (0x09), wait inside its ~200 ms RX window, then transmit
            crumb[1] = 26;
            reply_checkin(src, 0x09);
            hub_log("online ", p, n);
            vTaskDelay(pdMS_TO_TICKS(COMMAND_DELAY_MS));
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, src, txpkt, txlen);
            hub_log("txcmd ", txpkt, txlen);
            capture_note_ex("txcmd ", txpkt, (size_t)txlen, NULL, 0, hub_mac, src, r->rssi);
            bridge_on_tx(false);
        } else {
            crumb[1] = 27;
            bool answered = false;
#ifdef CIPHER_PIN
            answered = pin_maybe_send(src, p[2]);
#endif
            if (!answered)
                reply_checkin(src, (p[2] & 1) ? 0x09 : 0x0a);
            hub_log("online ", p, n);
        }
    } else if (p[0] == 0x01 && dev_online && n > 2) { // Flap Data Frame
        crumb[1] = 28;
        dev_ctr = p[1];
        out[0] = 0x02;
        out[1] = hub_txseq++;
        out[2] = p[1];
        // the official hub sends 0xff here, but copying its replies made the flap repeat
        // the same report forever
        out[3] = 0;
        hub_tx(1, false, src, out, 4);
        hub_log("data ", p, n);
        capture_note_ex("data ", p, (size_t)n, NULL, 0, src, dst, r->rssi);
        check_session(p, n);
        bridge_on_frame(p, n);
    } else if (p[0] == 0x02 && n > 2) { // Flap MiWi ACK
        crumb[1] = 29;
        dev_online = true;
        bool was_waiting = false, background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_waiting_ack) {
            was_waiting = true;
            background = cmd_background;
            cmd_waiting_ack = false;
            cmd_retries = 0;
        }
        taskEXIT_CRITICAL(&cmd_mux);
        out[0] = was_waiting ? 0x0a : ((p[2] & 1) ? 0x09 : 0x0a);
        out[1] = hub_txseq++;
        out[2] = dev_ctr;
        out[3] = 0;
        hub_tx(1, false, src, out, 4);
        hub_log(was_waiting ? "txcmd-ack " : "ack ", p, n);
        key_miss_check(p, n);
        if (was_waiting && !background) bridge_on_tx(true);
    } else if (p[0] == 0x0a && n > 1) {
        crumb[1] = 30;
        dev_ctr = p[1];
        hub_log("resync ", p, n);
    } else if (p[0] == 0x03 && n > 3) { // PACKET_ACK: payload[0] seq acknowledged, [1] ack/nack
        crumb[1] = 31;
        dev_online = true;
        bool ours = false;
#ifdef CIPHER_PIN
        ours = pin_ack_matches(p[2]);
        if (ours) {
            if (!p[3]) {
                pin_acked = true; // the flap took the key: the new session is open
                pin_join_left = 0;
            } else {
                pin_new_key(); // rejected: rotate to a fresh key for the next request
                pin_sent = false;
                pin_join_left = 0;
            }
        }
#endif
        char t[32];
        snprintf(t, sizeof t, "seq %02x %s%s", p[2], p[3] ? "nack" : "ack", ours ? " ours" : "");
        hub_log_str("flapack ", t);
        hub_log("flapack ", p, n);
        key_miss_check(p, n);
    } else if (p[0] == 0x0e && n >= 18) {
        crumb[1] = 32;        // key learn + NVS save
        key_frames++;
        seq_seen_note(p[1], 0x0e, true, false);
        char role = (dst && !memcmp(dst, hub_mac, 8)) ? 'F'
                    : (src && !memcmp(src, hub_mac, 8)) ? 'H' : '?';
        const uint8_t *key_flap = (dst && !memcmp(dst, hub_mac, 8)) ? src : dst;
        log_wire_meta(role, src, dst, p, n, r->rssi, NULL);
        bool new_key = hub_key_learn_frame(key_flap, p, n);
        hub_log("rxkey ", p, n);
        capture_note_ex("rxkey ", p, (size_t)n, NULL, 0, src, dst, r->rssi);
        if (new_key) retry_failed17();
    } else if (p[0] == 0x17 && n >= 2) {
        crumb[1] = 33;        // decrypt 0x17
        char role = (dst && !memcmp(dst, hub_mac, 8)) ? 'F'
                    : (src && !memcmp(src, hub_mac, 8)) ? 'H' : '?';
        uint8_t b[128], used_sk[16] = { 0 };
        int blen = decrypt17_for(dst, src, p, (size_t)n, b, used_sk);
        bool plain17 = blen > 0 && b[2] != 0;
        if (plain17) enc_ok++; else enc_fail++;
        if (plain17) {
            if (b[2] == 0x13) seq_seen_note(p[1], 0x17, true, false);
        } else if (role != 'F') {
            seq_seen_note(p[1], 0x17, false, false);
        }
        if (!plain17) failed17_note(p, (size_t)n, src, dst, r->rssi);
        crumb[1] = 34;        // bridge plain frame
        log_wire_meta(role, src, dst, p, n, r->rssi, plain17 ? used_sk : NULL);
        if (blen > 0 && b[2] == 0x14) {
            dev_ctr = p[1];
            out[0] = 0x02;
            out[1] = hub_txseq++;
            out[2] = p[1];
            out[3] = 0;
            hub_tx(1, false, src, out, 4);
            hub_log("wire ", p, n);
            hub_log("data ", b, blen);
            capture_note_ex("data ", b, (size_t)blen, p, (size_t)n, src, dst, r->rssi);
            check_session(b, blen);
            bridge_on_frame_plain(b, blen);
        } else if (blen > 0 && b[2] == 0x13) {
            hub_log("wire ", p, n);
            hub_log("txcmd ", b, blen);
            capture_note_ex("txcmd ", b, (size_t)blen, p, (size_t)n, src, dst, r->rssi);
            bridge_on_hub_frame_plain(b, blen);
        } else {
            crumb[1] = 35;
            hub_log("unknown ", p, n);
            capture_note_ex("unknown ", p, (size_t)n, NULL, 0, src, dst, r->rssi);
        }
    } else {
        crumb[1] = 36;
        hub_log("unknown ", p, n);
        capture_note_ex("unknown ", p, (size_t)n, NULL, 0, src, dst, r->rssi);
    }
    crumb[1] = 0;
}

// A frame heard in listening mode: logged like those of this hub, and the reports of the
// flap are decoded as usual.
static void listen_frame(const rxf_t *r)
{
    int len = r->len - 2;    // strip FCS
    if (len < 3) { short_frames++; return; }
    crumb[1] = 1;            // listen_parse
    taskENTER_CRITICAL(&heard_mux);
    listen_frame_t f = listen_parse(&heard, r->d, (size_t)len, HUB_PAN, (int64_t)time(NULL));
    bool shown = !has_filter || listen_involves(&f, listen_filter);
    taskEXIT_CRITICAL(&heard_mux);
    if (f.from == LISTEN_IGNORED) { ignored_frames++; crumb[1] = 0; return; }
    last_rssi = r->rssi;
    bool plain17 = false;
    bool was17 = false;
    bool new_key17 = false;
    const uint8_t *raw_payload = f.payload;
    size_t raw_len = f.len;
    const uint8_t *raw_src = f.src, *raw_dst = f.dst;
    char role = f.from == LISTEN_HUB ? 'H' : f.from == LISTEN_FLAP ? 'F' : '?';
    // Track ordinary hub frames (wake/sleep/status/key...) so a flap ACK for one is not reported
    // as a lost frame. 0x17 and 0x0e are noted with their decrypt/learn outcome below.
    if (f.from == LISTEN_HUB && raw_payload && raw_len >= 2 &&
        raw_payload[0] != 0x17 && raw_payload[0] != 0x0e)
        seq_seen_note(raw_payload[1], raw_payload[0], true, false);
    uint8_t plain[128], used_sk[16] = { 0 };
    // learn the key the hub announces before it starts encrypting
    if (f.from == LISTEN_HUB && f.payload && f.len >= 18 && f.payload[0] == 0x0e) {
        crumb[1] = 2;        // key learn + NVS save
        key_frames++;
        seq_seen_note(f.payload[1], 0x0e, true, false);
        log_wire_meta(role, raw_src, raw_dst, raw_payload, (int)raw_len, r->rssi, NULL);
        new_key17 = hub_key_learn_frame(f.dst, f.payload, (int)f.len);
    }
    // the new dialect is ChaCha20 over the payload: turn it into the synthetic plaintext
    // record frame the rest of the fork decodes
    if (f.payload && f.len >= 2 && f.payload[0] == 0x17) {
        crumb[1] = 3;        // decrypt 0x17
        was17 = true;
        int blen = decrypt17_for(f.dst, f.src, f.payload, f.len, plain, used_sk);
        plain17 = blen > 0 && plain[2] != 0;
        if (plain17) enc_ok++; else enc_fail++;
        if (plain17) {
            if (plain[2] == 0x13) seq_seen_note(raw_payload[1], 0x17, true, false);
        } else if (f.from == LISTEN_HUB) {
            seq_seen_note(raw_payload[1], 0x17, false, false);
        }
        if (!plain17) failed17_note(raw_payload, raw_len, raw_src, raw_dst, r->rssi);
        log_wire_meta(role, raw_src, raw_dst, raw_payload, (int)raw_len, r->rssi,
                      plain17 ? used_sk : NULL);
        if (plain17) {
            uint8_t kind = plain[2];
            f.payload = plain;
            f.len = (size_t)blen;
            if (kind == 0x13) {
                f.tag = "txcmd ";
                f.from = LISTEN_HUB;
            } else {
                f.tag = "data ";
                f.from = LISTEN_FLAP;
                f.report = true;
            }
            if (shown) hub_log("wire ", raw_payload, (int)raw_len);
        } else {
            f.tag = "unknown ";
            f.report = false;
        }
    }
    // the table of the status page offers its addresses: this tells when a new hub is heard
    crumb[1] = 4;            // hub_log
    if (f.new_hub && shown) hub_log("listen-hub ", f.src, 8);
    if (shown) hub_log(f.tag, f.payload, (int)f.len);
    if (f.from == LISTEN_FLAP && f.payload && f.len > 3 &&
        (f.payload[0] == 0x03 || f.payload[0] == 0x02))
        key_miss_check(f.payload, (int)f.len);
    crumb[1] = 5;            // capture update
    taskENTER_CRITICAL(&heard_mux);
    // the flap's own reports carry the session unmodified: losing it (a new one, or the first
    // seen since listening started) means whatever the capture already holds is of a session
    // now gone, so it is armed again right away instead of waiting for the next manual arm
    if (f.report && f.len >= 4 &&
        (!capture_session_valid || f.payload[2] != capture_session[0] || f.payload[3] != capture_session[1])) {
        capture_session_valid = true;
        capture_session[0] = f.payload[2];
        capture_session[1] = f.payload[3];
        capture_resume(&capture);
    }
    const uint8_t *cap_wire = was17 ? raw_payload : NULL;
    size_t cap_wire_len = was17 ? raw_len : 0;
    capture_add_ex(&capture, f.tag, f.payload, f.len, cap_wire, cap_wire_len,
                   f.src, f.dst, r->rssi, (int64_t)time(NULL));
    taskEXIT_CRITICAL(&heard_mux);
    // its commands teach how to send them: see record.h
    if (!strcmp(f.tag, "txcmd ")) {
        crumb[1] = 6;        // bridge hub command
        if (plain17) bridge_on_hub_frame_plain(f.payload, (int)f.len);
        else bridge_on_hub_frame(f.payload, (int)f.len);
        // a command just heard may be the acknowledgement completing a capture: try at once
        // rather than waiting for a manual Solve
        crumb[1] = 7;        // bridge solve further
        bridge_solve_further();
    }
    if (f.report) {
        crumb[1] = 8;        // bridge flap report
        check_session(f.payload, (int)f.len);
        if (plain17) bridge_on_frame_plain(f.payload, (int)f.len);
        else bridge_on_frame(f.payload, (int)f.len);
    }
    // A fresh key can open the 0x17 frames retained while listening; retry before returning to
    // the injection branch so recovered commands/reports are dispatched exactly as if decrypted.
    if (new_key17) retry_failed17();
    // hub_arm_inject: the flap's own check-in is shared by every hub, so answering this one
    // with whatever is queued does not take it over -- unlike leaving listening mode, which
    // answers every one of them until a command is queued, racing the other hub meanwhile
    if (inject_active() && f.from == LISTEN_FLAP && f.payload[0] == 0x08 && f.len > 2) {
        crumb[1] = 9;        // active inject
        uint8_t txpkt[64];
        int txlen = 0;
        bool background = false;
        taskENTER_CRITICAL(&cmd_mux);
        if (cmd_retries > 0 && cmd_len > 0) {
            txlen = cmd_len;
            memcpy(txpkt, cmd_buf, txlen);
            background = cmd_background;
            cmd_retries = 0;       // one answer per arming: no automatic retry while listening
            cmd_waiting_ack = false;
        }
        taskEXIT_CRITICAL(&cmd_mux);
        if (txlen > 0) {
            txpkt[1] = hub_txseq++;
            hub_tx(1, true, f.src, txpkt, txlen);
            hub_log("txcmd ", txpkt, txlen);
            capture_note_ex("txcmd ", txpkt, (size_t)txlen, NULL, 0, hub_mac, f.src, r->rssi);
            if (!background) bridge_on_tx(false);
            inject_until_us = 0;    // sent: done, back to purely listening
        }
    }
    crumb[1] = 0;
}

static volatile uint32_t hb;    // rounds of the frame task, watched by wd_task

static void frame_task(void *a)
{
    rxf_t f;
    for (;;) {
        crumb[0] = 1;
        hb++;
        if (xQueueReceive(q, &f, pdMS_TO_TICKS(10000)) != pdTRUE) continue;
        if (listening) {
            crumb[0] = 2;
            listen_frame(&f);
        } else {
            crumb[0] = 4;
            hub_handle(&f);
        }
        hub_heap_watch("frame");
        crumb[0] = 3;
    }
}

// The flap checks in about every 5 s: it is lost after several silent periods.
static led_state_t link_state(void)
{
    if (!wifi_up) return LED_NO_WIFI;
    if (listening) return LED_LISTENING;
    int64_t last = last_beacon_us;
    return last && esp_timer_get_time() - last < 20000000 ? LED_FLAP : LED_SEARCHING;
}

// The first boot after key persistence was added has no saved key yet: seed the session key heard
// on air at 19:17:00 so listening mode keeps decrypting the current session until the hub repeats
// its 0x0e. hub_key_learn replaces it when that happens and saves the new key to NVS.
static const uint8_t boot_flap[8] = { 0x30, 0x82, 0x05, 0xcf, 0xf9, 0xd5, 0xb3, 0x70 };
static const uint8_t boot_sk[16] = { 0x6b, 0x80, 0xc2, 0x39, 0x01, 0xc8, 0x00, 0x2d,
                                     0x24, 0x04, 0x8b, 0x1b, 0xaa, 0x50, 0x10, 0x0b };

void hub_heap_watch(const char *where)
{
    static uint32_t last_low = 0xffffffffu;
    uint32_t low = esp_get_minimum_free_heap_size();
    if (last_low == 0xffffffffu) { last_low = low; return; }
    if (low + 1024u > last_low) return;    // report at most once per 1 KiB of new low water
    last_low = low;
    char t[96];
    snprintf(t, sizeof t, "free=%u min=%u at %s",
             (unsigned)esp_get_free_heap_size(), (unsigned)low, where ? where : "?");
    hub_log_str("heaplow ", t);
}

static void log_stacks(void)
{
    TaskStatus_t st[24];
    UBaseType_t n = uxTaskGetSystemState(st, 24, NULL);
    char line[DEBUG_LOG_TEXT] = "";
    int off = 0;
    off += snprintf(line + off, sizeof line - (size_t)off, "h=%u/%u",
                    (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());
    for (UBaseType_t i = 0; i < n && off < (int)sizeof line - 1; i++) {
        const char *name = st[i].pcTaskName ? st[i].pcTaskName : "?";
        off += snprintf(line + off, sizeof line - (size_t)off, " %.8s=%u",
                        name, (unsigned)st[i].usStackHighWaterMark);
    }
    hub_log_str("stacks ", line);
}

static void wd_task(void *a)
{
    int down = 0, told = 0, stacks_done = 0, stacks_tick = 0;
    esp_task_wdt_add(NULL);
    for (;;) {
        esp_task_wdt_reset();
        crumb[2] = 1;
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (wifi_up && !told) {
            told = 1;
            uint8_t r = (uint8_t)esp_reset_reason();
            hub_log("boot-reset-reason ", &r, 1);
            hub_log("boot-crumbs ", prev_crumb, 4);
            hub_log("prev-wifi-disc ", prev_disc, 2);
            hub_log_str("ver ", esp_app_get_description()->version);
            int kc;
            taskENTER_CRITICAL(&key_mux);
            kc = key_count;
            taskEXIT_CRITICAL(&key_mux);
            char kb[24];
            snprintf(kb, sizeof kb, "%d", kc);
            hub_log_str("keys ", kb);
        }
        if (told && (!stacks_done || ++stacks_tick >= 12)) {
            if (!stacks_done) stacks_done = 1;
            stacks_tick = 0;
            crumb[2] = 2;
            log_stacks();
        }
        crumb[2] = 3;
        hub_heap_watch("wd");
        static uint32_t last_hb;
        static int stuck;
        if (hb != last_hb) { last_hb = hb; stuck = 0; }
        else if ((stuck += 5) >= 90) { crumb[3] = 2; esp_restart(); }

        down = wifi_up ? 0 : down + 5;
        static int up;
        up = wifi_up ? up + 5 : 0;
        if (up >= 10) start_154();
        if (up == 20) { esp_ota_mark_app_valid_cancel_rollback(); fail5 = 0; }
        if (down >= 90) {
            crumb[3] = 1;
            if (fail5 < 250) fail5++;
            esp_restart();
        }
        crumb[2] = 0;
    }
}

void app_main(void)
{
    if (fail5_magic != 0xA5 || esp_reset_reason() != ESP_RST_SW) {
        fail5 = 0;
        fail5_magic = 0xA5;
    }
    memcpy(prev_disc, (const void *)&disc_last, 1);
    prev_disc[1] = disc_cnt;
    disc_last = 0;
    disc_cnt = 0;
    memcpy(prev_crumb, (const void *)crumb, 4);
    memset((void *)crumb, 0, 4);
    // Keep the last markers across every reset except a cold power-on: a panic (04) or
    // watchdog reset must not erase the breadcrumbs that say where it happened.
    if (esp_reset_reason() == ESP_RST_POWERON) memset(prev_crumb, 0, 4);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    cfg_load();
    if (!hub_keys_load()) hub_key_learn(boot_flap, boot_sk);
    memcpy(hub_mac, g_cfg.hub_mac, 8);
    listening = g_cfg.listen;
    capture_session_valid = false;
    capture_arm(&capture);    // keep capturing across reboots/panics, in either mode
    if (!cfg_is_ready()) {
        web_setup_portal(0);
    }
    // Recovery guard: after 3 boots without Wi-Fi, open the setup portal for 5 min, so mistyped
    // Wi-Fi credentials can be fixed without USB, while still auto-retrying after outages.
    if (fail5 >= 3) {
        fail5 = 0;
        web_setup_portal(300);
    }

    q = xQueueCreate(64, sizeof(rxf_t));
    wifi_start();
    bridge_start();
    web_start();
    ota_start();
    xTaskCreate(frame_task, "frame", 8192, NULL, 6, NULL);
    xTaskCreate(wd_task, "wd", 5120, NULL, 3, NULL);
    status_led_start(link_state);
}
