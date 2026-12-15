#include "status_led.h"

#include <stdbool.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "led";
static led_strip_handle_t s_led;
static led_state_t (*s_state)(void);

static void led_task(void *arg)
{
    // kept dim: the LED stays on for days
    static const uint8_t COLORS[][3] = {    // red, green, blue
        [LED_NO_WIFI]   = { 16, 0, 0 },
        [LED_SEARCHING] = { 16, 6, 0 },
        [LED_FLAP]      = { 0, 8, 0 },
        [LED_LISTENING] = { 0, 0, 16 },
        [LED_PETS_IN]   = { 0, 8, 0 },
        [LED_PETS_OUT]  = { 10, 0, 12 },
    };
    bool lit = false;
    for (;;) {
        led_state_t state = s_state();
        // steady when connected or listening, 1 s blink otherwise
        lit = state == LED_FLAP || state == LED_LISTENING || state == LED_PETS_IN ||
              state == LED_PETS_OUT || !lit;
        const uint8_t *c = COLORS[state];
        // written on every round, which also repairs a corrupted transfer
        led_strip_set_pixel(s_led, 0, lit ? c[0] : 0, lit ? c[1] : 0, lit ? c[2] : 0);
        led_strip_refresh(s_led);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void status_led_start(led_state_t (*state)(void))
{
    if (HUB_LED_GPIO < 0) return;
    const led_strip_config_t strip = {
        .strip_gpio_num = HUB_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    const led_strip_rmt_config_t rmt = { .resolution_hz = 10 * 1000 * 1000 };
    s_state = state;
    if (led_strip_new_rmt_device(&strip, &rmt, &s_led) != ESP_OK ||
        xTaskCreate(led_task, "led", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "cannot drive the status LED on GPIO %d", HUB_LED_GPIO);
    }
}
