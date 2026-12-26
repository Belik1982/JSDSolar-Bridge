#include "config_store.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_attr.h"

static const char *TAG = "cfg";
static const char *NVS_NS = "jsd_cfg";

struct RtcBootGuard {
    uint32_t magic;
    uint32_t bad_boots;
    uint32_t safe_retries; // automatic reboots out of safe mode since last healthy normal boot
};

static constexpr uint32_t BOOT_GUARD_MAGIC = 0x4A534432U; // "JSD2"
RTC_NOINIT_ATTR static RtcBootGuard s_boot_guard;

void config_store_set_defaults(AppConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    strncpy(cfg->hostname, "jsdsolar", sizeof(cfg->hostname) - 1);
    strncpy(cfg->ap_pass, "12345678", sizeof(cfg->ap_pass) - 1);

    cfg->modbus_slave_id = 1;
    cfg->modbus_baud = 9600;
    cfg->modbus_poll_ms = 5000;
    cfg->modbus_wifi_icon = true;
    cfg->modbus_time_sync = false;

    cfg->bms_enabled = true;
    cfg->bms_addr_type = 0;
    cfg->bms_proto = BMS_PROTO_AUTO;
    cfg->bms_mode = BMS_MODE_CONTINUOUS;
    cfg->bms_poll_s = 15;

    cfg->push_enabled = false;
    cfg->push_method = 0;
    cfg->push_auth_type = PUSH_AUTH_NONE;
    cfg->push_interval_s = 15;
    cfg->push_insecure_tls = false;

    strncpy(cfg->web_user, "admin", sizeof(cfg->web_user) - 1);
    cfg->web_pass[0] = '\0';
    cfg->inv_write_enabled = false;
    strncpy(cfg->tz_posix, "EET-2EEST,M3.5.0/3,M10.5.0/4", sizeof(cfg->tz_posix) - 1);
}

static void nvs_get_str_safe(nvs_handle_t h, const char *key, char *dst, size_t dst_sz) {
    size_t len = dst_sz;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        return;
    }
    dst[dst_sz - 1] = '\0';
}

void config_store_load(AppConfig *cfg) {
    config_store_set_defaults(cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "No saved NVS config yet, using defaults");
        return;
    }

    nvs_get_str_safe(h, "wifi_ssid", cfg->wifi_ssid, sizeof(cfg->wifi_ssid));
    nvs_get_str_safe(h, "wifi_pass", cfg->wifi_pass, sizeof(cfg->wifi_pass));
    nvs_get_str_safe(h, "hostname", cfg->hostname, sizeof(cfg->hostname));
    nvs_get_str_safe(h, "ap_pass", cfg->ap_pass, sizeof(cfg->ap_pass));

    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    if (nvs_get_u8(h, "mb_id", &u8) == ESP_OK && u8 >= 1 && u8 <= 247) cfg->modbus_slave_id = u8;
    if (nvs_get_u32(h, "mb_baud", &u32) == ESP_OK && (u32 == 9600 || u32 == 19200 || u32 == 38400 || u32 == 115200)) cfg->modbus_baud = u32;
    if (nvs_get_u32(h, "mb_poll", &u32) == ESP_OK && u32 >= 1000 && u32 <= 60000) cfg->modbus_poll_ms = u32;
    if (nvs_get_u8(h, "mb_wicon", &u8) == ESP_OK) cfg->modbus_wifi_icon = (u8 != 0);
    if (nvs_get_u8(h, "mb_tsync", &u8) == ESP_OK) cfg->modbus_time_sync = (u8 != 0);

    if (nvs_get_u8(h, "bms_en", &u8) == ESP_OK) cfg->bms_enabled = (u8 != 0);
    nvs_get_str_safe(h, "bms_mac", cfg->bms_mac, sizeof(cfg->bms_mac));
    if (nvs_get_u8(h, "bms_atype", &u8) == ESP_OK) cfg->bms_addr_type = u8 ? 1 : 0;
    if (nvs_get_u8(h, "bms_proto", &u8) == ESP_OK && u8 <= 2) cfg->bms_proto = u8;
    if (nvs_get_u8(h, "bms_mode", &u8) == ESP_OK && u8 <= 1) cfg->bms_mode = u8;
    if (nvs_get_u16(h, "bms_poll", &u16) == ESP_OK && u16 >= 5 && u16 <= 3600) cfg->bms_poll_s = u16;

    if (nvs_get_u8(h, "push_en", &u8) == ESP_OK) cfg->push_enabled = (u8 != 0);
    nvs_get_str_safe(h, "push_url", cfg->push_url, sizeof(cfg->push_url));
    if (nvs_get_u8(h, "push_meth", &u8) == ESP_OK && u8 <= 1) cfg->push_method = u8;
    if (nvs_get_u8(h, "push_auth", &u8) == ESP_OK && u8 <= 2) cfg->push_auth_type = u8;
    nvs_get_str_safe(h, "push_usr", cfg->push_user, sizeof(cfg->push_user));
    nvs_get_str_safe(h, "push_sec", cfg->push_secret, sizeof(cfg->push_secret));
    if (nvs_get_u16(h, "push_int", &u16) == ESP_OK && u16 >= 5 && u16 <= 3600) cfg->push_interval_s = u16;
    if (nvs_get_u8(h, "push_insec", &u8) == ESP_OK) cfg->push_insecure_tls = (u8 != 0);

    nvs_get_str_safe(h, "web_user", cfg->web_user, sizeof(cfg->web_user));
    nvs_get_str_safe(h, "web_pass", cfg->web_pass, sizeof(cfg->web_pass));
    if (nvs_get_u8(h, "inv_wr_en", &u8) == ESP_OK) cfg->inv_write_enabled = (u8 != 0);
    nvs_get_str_safe(h, "tz_posix", cfg->tz_posix, sizeof(cfg->tz_posix));

    nvs_close(h);
    ESP_LOGI(TAG, "Loaded NVS config (ssid='%s', bms='%s', push=%d)",
             cfg->wifi_ssid, cfg->bms_mac, (int)cfg->push_enabled);
}

