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
# Build the keystream-seed variant (records-mode session 0x9887): the offline pins live in
# flap.c learn_key(); the bytes that still need an external source (the official hub's
# boot-window command capture) come in as flags, k[11] has two candidates:
# idf.py -DPIN_CIPHER=1 -DCIPHER_SEED=1 -DSEED_K9=0x?? -DSEED_K11=0x69 \
#       -DSEED_K15=0x?? -DSEED_K16=0x?? -DSEED_K17=0x?? build
if(CIPHER_SEED)
    # Unset flags mean "byte unknown": the seed loop skips a zero, the command just
    # fails the flap's checksum as it does today.
    if(NOT SEED_K9)
        set(SEED_K9 0x00)
    endif()
    if(NOT SEED_K11)
        set(SEED_K11 0x69)
    endif()
    if(NOT SEED_K15)
        set(SEED_K15 0x00)
    endif()
    if(NOT SEED_K16)
        set(SEED_K16 0x00)
    endif()
    if(NOT SEED_K17)
        set(SEED_K17 0x00)
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CIPHER_SEED
        SEED_K9=${SEED_K9} SEED_K11=${SEED_K11}
        SEED_K15=${SEED_K15} SEED_K16=${SEED_K16} SEED_K17=${SEED_K17})
    # SEED_RECORDS=1 additionally marks f->st.records.key valid+seeded so the
    # fork actually starts sending commands; omit it for smoke builds, which
    # must change no behaviour.
    if(SEED_RECORDS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SEED_RECORDS=1)
    endif()
endif()
