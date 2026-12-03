#include "hub_config.h"

#include <ctype.h>
#include <string.h>
#include "esp_mac.h"
#include "nvs.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef WIFI5_SSID
#define WIFI5_SSID ""
#endif
#ifndef WIFI5_PASS
#define WIFI5_PASS ""
#endif
#ifndef WIFI_COUNTRY
#define WIFI_COUNTRY "GB"
#endif
#ifndef MQTT_HOST
#define MQTT_HOST ""
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef MQTT_USER
#define MQTT_USER ""
#endif
#ifndef MQTT_PASS
#define MQTT_PASS ""
#endif
#ifndef PETS
#define PETS ""
#endif
#ifndef CHIPS
#define CHIPS ""
#endif
#ifndef TIMEZONE
#define TIMEZONE "CET-1CEST,M3.5.0,M10.5.0/3"
#endif
#ifndef NTP_SERVER
#define NTP_SERVER "pool.ntp.org"
#endif
#ifndef OTA_PASS
#define OTA_PASS ""
#endif

hub_cfg_t g_cfg;

// NVS key <-> string field
#define STR_FIELDS(X) \
    X("w5s", wifi5_ssid) X("w5p", wifi5_pass) X("cc", country) \
    X("mqh", mqtt_host) X("mqu", mqtt_user) X("mqw", mqtt_pass) X("mqpre", mqtt_prefix) X("mqdis", disc_prefix) \
    X("pets", pets) X("chips", chips) X("ignored", ignored) X("cflk", cf_lock) X("cfun", cf_unlock) X("tz", tz) X("ntp", ntp) X("adm", ota_pass)

#define SET_STR(field, value) strlcpy(g_cfg.field, value, sizeof g_cfg.field)

void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
#define SAVE(key, field) nvs_set_str(h, key, g_cfg.field);
    STR_FIELDS(SAVE)
#undef SAVE
    nvs_set_u16(h, "mqp", g_cfg.mqtt_port);
    nvs_set_u8(h, "toggle", g_cfg.toggle_on_in);
    nvs_set_u8(h, "listen", g_cfg.listen);
    nvs_set_blob(h, "mac", g_cfg.hub_mac, 8);
    nvs_commit(h);
    nvs_close(h);
}

void cfg_load(void)
{
    memset(&g_cfg, 0, sizeof g_cfg);
    SET_STR(wifi5_ssid, WIFI5_SSID);
    SET_STR(wifi5_pass, WIFI5_PASS);
    SET_STR(country, WIFI_COUNTRY);
    SET_STR(mqtt_host, MQTT_HOST);
    SET_STR(mqtt_user, MQTT_USER);
    SET_STR(mqtt_pass, MQTT_PASS);
    SET_STR(pets, PETS);
    SET_STR(chips, CHIPS);
    SET_STR(tz, TIMEZONE);
    SET_STR(ntp, NTP_SERVER);
    SET_STR(ota_pass, OTA_PASS);
    g_cfg.mqtt_port = MQTT_PORT;

#ifdef HUB_EUI64_INIT
    uint8_t def_mac[8] = HUB_EUI64_INIT;
    memcpy(g_cfg.hub_mac, def_mac, 8);
#else
    uint8_t base_mac[6] = { 0 };
    esp_read_mac(base_mac, ESP_MAC_WIFI_STA);
    g_cfg.hub_mac[0] = 0x80; g_cfg.hub_mac[1] = 0x1f; g_cfg.hub_mac[2] = 0x12;
    g_cfg.hub_mac[3] = 0xff; g_cfg.hub_mac[4] = 0xfe;
    g_cfg.hub_mac[5] = base_mac[3]; g_cfg.hub_mac[6] = base_mac[4]; g_cfg.hub_mac[7] = base_mac[5];
#endif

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
    if (!c->tz[0]) strlcpy(c->tz, TIMEZONE, sizeof c->tz);
    if (!c->ntp[0]) strlcpy(c->ntp, NTP_SERVER, sizeof c->ntp);
}

bool cfg_is_ready(void)
{
    return g_cfg.wifi5_ssid[0] != '\0';
}