bool config_store_save(const AppConfig *cfg) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return false;
    }

    esp_err_t e = ESP_OK;
    auto chk = [&](esp_err_t r) { if (r != ESP_OK && e == ESP_OK) e = r; };

    chk(nvs_set_str(h, "wifi_ssid", cfg->wifi_ssid));
    chk(nvs_set_str(h, "wifi_pass", cfg->wifi_pass));
    chk(nvs_set_str(h, "hostname", cfg->hostname));
    chk(nvs_set_str(h, "ap_pass", cfg->ap_pass));

    chk(nvs_set_u8(h, "mb_id", cfg->modbus_slave_id));
    chk(nvs_set_u32(h, "mb_baud", cfg->modbus_baud));
    chk(nvs_set_u32(h, "mb_poll", cfg->modbus_poll_ms));
    chk(nvs_set_u8(h, "mb_wicon", cfg->modbus_wifi_icon ? 1 : 0));
    chk(nvs_set_u8(h, "mb_tsync", cfg->modbus_time_sync ? 1 : 0));

    chk(nvs_set_u8(h, "bms_en", cfg->bms_enabled ? 1 : 0));
    chk(nvs_set_str(h, "bms_mac", cfg->bms_mac));
    chk(nvs_set_u8(h, "bms_atype", cfg->bms_addr_type));
    chk(nvs_set_u8(h, "bms_proto", cfg->bms_proto));
    chk(nvs_set_u8(h, "bms_mode", cfg->bms_mode));
    chk(nvs_set_u16(h, "bms_poll", cfg->bms_poll_s));

    chk(nvs_set_u8(h, "push_en", cfg->push_enabled ? 1 : 0));
    chk(nvs_set_str(h, "push_url", cfg->push_url));
    chk(nvs_set_u8(h, "push_meth", cfg->push_method));
    chk(nvs_set_u8(h, "push_auth", cfg->push_auth_type));
    chk(nvs_set_str(h, "push_usr", cfg->push_user));
    chk(nvs_set_str(h, "push_sec", cfg->push_secret));
    chk(nvs_set_u16(h, "push_int", cfg->push_interval_s));
    chk(nvs_set_u8(h, "push_insec", cfg->push_insecure_tls ? 1 : 0));

    chk(nvs_set_str(h, "web_user", cfg->web_user));
    chk(nvs_set_str(h, "web_pass", cfg->web_pass));
    chk(nvs_set_u8(h, "inv_wr_en", cfg->inv_write_enabled ? 1 : 0));
    chk(nvs_set_str(h, "tz_posix", cfg->tz_posix));

    if (e == ESP_OK) {
        err = nvs_commit(h);
    } else {
        err = e;
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS save failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

void config_store_apply_tz(const char *tz_posix) {
    const char *tz = (tz_posix && tz_posix[0]) ? tz_posix : "UTC0";
    setenv("TZ", tz, 1);
    tzset();
    ESP_LOGI(TAG, "Applied TZ='%s'", tz);
}

static void schedule_set_defaults(ScheduleConfig *sc) {
    memset(sc, 0, sizeof(*sc));
    sc->enabled = false;
    // Rule 0 (disabled example): 23:00 -> 07:00 PV+Grid charge up to 95% SOC
    sc->rules[0] = {0, 23, 0, 7, 0, 0, 0, 95};
    // Rule 1 (disabled example): 07:00 -> 23:00 Solar Only charge
    sc->rules[1] = {0, 7, 0, 23, 0, 0, 1, 0};
}

void config_store_load_schedule(ScheduleConfig *sc) {
    if (!sc) return;
    schedule_set_defaults(sc);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;

    ScheduleConfig tmp = {};
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, "sched_v1", &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        sc->enabled = tmp.enabled;
        for (size_t i = 0; i < MAX_SCHED_RULES; ++i) {
            SchedRule r = tmp.rules[i];
            r.enabled = r.enabled ? 1 : 0;
            if (r.start_h > 23) r.start_h = 0;
            if (r.start_m > 59) r.start_m = 0;
            if (r.end_h > 23) r.end_h = 0;
            if (r.end_m > 59) r.end_m = 0;
            if (r.action > 2) { r.action = 0; r.enabled = 0; }
            if (r.action == 1) {
                if (r.value < 10) r.value = 10;
                if (r.value > 100) r.value = 100;
            } else if (r.value > 3) {
                r.value = 0;
            }
            if (r.max_soc != 0 && (r.max_soc < 20 || r.max_soc > 100)) r.max_soc = 0;
            sc->rules[i] = r;
        }
    }
    nvs_close(h);
}

