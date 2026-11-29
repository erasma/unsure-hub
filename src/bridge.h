// Embedded bridge: decodes the flap frames and talks MQTT / Home Assistant directly.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "flap.h"

typedef struct {
    flap_t flap;            // snapshot of the protocol state
    bool mqtt_connected;
    bool time_valid;
    char time[20];          // local "YYYY-MM-DD HH:MM:SS"
} bridge_status_t;

// Call once, after esp_netif_init().
void bridge_start(void);

// Non-blocking, safe from any task (ignored before bridge_start).
void bridge_on_frame(const uint8_t *p, int n);
void bridge_on_tx(bool acked);
// Calibration of the passages of long reports, see flap_assign_chip and flap_label_passage.
void bridge_assign_chip(uint32_t passage, int slot);
void bridge_label_passage(uint32_t passage, bool going_out);
void bridge_reset_calibration(void);
// Adds the pet of a chip number read from the flap, see flap_add_pet.
void bridge_add_pet(const uint8_t number[FLAP_CHIP_LEN], const char *name);
// Sets the location of a pet by hand: FLAP_LOC_INSIDE or FLAP_LOC_OUTSIDE, see flap_set_pet_location.
void bridge_set_pet_location(int slot, int location);

void bridge_get_status(bridge_status_t *out);
// A passage as published over MQTT and listed by the web page. The caller frees it.
cJSON *bridge_passage_json(const flap_t *f, const flap_passage_t *p);
