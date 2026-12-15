// Link state shown on the on-board RGB LED.
#pragma once

// WS2812 LED of the Waveshare ESP32-C5-MINI-KIT and of the ESP32-C5-DevKitC-1.
// Set to -1 on a board without it.
#define HUB_LED_GPIO 27

typedef enum {
    LED_NO_WIFI,      // red, blinking
    LED_SEARCHING,    // Wi-Fi up, no recent check-in of the flap: orange, blinking
    LED_FLAP,         // the flap checks in, no pet with a known location: green
    LED_LISTENING,    // listening mode, nothing is sent: blue
    LED_PETS_IN,      // the flap checks in, every pet with a known location is inside: green
    LED_PETS_OUT,     // the flap checks in, a pet is outside: purple
} led_state_t;

// Shows what state() returns, asked twice a second.
void status_led_start(led_state_t (*state)(void));
