#include "app_state.h"
#include "config_store.h"
#include "jkbms_ble.h"
#include "log_buffer.h"
#include "metrics.h"
#include "modbus_jsd.h"
#include "web_server.h"
#include "wifi_manager.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "main";

static constexpr uint32_t SAFE_MODE_REBOOT_S    = 720; // 12 min
static constexpr uint32_t SAFE_MODE_MAX_RETRIES = 3;
static constexpr uint32_t OTA_MIN_FREE_HEAP     = 25000;
static constexpr size_t   OTA_MIN_FREE_BLOCK    = 10240; // fits one 8 KB mbedTLS input buffer

AppConfig        g_cfg;
InverterState    g_inv;
InverterSettings g_inv_cfg;
JkBmsState       g_bms;
SystemState      g_sys;
ScheduleConfig   g_sched;
BleScanItem      g_ble_scan[MAX_BLE_SCAN_ITEMS];
size_t           g_ble_scan_count = 0;
bool             g_ble_scanning = false;
volatile bool    g_ota_in_progress = false;

static SemaphoreHandle_t s_state_mutex = nullptr;
static SemaphoreHandle_t s_net_ble_mutex = nullptr;

void app_state_init(void) {
    memset(&g_inv, 0, sizeof(g_inv));
    memset(&g_inv_cfg, 0, sizeof(g_inv_cfg));
    g_inv_cfg.supported = true;
    memset(&g_bms, 0, sizeof(g_bms));
    memset(&g_sys, 0, sizeof(g_sys));
    memset(&g_sched, 0, sizeof(g_sched));
    memset(g_ble_scan, 0, sizeof(g_ble_scan));
    s_state_mutex = xSemaphoreCreateMutex();
    s_net_ble_mutex = xSemaphoreCreateMutex();
}

void app_state_lock(void) {
    if (s_state_mutex) xSemaphoreTake(s_state_mutex, portMAX_DELAY);
}

void app_state_unlock(void) {
    if (s_state_mutex) xSemaphoreGive(s_state_mutex);
}

bool net_ble_lock(uint32_t timeout_ms) {
    if (!s_net_ble_mutex) return true;
    return xSemaphoreTake(s_net_ble_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void net_ble_unlock(void) {
    if (s_net_ble_mutex) xSemaphoreGive(s_net_ble_mutex);
}

uint32_t app_millis(void) {
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

extern "C" void app_main(void) {
    log_buffer_init();
    app_state_init();

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS (%s)", esp_err_to_name(nvs_err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    esp_reset_reason_t rr = esp_reset_reason();
    uint32_t bad_boots = config_store_record_boot((int)rr);
    bool safe_mode = (bad_boots >= 3);

    config_store_load(&g_cfg);
    config_store_apply_tz(g_cfg.tz_posix);
    config_store_load_schedule(&g_sched);
    bool pwr_rst_armed = config_store_handle_pwr_cycle((int)rr, &g_cfg);

    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (running) {
        esp_ota_get_state_partition(running, &ota_state);
    }

    app_state_lock();
    g_sys.reset_reason = (int)rr;
    if (running) strncpy(g_sys.ota_slot, running->label, sizeof(g_sys.ota_slot) - 1);
    g_sys.ota_pending_verify = (ota_state == ESP_OTA_IMG_PENDING_VERIFY);
    g_sys.free_heap = esp_get_free_heap_size();
    g_sys.min_free_heap = esp_get_minimum_free_heap_size();
    app_state_unlock();

    metrics_record_event(EV_BOOT, (rr == ESP_RST_PANIC || rr == ESP_RST_TASK_WDT || rr == ESP_RST_INT_WDT) ? 2 : 0, (int16_t)rr, 0);

    ESP_LOGI(TAG, "=== %s v%s starting (slot=%s, rr=%d, bad_boots=%lu, safe_mode=%d, pending=%d) ===",
             APP_NAME, APP_VERSION, g_sys.ota_slot, (int)rr,
             (unsigned long)bad_boots, (int)safe_mode, (int)g_sys.ota_pending_verify);

    wifi_manager_init(safe_mode);
    web_server_init();

    if (safe_mode) {
        ESP_LOGE(TAG, "SAFE MODE ACTIVE (bad_boots=%lu): Modbus, BLE and Push disabled for recovery",
                 (unsigned long)bad_boots);
    } else {
        modbus_jsd_init();
        vTaskDelay(pdMS_TO_TICKS(500));
        jkbms_ble_init();
        metrics_push_init();
    }

    esp_task_wdt_add(nullptr);
    bool boot_marked_healthy = false;
    bool safe_retry_armed = safe_mode;

    while (true) {
        esp_task_wdt_reset();

        uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
        uint32_t fheap = esp_get_free_heap_size();
        uint32_t mheap = esp_get_minimum_free_heap_size();

        bool pending = false;
        bool wifi_ok = false;
        bool ap_ok = false;
        bool web_up = false;
        bool has_ssid = false;

        app_state_lock();
        g_sys.uptime_s = up_s;
        g_sys.free_heap = fheap;
        g_sys.min_free_heap = mheap;
        pending = g_sys.ota_pending_verify;
        wifi_ok = g_sys.wifi_connected;
        ap_ok = g_sys.ap_active;
        web_up = g_sys.web_server_up;
        has_ssid = (g_cfg.wifi_ssid[0] != '\0');
        app_state_unlock();

        if (pwr_rst_armed && up_s >= 15) {
            config_store_clear_pwr_cycle();
            pwr_rst_armed = false;
        }

        if (!boot_marked_healthy && up_s >= 180) {
            config_store_mark_boot_healthy();
            if (!safe_mode) config_store_clear_safe_retries();
            boot_marked_healthy = true;
            ESP_LOGI(TAG, "Boot marked healthy after 180s");
        }

        if (safe_retry_armed && up_s >= SAFE_MODE_REBOOT_S && !g_ota_in_progress) {
            safe_retry_armed = false;
            if (config_store_take_safe_retry(SAFE_MODE_MAX_RETRIES)) {
                ESP_LOGW(TAG, "Safe mode: automatic reboot into normal mode");
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
            ESP_LOGE(TAG, "Safe mode: %lu automatic retries exhausted, waiting for manual reboot",
                     (unsigned long)SAFE_MODE_MAX_RETRIES);
        }

        // Delayed Anti-Brick OTA confirmation: requires 45s uptime, web server, healthy heap,
        // and STA connection (or AP if no Wi-Fi SSID configured yet).
        // Uses current heap: min_free_heap never recovers from a single transient dip.
        bool net_healthy = has_ssid ? wifi_ok : ap_ok;
        if (pending && up_s >= 45 && net_healthy && web_up && fheap > OTA_MIN_FREE_HEAP &&
            heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) > OTA_MIN_FREE_BLOCK) {
            if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                app_state_lock();
                g_sys.ota_pending_verify = false;
                app_state_unlock();
                ESP_LOGI(TAG, "OTA image passed health-check and marked VALID (free_heap=%lu)", (unsigned long)fheap);
            }
        } else if (pending && up_s >= 300) {
            ESP_LOGE(TAG, "OTA image failed to reach healthy state within 300s, rolling back!");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
