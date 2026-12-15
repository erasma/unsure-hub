// Persistent hub settings (NVS namespace "sfhub").
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define NVS_NS       "sfhub"
#define HUB_HOSTNAME "unsure-hub"
#define HUB_AP_SSID  "SureFlap-hub"    // setup access point

typedef struct {
    // Wi-Fi
    char wifi5_ssid[33];
    char wifi5_pass[65];
    char country[4];
    uint8_t hub_mac[8];
    // MQTT / Home Assistant
    char mqtt_host[65];
    uint16_t mqtt_port;
    char mqtt_user[65];
    char mqtt_pass[65];
    char mqtt_prefix[33];
    char disc_prefix[33];
    // Flap
    char pets[272];             // "1:Luna,2:Milo"
    char chips[200];            // chip numbers by slot, "1:250268500000001"
    char ignored[136];          // chips of forgotten pets, "250268500000001,0a1b2c3d4e"
    bool toggle_on_in;
    uint8_t battery_type;       // HUB_BATT_*: the cells in the flap, for the battery percentage
    char cf_lock[6];            // curfew times, "HH:MM"
    char cf_unlock[6];
    char cf_more[40];           // other windows of the curfew of the hub, "HH:MM-HH:MM,,HH:MM-HH:MM"
    // Clock
    char tz[48];                // POSIX TZ string
    char ntp[65];
    // OTA uploads and web interface (user "admin")
    char ota_pass[65];
    // Listening mode (status page): the flap talks to another hub, nothing is sent
    bool listen;
} hub_cfg_t;

enum { HUB_BATT_ALKALINE, HUB_BATT_NIMH4, HUB_BATT_NIMH5, HUB_BATT_TYPES };

extern hub_cfg_t g_cfg;

// The radio address built from the MAC of this chip, used until another is chosen.
void cfg_default_address(uint8_t out[8]);
void cfg_load(void);
void cfg_save(void);
void cfg_sanitize(hub_cfg_t *c);
bool cfg_is_ready(void);        // enough to join the network
