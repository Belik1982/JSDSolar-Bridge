#include "log_buffer.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

static constexpr size_t LOG_RING_SIZE = 12288;

static char s_ring[LOG_RING_SIZE];
static size_t s_head = 0; // next write pos
static size_t s_used = 0; // bytes currently valid
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig_vprintf = nullptr;

static void ring_append(const char *data, size_t len) {
    if (!data || len == 0) return;
    if (len >= LOG_RING_SIZE) {
        data += (len - LOG_RING_SIZE);
        len = LOG_RING_SIZE;
    }
    portENTER_CRITICAL(&s_log_mux);
    for (size_t i = 0; i < len; ++i) {
        s_ring[s_head] = data[i];
        s_head = (s_head + 1) % LOG_RING_SIZE;
        if (s_used < LOG_RING_SIZE) {
            s_used++;
        }
    }
    portEXIT_CRITICAL(&s_log_mux);
}

static int custom_vprintf(const char *fmt, va_list args) {
    char line[384];
    va_list args_copy;
    va_copy(args_copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, args_copy);
    va_end(args_copy);

    if (n > 0) {
        size_t len = (size_t)n;
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        ring_append(line, len);
    }

    if (s_orig_vprintf) {
        return s_orig_vprintf(fmt, args);
    }
    return n;
}

void log_buffer_init(void) {
    if (!s_orig_vprintf) {
        s_orig_vprintf = esp_log_set_vprintf(custom_vprintf);
    }
}

size_t log_buffer_read(char *out, size_t max_len) {
    if (!out || max_len == 0) return 0;
    portENTER_CRITICAL(&s_log_mux);
    size_t to_copy = s_used;
    if (to_copy >= max_len) {
        to_copy = max_len - 1;
    }
    size_t start = (s_head + LOG_RING_SIZE - to_copy) % LOG_RING_SIZE;
    size_t first = LOG_RING_SIZE - start;
    if (first > to_copy) first = to_copy;
    memcpy(out, s_ring + start, first);
    if (to_copy > first) {
        memcpy(out + first, s_ring, to_copy - first);
    }
    out[to_copy] = '\0';
    portEXIT_CRITICAL(&s_log_mux);
    return to_copy;
}
