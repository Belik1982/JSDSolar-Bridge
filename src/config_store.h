#pragma once

#include "app_state.h"

void config_store_set_defaults(AppConfig *cfg);
void config_store_load(AppConfig *cfg);
bool config_store_save(const AppConfig *cfg);
void config_store_apply_tz(const char *tz_posix);
void config_store_load_schedule(ScheduleConfig *sc);
bool config_store_save_schedule(const ScheduleConfig *sc);
bool config_store_save_inv_snapshot(const uint16_t r4100[26], const uint16_t r411a[25]);
bool config_store_factory_reset(void);

// Boot-loop protection in RTC_NOINIT memory
uint32_t config_store_record_boot(int reset_reason);
void config_store_mark_boot_healthy(void);
bool config_store_take_safe_retry(uint32_t max_retries); // false = automatic safe-mode exits exhausted
void config_store_clear_safe_retries(void);

// Password-only recovery via 5x rapid power-cycles (< 15s uptime each)
bool config_store_handle_pwr_cycle(int reset_reason, AppConfig *cfg);
void config_store_clear_pwr_cycle(void);
