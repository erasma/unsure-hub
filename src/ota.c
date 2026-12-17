// ArduinoOTA protocol (arduino-esp32 3.3.x, as used by tools/espota.py):
//   1. host -> UDP 3232   "0 <host_tcp_port> <size> <md5>"
//   2. hub  -> host       "AUTH <nonce>"
//   3. host -> hub        "200 <cnonce> <response>"
//        response = sha256(key:nonce:cnonce)
//        key      = PBKDF2-HMAC-SHA256(sha256(password), "nonce:cnonce", 10000), in hex
//   4. hub  -> host       "OK", then the hub connects to <host_tcp_port> over TCP
//   5. the host streams the image, the hub answers each block with the byte count, then "OK"
// With --spiffs (command 100), as the hub has no file system, a file holding "factory reset"
// erases the settings and the flap state instead (receive_reset).
#include "ota.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/md5.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "hub_config.h"

#define OTA_UDP_PORT       3232
#define CMD_FLASH          0
#define CMD_RESET          100      // espota.py --spiffs
#define CMD_AUTH           200
#define PBKDF2_ITERATIONS  10000
#define RESET_TEXT         "factory reset"
#define RESET_MAX_SIZE     64       // so that a file system image is never taken for it

static const char *TAG = "ota";

typedef struct {
    struct sockaddr_in host;
    int command;            // CMD_FLASH or CMD_RESET
    int tcp_port;
    unsigned size;
    char md5[33];
    char nonce[65];
} invite_t;

static void to_hex(const uint8_t *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", in[i]);
}

static bool sha256_hex(const char *text, char out[65])
{
    uint8_t digest[32];
    if (mbedtls_sha256((const unsigned char *)text, strlen(text), digest, 0) != 0) return false;
    to_hex(digest, sizeof digest, out);
    return true;
}

static bool response_matches(const char *password, const char *nonce, const char *cnonce, const char *response)
{
    char hash[65], salt[130], key_hex[65], challenge[200], expected[65];
    uint8_t key[32];
    if (strlen(response) != 64 || !sha256_hex(password, hash)) return false;
    snprintf(salt, sizeof salt, "%.64s:%.64s", nonce, cnonce);
    if (mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const unsigned char *)hash, 64,
                                      (const unsigned char *)salt, strlen(salt),
                                      PBKDF2_ITERATIONS, sizeof key, key) != 0) return false;
    to_hex(key, sizeof key, key_hex);
    snprintf(challenge, sizeof challenge, "%s:%.64s:%.64s", key_hex, nonce, cnonce);
    if (!sha256_hex(challenge, expected)) return false;
    uint8_t diff = 0;   // constant time
    for (int i = 0; i < 64; i++) diff |= (uint8_t)(expected[i] ^ response[i]);
    return diff == 0;
}

static bool send_text(int s, const char *text)
{
    size_t len = strlen(text), done = 0;
    while (done < len) {
        int n = send(s, text + done, len - done, 0);
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

// Receives the image and writes it to the other application partition.
// Returns NULL once the new firmware is selected for the next boot, else the reason.
static const char *receive_image(int s, const invite_t *inv)
{
    static uint8_t buf[1460];
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || inv->size == 0 || inv->size > part->size) return "ERROR: image does not fit";
    esp_ota_handle_t h = 0;
    // sequential writes: no long erase before the first block, espota would time out
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) return "ERROR: cannot start the update";

    mbedtls_md5_context md5;
    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    const char *error = NULL;
    unsigned got = 0;
    while (!error && got < inv->size) {
        size_t want = inv->size - got < sizeof buf ? inv->size - got : sizeof buf;
        int n = recv(s, buf, want, 0);
        if (n <= 0) {
            error = "ERROR: transfer interrupted";
        } else if (esp_ota_write(h, buf, (size_t)n) != ESP_OK) {
            error = "ERROR: flash write failed (wrong image?)";
        } else {
            mbedtls_md5_update(&md5, buf, (size_t)n);
            got += (unsigned)n;
            char ack[12];
            snprintf(ack, sizeof ack, "%d", n);
            if (!send_text(s, ack)) error = "ERROR: transfer interrupted";
        }
    }
    uint8_t digest[16];
    char digest_hex[33];
    mbedtls_md5_finish(&md5, digest);
    mbedtls_md5_free(&md5);
    to_hex(digest, sizeof digest, digest_hex);
    if (!error && strcasecmp(digest_hex, inv->md5) != 0) error = "ERROR: MD5 mismatch";
    if (error) {
        esp_ota_abort(h);
        return error;
    }
    if (esp_ota_end(h) != ESP_OK) return "ERROR: invalid firmware image";
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(part, &desc) != ESP_OK ||
        strcmp(desc.project_name, esp_app_get_description()->project_name) != 0) {
        return "ERROR: image of another project";
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) return "ERROR: cannot select the new firmware";
    return NULL;
}

