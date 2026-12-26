#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum EventCode : uint8_t {
    EV_BOOT          = 1,
    EV_GRID_LOST     = 2,
    EV_GRID_RESTORED = 3,
    EV_MODE_BYPASS   = 4,
    EV_MODE_BATTERY  = 5,
    EV_LOW_SOC       = 6,
    EV_HIGH_DELTA    = 7,
    EV_INV_FAULT     = 8,
    EV_INV_ALARM     = 9,
    EV_BMS_OFFLINE   = 10,
    EV_BMS_ONLINE    = 11,
    EV_SCHED_APPLIED = 12,
    EV_SCHED_ERR     = 13,
};

typedef bool (*HistChunkFn)(const char *data, size_t len, void *ctx);

size_t metrics_render_prometheus(char *buf, size_t max_len);
size_t metrics_render_status_json(char *buf, size_t max_len);
bool metrics_stream_history_json(const char *range, HistChunkFn emit, void *ctx);

void metrics_record_event(uint8_t code, uint8_t sev, int16_t v1, int32_t v2);
bool metrics_stream_events_json(HistChunkFn emit, void *ctx);

void metrics_push_init(void);
int metrics_push_trigger_test(void); // Thread-safe: runs HTTP/HTTPS in metrics_push_task
