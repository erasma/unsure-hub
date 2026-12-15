#include "hub_config.h"

#include <ctype.h>
#include <string.h>
#include "esp_mac.h"
#include "nvs.h"

#define DEFAULT_TZ  "CET-1CEST,M3.5.0,M10.5.0/3"
#define DEFAULT_NTP "pool.ntp.org"

hub_cfg_t g_cfg;

// NVS key <-> string field
#define STR_FIELDS(X) \
    X("w5s", wifi5_ssid) X("w5p", wifi5_pass) X("cc", country) \
    X("mqh", mqtt_host) X("mqu", mqtt_user) X("mqw", mqtt_pass) X("mqpre", mqtt_prefix) X("mqdis", disc_prefix) \
    X("pets", pets) X("chips", chips) X("ignored", ignored) X("cflk", cf_lock) X("cfun", cf_unlock) X("cfmo", cf_more) X("tz", tz) X("ntp", ntp) X("adm", ota_pass)

void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
#define SAVE(key, field) nvs_set_str(h, key, g_cfg.field);
    STR_FIELDS(SAVE)
#undef SAVE
    nvs_set_u16(h, "mqp", g_cfg.mqtt_port);
    nvs_set_u8(h, "toggle", g_cfg.toggle_on_in);
    nvs_set_u8(h, "batt", g_cfg.battery_type);
    nvs_set_u8(h, "listen", g_cfg.listen);
    nvs_set_blob(h, "mac", g_cfg.hub_mac, 8);
    nvs_commit(h);
    nvs_close(h);
}

void cfg_default_address(uint8_t out[8])
{
    uint8_t base_mac[6] = { 0 };
    esp_read_mac(base_mac, ESP_MAC_WIFI_STA);
    out[0] = 0x80; out[1] = 0x1f; out[2] = 0x12;
    out[3] = 0xff; out[4] = 0xfe;
    out[5] = base_mac[3]; out[6] = base_mac[4]; out[7] = base_mac[5];
}

void cfg_load(void)
{
    // nothing is compiled in: with nothing saved, the hub opens its setup access point
    memset(&g_cfg, 0, sizeof g_cfg);
    cfg_default_address(g_cfg.hub_mac);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t l;
#define LOAD(key, field) l = sizeof g_cfg.field; nvs_get_str(h, key, g_cfg.field, &l);
        STR_FIELDS(LOAD)
#undef LOAD
        uint16_t p = 0;
        if (nvs_get_u16(h, "mqp", &p) == ESP_OK && p > 0) g_cfg.mqtt_port = p;
        uint8_t t = 0;
        if (nvs_get_u8(h, "toggle", &t) == ESP_OK) g_cfg.toggle_on_in = t != 0;
        if (nvs_get_u8(h, "batt", &t) == ESP_OK && t < HUB_BATT_TYPES) g_cfg.battery_type = t;
        if (nvs_get_u8(h, "listen", &t) == ESP_OK) g_cfg.listen = t != 0;
        l = 8; nvs_get_blob(h, "mac", g_cfg.hub_mac, &l);
        nvs_close(h);
    }
    cfg_sanitize(&g_cfg);
}

static void trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
}

void cfg_sanitize(hub_cfg_t *c)
{
    trim(c->mqtt_host);
    trim(c->mqtt_prefix);
    trim(c->disc_prefix);
    trim(c->ntp);
    trim(c->tz);

    // Uppercase 2-letter ISO country code; default to GB if invalid
    if (isalpha((unsigned char)c->country[0]) && isalpha((unsigned char)c->country[1])) {
        c->country[0] = (char)toupper((unsigned char)c->country[0]);
        c->country[1] = (char)toupper((unsigned char)c->country[1]);
        c->country[2] = '\0';
        if (!strcmp(c->country, "UK")) strcpy(c->country, "GB");
    } else {
        strcpy(c->country, "GB");
    }
    if (!c->mqtt_port) c->mqtt_port = 1883;
    if (!c->mqtt_prefix[0]) strcpy(c->mqtt_prefix, "sureflap");
    if (!c->disc_prefix[0]) strcpy(c->disc_prefix, "homeassistant");
    if (!c->cf_lock[0]) strcpy(c->cf_lock, "18:30");
    if (!c->cf_unlock[0]) strcpy(c->cf_unlock, "06:00");
    if (!c->tz[0]) strlcpy(c->tz, DEFAULT_TZ, sizeof c->tz);
    if (!c->ntp[0]) strlcpy(c->ntp, DEFAULT_NTP, sizeof c->ntp);
}

bool cfg_is_ready(void)
{
    return g_cfg.wifi5_ssid[0] != '\0';
}
