#include "captive_dns.h"

#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define QUERY_MAX  512
#define HEADER_LEN 12
#define ANSWER_LEN 16

static const char *TAG = "dns";
static uint32_t s_addr;    // network byte order

// Turns the query in p into its response, in place (p has ANSWER_LEN spare bytes).
// Returns the response length, or 0 to ignore the packet.
static size_t build_response(uint8_t *p, size_t len)
{
    // only standard queries with a single question
    if (len < HEADER_LEN || (p[2] & 0xF8) || p[4] || p[5] != 1) return 0;
    size_t i = HEADER_LEN;
    while (i < len && p[i]) {
        if (p[i] & 0xC0) return 0;
        i += p[i] + 1;
    }
    if (i + 5 > len) return 0;
    // A / IN gets the hub address; other types (AAAA, HTTPS...) an empty answer
    bool is_a = !p[i + 1] && p[i + 2] == 1 && !p[i + 3] && p[i + 4] == 1;
    size_t n = i + 5;    // what follows the question (EDNS) is dropped

    p[2] = 0x84 | (p[2] & 0x01);    // response, authoritative, "recursion desired" copied
    p[3] = 0x80;                    // recursion available, no error
    memset(p + 6, 0, 6);            // answer, authority and additional counts
    if (is_a) {
        p[7] = 1;
        const uint8_t record[ANSWER_LEN - 4] = {
            0xC0, HEADER_LEN,    // name: pointer to the question
            0, 1, 0, 1,          // A, IN
            0, 0, 0, 10,         // TTL in seconds
            0, 4,                // address length
        };
        memcpy(p + n, record, sizeof record);
        memcpy(p + n + sizeof record, &s_addr, 4);
        n += ANSWER_LEN;
    }
    return n;
}

static void dns_task(void *arg)
{
    int s = (int)(intptr_t)arg;
    static uint8_t packet[QUERY_MAX + ANSWER_LEN];
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof from;
        int len = recvfrom(s, packet, QUERY_MAX, 0, (struct sockaddr *)&from, &from_len);
        if (len < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        size_t n = build_response(packet, (size_t)len);
        if (n) sendto(s, packet, n, 0, (struct sockaddr *)&from, from_len);
    }
}

void captive_dns_start(uint32_t addr)
{
    s_addr = addr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (s < 0 || bind(s, (struct sockaddr *)&local, sizeof local) != 0 ||
        xTaskCreate(dns_task, "dns", 3072, (void *)(intptr_t)s, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the captive portal DNS server");
        if (s >= 0) close(s);
    }
}