bool config_store_save_schedule(const ScheduleConfig *sc) {
    if (!sc) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(h, "sched_v1", sc, sizeof(*sc));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Schedule NVS save failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool config_store_save_inv_snapshot(const uint16_t r4100[26], const uint16_t r411a[25]) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    uint16_t blob[51];
    size_t len = 0;
    if (nvs_get_blob(h, "inv_snap", nullptr, &len) == ESP_OK && len == sizeof(blob)) {
        nvs_close(h);
        return true; // Keep the original baseline across reboots
    }
    memcpy(blob, r4100, 26 * sizeof(uint16_t));
    memcpy(blob + 26, r411a, 25 * sizeof(uint16_t));
    esp_err_t err = nvs_set_blob(h, "inv_snap", blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) ESP_LOGI(TAG, "Saved WF_UserSet baseline snapshot to NVS");
    return err == ESP_OK;
}

bool config_store_factory_reset(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

uint32_t config_store_record_boot(int reset_reason) {
    if (s_boot_guard.magic != BOOT_GUARD_MAGIC) {
        s_boot_guard.magic = BOOT_GUARD_MAGIC;
        s_boot_guard.bad_boots = 0;
        s_boot_guard.safe_retries = 0;
    }
    if (reset_reason == ESP_RST_PANIC || reset_reason == ESP_RST_INT_WDT ||
        reset_reason == ESP_RST_TASK_WDT || reset_reason == ESP_RST_WDT) {
        s_boot_guard.bad_boots++;
    } else if (reset_reason == ESP_RST_POWERON) {
        s_boot_guard.bad_boots = 0;
        s_boot_guard.safe_retries = 0;
    }
    return s_boot_guard.bad_boots;
}

void config_store_mark_boot_healthy(void) {
    s_boot_guard.magic = BOOT_GUARD_MAGIC;
    s_boot_guard.bad_boots = 0;
}

bool config_store_take_safe_retry(uint32_t max_retries) {
    if (s_boot_guard.safe_retries >= max_retries) return false;
    s_boot_guard.safe_retries++;
    s_boot_guard.bad_boots = 0; // next boot runs in normal mode
    return true;
}

void config_store_clear_safe_retries(void) {
    s_boot_guard.safe_retries = 0;
}

bool config_store_handle_pwr_cycle(int reset_reason, AppConfig *cfg) {
    if (!cfg) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;

    uint8_t cnt = 0;
    if (nvs_get_u8(h, "pw_rst", &cnt) != ESP_OK) cnt = 0;

    if (cfg->web_pass[0] == '\0') {
        if (cnt != 0) {
            nvs_set_u8(h, "pw_rst", 0);
            nvs_commit(h);
        }
        nvs_close(h);
        return false;
    }

    if (reset_reason != ESP_RST_POWERON && reset_reason != ESP_RST_BROWNOUT) {
        nvs_close(h);
        return (cnt != 0);
    }

    if (cnt < 255) cnt++;
    if (cnt >= 5) {
        cfg->web_pass[0] = '\0';
        cfg->inv_write_enabled = false;
        nvs_set_str(h, "web_pass", "");
        nvs_set_u8(h, "inv_wr_en", 0);
        nvs_set_u8(h, "pw_rst", 0);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGW(TAG, "5x rapid power-cycle detected: Web UI password cleared and inverter write locked!");
        return false;
    }

    nvs_set_u8(h, "pw_rst", cnt);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "Power-cycle password reset counter: %u/5 (clears at 15s uptime)", (unsigned)cnt);
    return true;
}

void config_store_clear_pwr_cycle(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t cnt = 0;
    if (nvs_get_u8(h, "pw_rst", &cnt) == ESP_OK && cnt != 0) {
        nvs_set_u8(h, "pw_rst", 0);
        nvs_commit(h);
        ESP_LOGI(TAG, "Power-cycle password reset counter cleared after 15s uptime");
    }
    nvs_close(h);
}
