#include "debug_log.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static debug_line_t s_lines[DEBUG_LOG_LINES];    // ring buffer
static int s_next, s_count;
static uint32_t s_total;    // lines created since the start

static bool starts_with(const char *s, const char *prefix)
{
    return !strncmp(s, prefix, strlen(prefix));
}

// A check-in of the flap and, in listening mode, the reply of the other hub to it.
static bool is_idle(const char *s)
{
    return starts_with(s, "online ") || starts_with(s, "txsleep ");
}

// The line that a new one repeats, or NULL. Those are sent every 5.56 s or in bursts: only
// the latest one is kept, with a count. It is the last line, except that a check-in and its
// reply alternate. Called inside the critical section.
static debug_line_t *repeated(const char *tag)
{
    bool idle = is_idle(tag);
    if (!idle && !starts_with(tag, "beaconreq ")) return NULL;
    for (int back = 1; back <= 2 && back <= s_count; back++) {
        debug_line_t *line = &s_lines[(s_next + DEBUG_LOG_LINES - back) % DEBUG_LOG_LINES];
        if (starts_with(line->text, tag)) return line;
        if (!idle || !is_idle(line->text)) break;
    }
    return NULL;
}

void debug_log_add(const char *tag, const char *detail)
{
    debug_line_t line = { .time = time(NULL), .count = 1 };
    snprintf(line.text, sizeof line.text, "%s%s", tag, detail);

    taskENTER_CRITICAL(&s_mux);
    debug_line_t *same = repeated(tag);
    if (same) {
        if (same->count < UINT16_MAX) line.count = same->count + 1;
        *same = line;
    } else {
        s_lines[s_next] = line;
        s_next = (s_next + 1) % DEBUG_LOG_LINES;
        if (s_count < DEBUG_LOG_LINES) s_count++;
        s_total++;
    }
    taskEXIT_CRITICAL(&s_mux);
}

void debug_log_clear(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_count = 0;
    taskEXIT_CRITICAL(&s_mux);
}

int debug_log_copy(debug_line_t *out, uint32_t *first)
{
    taskENTER_CRITICAL(&s_mux);
    int count = s_count;
    *first = s_total - (uint32_t)count;
    for (int i = 0; i < count; i++) {
        out[i] = s_lines[(s_next + DEBUG_LOG_LINES - count + i) % DEBUG_LOG_LINES];
    }
    taskEXIT_CRITICAL(&s_mux);
    return count;
}

void debug_log_snapshot(debug_log_view_t *view)
{
    taskENTER_CRITICAL(&s_mux);
    view->count = s_count;
    view->first = s_total - (uint32_t)s_count;
    view->start = (s_next + DEBUG_LOG_LINES - s_count) % DEBUG_LOG_LINES;
    taskEXIT_CRITICAL(&s_mux);
}

bool debug_log_read(const debug_log_view_t *view, int i, debug_line_t *out)
{
    if (i < 0 || i >= view->count) return false;
    taskENTER_CRITICAL(&s_mux);
    *out = s_lines[(view->start + i) % DEBUG_LOG_LINES];
    taskEXIT_CRITICAL(&s_mux);
    return true;
}