// Receives a request to erase the settings: RESET_TEXT, whatever the case and the spaces or
// line ends around it. Returns NULL if it is one, else the reason.
static const char *receive_reset(int s, const invite_t *inv)
{
    char text[RESET_MAX_SIZE + 1];
    unsigned got = 0;
    while (got < inv->size) {
        int n = recv(s, text + got, inv->size - got, 0);
        if (n <= 0) return "ERROR: transfer interrupted";
        got += (unsigned)n;
    }
    text[got] = '\0';
    char *start = text;
    while (isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    while (len && isspace((unsigned char)start[len - 1])) len--;
    if (len != strlen(RESET_TEXT) || strncasecmp(start, RESET_TEXT, len) != 0) {
        return "ERROR: not a factory reset request";
    }
    return NULL;
}

static void run_update(const invite_t *inv)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    struct timeval tv = { .tv_sec = 10 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in to = inv->host;
    to.sin_port = htons((uint16_t)inv->tcp_port);
    if (connect(s, (struct sockaddr *)&to, sizeof to) != 0) {
        ESP_LOGW(TAG, "cannot connect back to the host on TCP port %d (firewall?)", inv->tcp_port);
        close(s);
        return;
    }
    ESP_LOGW(TAG, "receiving %u bytes", inv->size);
    const char *error = inv->command == CMD_RESET ? receive_reset(s, inv) : receive_image(s, inv);
    send_text(s, error ? error : "OK");
    vTaskDelay(pdMS_TO_TICKS(500));
    close(s);
    if (error) {
        ESP_LOGW(TAG, "%s", error);
        return;
    }
    if (inv->command == CMD_RESET) {
        // the hub then starts as on first use, with its setup access point
        ESP_LOGW(TAG, "factory reset: erasing the settings and the flap state, restarting");
        nvs_flash_erase();
    } else {
        ESP_LOGW(TAG, "update installed, restarting");
    }
    esp_restart();
}

static void reply(int s, const struct sockaddr_in *to, const char *text)
{
    sendto(s, text, strlen(text), 0, (const struct sockaddr *)to, sizeof *to);
}

static void ota_task(void *arg)
{
    int s = (int)(intptr_t)arg;
    invite_t inv = { 0 };
    bool waiting_auth = false;
    char msg[200];
    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        int n = recvfrom(s, msg, sizeof msg - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        msg[n] = '\0';
        int cmd = -1;
        if (sscanf(msg, "%d", &cmd) != 1) continue;

        if (cmd == CMD_FLASH || cmd == CMD_RESET) {
            invite_t next = { .host = from, .command = cmd };
            if (sscanf(msg, "%*d %d %u %32s", &next.tcp_port, &next.size, next.md5) != 3 ||
                next.tcp_port < 1 || next.tcp_port > 65535 || strlen(next.md5) != 32) continue;
            if (!g_cfg.ota_pass[0]) {
                // espota prints this answer (69 bytes at most)
                reply(s, &from, "OTA disabled: set an OTA password on the hub web page");
                continue;
            }
            if (cmd == CMD_RESET && (next.size == 0 || next.size > RESET_MAX_SIZE)) {
                reply(s, &from, "No file system: send a file holding \"factory reset\"");
                continue;
            }
            uint8_t random[32];
            esp_fill_random(random, sizeof random);
            to_hex(random, sizeof random, next.nonce);
            inv = next;
            waiting_auth = true;
            snprintf(msg, sizeof msg, "AUTH %s", inv.nonce);
            reply(s, &from, msg);
        } else if (cmd == CMD_AUTH && waiting_auth && from.sin_addr.s_addr == inv.host.sin_addr.s_addr) {
            char cnonce[65] = "", response[65] = "";
            waiting_auth = false;       // one attempt per nonce
            if (sscanf(msg, "%*d %64s %64s", cnonce, response) == 2 && strlen(cnonce) == 64 &&
                response_matches(g_cfg.ota_pass, inv.nonce, cnonce, response)) {
                reply(s, &from, "OK");
                run_update(&inv);
            } else {
                ESP_LOGW(TAG, "authentication failed");
                vTaskDelay(pdMS_TO_TICKS(1000));    // slow down password guessing
                reply(s, &from, "Authentication Failed");
            }
        }
    }
}

// Same announcement as ArduinoOTA: <hostname>.local and the _arduino._tcp service.
static void announce(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS unavailable: use the IP address of the hub");
        return;
    }
    mdns_hostname_set(HUB_HOSTNAME);
    mdns_txt_item_t txt[] = {
        { "board", "esp32c5" }, { "tcp_check", "no" }, { "ssh_upload", "no" }, { "auth_upload", "yes" },
    };
    mdns_service_add(NULL, "_arduino", "_tcp", OTA_UDP_PORT, txt, sizeof txt / sizeof txt[0]);
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
}

void ota_start(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(OTA_UDP_PORT),
                              .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s < 0 || bind(s, (struct sockaddr *)&me, sizeof me) != 0) {
        ESP_LOGE(TAG, "cannot listen on UDP %d", OTA_UDP_PORT);
        if (s >= 0) close(s);
        return;
    }
    announce();
    xTaskCreate(ota_task, "ota", 8192, (void *)(intptr_t)s, 5, NULL);
}
