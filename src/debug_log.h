// Recent debug lines, kept in memory for the status page.
#pragma once

#include <stdint.h>
#include <time.h>

#define DEBUG_LOG_LINES 60
#define DEBUG_LOG_TEXT  280    // a tag and the longest frame (127 bytes) in hex

typedef struct {
    time_t time;       // of the last occurrence
    uint16_t count;    // repeated lines are merged
    char text[DEBUG_LOG_TEXT];
} debug_line_t;

// Records "<tag><detail>". The status page shows the lines without a password: no key in them.
void debug_log_add(const char *tag, const char *detail);
// Forgets the lines. The numbering of the next ones goes on.
void debug_log_clear(void);
// Copies the lines into out (DEBUG_LOG_LINES entries), oldest first. Returns their number,
// and in first that of the oldest one, lines being numbered from 0 since the start.
int debug_log_copy(debug_line_t *out, uint32_t *first);
