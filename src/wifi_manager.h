#pragma once

#include <stddef.h>
#include "app_state.h"

void wifi_manager_init(bool force_recovery_ap);
void wifi_manager_reconfigure(void);
void wifi_manager_force_ap(void);
void wifi_manager_apply_ap_config(void); // no-op unless the AP is currently active
size_t wifi_manager_scan(WifiScanItem *out_items, size_t max_items);
