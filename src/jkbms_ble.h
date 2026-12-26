#pragma once

#include <stdint.h>

void jkbms_ble_init(void);
void jkbms_ble_apply_config(void);
bool jkbms_ble_start_scan(void);
void jkbms_ble_pause(uint32_t seconds);
