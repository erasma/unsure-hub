idf_component_register(
    SRCS "main.c" "hub_config.c" "flap.c" "bridge.c" "web_ui.c" "ota.c" "captive_dns.c" "debug_log.c" "status_led.c"
         "listen.c" "record.c" "capture.c" "cipher.c"
    INCLUDE_DIRS "."
    # web pages; also listed in platformio.ini (board_build.embed_txtfiles)
    EMBED_TXTFILES "../data/index.html" "../data/config.html" "../data/message.html"
                   "../data/style.css" "../data/app.js"
    REQUIRES nvs_flash esp_wifi esp_netif esp_event ieee802154 lwip app_update esp_coex esp_timer esp_hw_support
             mqtt json esp_http_server mbedtls mdns led_strip
)
# Build the cipher pin-down variant (sends our own 0x0E once, no flap commands):
# idf.py -DPIN_CIPHER=1 build  -- the normal build stays untouched
if(PIN_CIPHER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CIPHER_PIN)
endif()