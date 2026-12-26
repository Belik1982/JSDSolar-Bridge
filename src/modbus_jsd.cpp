#include "modbus_jsd.h"
#include "app_state.h"
#include "config_store.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "modbus_jsd";

static uint32_t s_applied_baud = 0;
static volatile bool s_reapply_cfg = false;

static bool s_sn_read = false;
static bool s_ver_supported = true;
static bool s_ver_read = false;
static bool s_type_supported = true;
static bool s_type_read = false;
static bool s_320_supported = true;
static bool s_330_supported = true;
static bool s_210_supported = true;
static bool s_energy_supported = true;
static bool s_cfg_supported = true;
static bool s_cfg_read = false;
static volatile bool s_req_cfg_refresh = false;

static bool s_time_synced_to_inv = false;
static uint16_t s_last_wifi_icon = 0xFFFF;
static uint32_t s_last_energy_poll_ms = 0;
static uint32_t s_last_wifi_icon_ms = 0;

struct InvWriteSpec {
    const char *key;
    uint16_t addr;
    uint8_t  kind; // 0=enum/uint, 1=bool, 2=volt_24_48, 3=soc, 4=dual_dur, 5=grid_v, 6=chg_curr
    uint16_t min24;
    uint16_t max24;
};

static const InvWriteSpec kInvWriteWhitelist[] = {
    {"out_prio",       0x4102, 0,   0,   3},
    {"op_mode",        0x4103, 0,   0,   2},
    {"chg_prio",       0x4104, 0,   0,   3},
    {"ac_chg_a",       0x4105, 6,  10, 100},
    {"max_chg_idx",    0x4106, 6,   2,  10},
    {"bat_low_v",      0x4108, 2, 206, 250},
    {"bat_shut_v",     0x4109, 2, 200, 240},
    {"bat_bulk_v",     0x410A, 2, 250, 280},
    {"bat_float_v",    0x410B, 2, 240, 280},
    {"bat_to_ac_v",    0x410C, 2, 200, 250},
    {"bat_to_dc_v",    0x410D, 2, 230, 280},
    {"grid_low_v",     0x410E, 5,  90, 200},
    {"grid_high_v",    0x410F, 5, 264, 280},
    {"dual_cut_v",     0x4118, 2, 220, 280},
    {"dual_dur",       0x4119, 4,   5, 890},
    {"bms_shut_soc",   0x4120, 3,   5,  50},
    {"bms_to_bat_soc", 0x4121, 3,  10, 100},
    {"bms_to_ac_soc",  0x4122, 3,  10,  90},
    {"rem_pwr",        0x4123, 0,   1,   2},
    {"backlight_auto", 0x4125, 1,   0,   1},
    {"ovht_rst",       0x4127, 1,   0,   1},
    {"ovld_rst",       0x4128, 1,   0,   1},
    {"ovld_byp",       0x4129, 1,   0,   1},
    {"eco_mode",       0x412A, 1,   0,   1},
    {"auto_freq",      0x412B, 1,   0,   1},
    {"soft_start",     0x412C, 1,   0,   1},
    {"bat_open_warn",  0x412D, 1,   0,   1},
    {"buzzer_mute",    0x4130, 1,   0,   1},
    {"menu_def",       0x4131, 1,   0,   1},
    {"warn_in_chg",    0x4132, 1,   0,   1},
};

struct InvWriteReq {
    uint32_t req_id;
    uint16_t addr;
    uint16_t raw;
    char     key[20];
};

static QueueHandle_t s_write_q = nullptr;
static portMUX_TYPE s_wr_spin = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_next_req_id = 1;
static uint32_t s_last_wr_ms = 0;
static uint32_t s_hr_wr_s[20] = {};
static uint8_t  s_hr_wr_cnt = 0;
static uint32_t s_day_wr_s[50] = {};
static uint8_t  s_day_wr_cnt = 0;

static const InvWriteSpec *find_write_spec_by_key(const char *key) {
    if (!key) return nullptr;
    for (size_t i = 0; i < sizeof(kInvWriteWhitelist) / sizeof(kInvWriteWhitelist[0]); ++i) {
        if (strcmp(kInvWriteWhitelist[i].key, key) == 0) return &kInvWriteWhitelist[i];
    }
    return nullptr;
}

static bool is_whitelisted_user_addr(uint16_t addr) {
    for (size_t i = 0; i < sizeof(kInvWriteWhitelist) / sizeof(kInvWriteWhitelist[0]); ++i) {
        if (kInvWriteWhitelist[i].addr == addr) return true;
    }
    return false;
}

static uint16_t modbus_crc16(const uint8_t *buf, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x0001) ? ((crc >> 1) ^ 0xA001) : (crc >> 1);
        }
    }
    return crc;
}

static int read_holding_regs(uint8_t slave, uint16_t start_addr, uint16_t count, uint16_t *out_regs, uint8_t *out_exc) {
    if (count == 0 || count > 60) return -1;
    uint8_t req[8] = {
        slave, 0x03,
        uint8_t(start_addr >> 8), uint8_t(start_addr & 0xFF),
        uint8_t(count >> 8), uint8_t(count & 0xFF),
        0, 0
    };
    uint16_t crc = modbus_crc16(req, 6);
    req[6] = uint8_t(crc & 0xFF);
    req[7] = uint8_t(crc >> 8);

    const size_t expected_len = 5 + count * 2;
    uint8_t rx[192];

    for (int attempt = 0; attempt < 2; ++attempt) {
        esp_task_wdt_reset();
        uart_flush_input(JSD_UART_PORT);
        uart_write_bytes(JSD_UART_PORT, req, sizeof(req));
        uart_wait_tx_done(JSD_UART_PORT, pdMS_TO_TICKS(150));

        size_t got = 0;
        uint32_t t0 = app_millis();
        while (got < sizeof(rx) && (int32_t)(app_millis() - t0) < 550) {
            int r = uart_read_bytes(JSD_UART_PORT, rx + got, sizeof(rx) - got, pdMS_TO_TICKS(35));
            if (r > 0) {
                got += (size_t)r;
                // Scan buffer for resynchronized Modbus frame
                for (size_t i = 0; i + 5 <= got; ++i) {
                    if (rx[i] != slave) continue;
                    if (rx[i + 1] == 0x83) {
                        uint16_t ecrc = modbus_crc16(rx + i, 3);
                        if (rx[i + 3] == uint8_t(ecrc & 0xFF) && rx[i + 4] == uint8_t(ecrc >> 8)) {
                            if (out_exc) *out_exc = rx[i + 2];
                            return -2;
                        }
                    } else if (rx[i + 1] == 0x03 && rx[i + 2] == count * 2 && i + expected_len <= got) {
                        uint16_t rcrc = modbus_crc16(rx + i, expected_len - 2);
                        if (rx[i + expected_len - 2] == uint8_t(rcrc & 0xFF) &&
                            rx[i + expected_len - 1] == uint8_t(rcrc >> 8)) {
                            for (uint16_t k = 0; k < count; ++k) {
                                out_regs[k] = (uint16_t(rx[i + 3 + k * 2]) << 8) | rx[i + 4 + k * 2];
                            }
                            if (out_exc) *out_exc = 0;
                            return 0;
                        }
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    if (out_exc) *out_exc = 0;
    return -1;
}

// Low-level FC 0x10 transmitter; NEVER blindly retries on timeout
static bool write_modbus_fc10_raw(uint8_t slave, uint16_t start_addr, uint16_t count, const uint16_t *vals, uint8_t *out_exc) {
    if (out_exc) *out_exc = 0;
    if (count == 0 || count > 6) return false;

    uint8_t req[32] = {
        slave, 0x10,
        uint8_t(start_addr >> 8), uint8_t(start_addr & 0xFF),
        uint8_t(count >> 8), uint8_t(count & 0xFF),
        uint8_t(count * 2)
    };
    size_t idx = 7;
    for (uint16_t i = 0; i < count; ++i) {
        req[idx++] = uint8_t(vals[i] >> 8);
        req[idx++] = uint8_t(vals[i] & 0xFF);
    }
    uint16_t crc = modbus_crc16(req, idx);
    req[idx++] = uint8_t(crc & 0xFF);
    req[idx++] = uint8_t(crc >> 8);

    uart_flush_input(JSD_UART_PORT);
    uart_write_bytes(JSD_UART_PORT, req, idx);
    uart_wait_tx_done(JSD_UART_PORT, pdMS_TO_TICKS(150));

    uint8_t rx[32];
    size_t got = 0;
    uint32_t t0 = app_millis();
    while (got < sizeof(rx) && (int32_t)(app_millis() - t0) < 550) {
        int r = uart_read_bytes(JSD_UART_PORT, rx + got, sizeof(rx) - got, pdMS_TO_TICKS(35));
        if (r > 0) {
            got += (size_t)r;
            for (size_t i = 0; i + 5 <= got; ++i) {
                if (rx[i] != slave) continue;
                if (rx[i + 1] == 0x90) {
                    uint16_t ecrc = modbus_crc16(rx + i, 3);
                    if (rx[i + 3] == uint8_t(ecrc & 0xFF) && rx[i + 4] == uint8_t(ecrc >> 8)) {
                        if (out_exc) *out_exc = rx[i + 2];
                        return false;
                    }
                } else if (rx[i + 1] == 0x10 && i + 8 <= got) {
                    uint16_t rcrc = modbus_crc16(rx + i, 6);
                    if (rx[i + 6] == uint8_t(rcrc & 0xFF) && rx[i + 7] == uint8_t(rcrc >> 8)) {
                        uint16_t echo_addr = (uint16_t(rx[i + 2]) << 8) | rx[i + 3];
                        uint16_t echo_cnt  = (uint16_t(rx[i + 4]) << 8) | rx[i + 5];
                        return (echo_addr == start_addr && echo_cnt == count);
                    }
                }
            }
        }
    }
    if (out_exc) *out_exc = 0xFF; // timeout
    return false;
}

static bool write_wifi_icon_reg(uint8_t slave, uint16_t icon) {
    if (icon != 1 && icon != 2 && icon != 4) return false;
    return write_modbus_fc10_raw(slave, 0x4143, 1, &icon, nullptr);
}

static bool write_rtc_regs(uint8_t slave, const uint16_t vals[6]) {
    if (vals[0] > 59 || vals[1] > 59 || vals[2] > 23 ||
        vals[3] < 1 || vals[3] > 31 || vals[4] < 1 || vals[4] > 12 || vals[5] > 99) {
        return false;
    }
    return write_modbus_fc10_raw(slave, 0x4134, 6, vals, nullptr);
}

static bool write_single_user_reg(uint8_t slave, uint16_t addr, uint16_t val, uint8_t *out_exc) {
    if (!is_whitelisted_user_addr(addr)) {
        ESP_LOGE(TAG, "Blocked non-whitelisted single write @0x%04X", addr);
        if (out_exc) *out_exc = 0xFE;
        return false;
    }
    return write_modbus_fc10_raw(slave, addr, 1, &val, out_exc);
}

static inline int16_t s16(uint16_t v) { return (int16_t)v; }
static inline uint32_t u32_be(const uint16_t *r) { return (uint32_t(r[0]) << 16) | r[1]; }

static void configure_uart(uint32_t baud) {
    if (s_applied_baud == baud) return;
    if (s_applied_baud == 0) {
        uart_config_t uc = {};
        uc.baud_rate = (int)baud;
        uc.data_bits = UART_DATA_8_BITS;
        uc.parity = UART_PARITY_DISABLE;
        uc.stop_bits = UART_STOP_BITS_1;
        uc.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
        uc.source_clk = UART_SCLK_DEFAULT;
        ESP_ERROR_CHECK(uart_driver_install(JSD_UART_PORT, 512, 0, 0, nullptr, 0));
        ESP_ERROR_CHECK(uart_param_config(JSD_UART_PORT, &uc));
        ESP_ERROR_CHECK(uart_set_pin(JSD_UART_PORT, JSD_UART_TX_PIN, JSD_UART_RX_PIN,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    } else {
        uart_set_baudrate(JSD_UART_PORT, baud);
    }
    s_applied_baud = baud;
    ESP_LOGI(TAG, "UART1 configured: TX=GPIO%d RX=GPIO%d baud=%lu 8N1",
             JSD_UART_TX_PIN, JSD_UART_RX_PIN, (unsigned long)baud);
}

static void record_core_fail(void) {
    uint32_t now = app_millis();
    app_state_lock();
    g_inv.err_count++;
    if (g_inv.ok_count == 0 || (int32_t)(now - g_inv.last_ok_ms) > 20000) {
        g_inv.online = false;
    }
    app_state_unlock();
}

static void poll_inverter_once(void) {
    if (s_reapply_cfg) {
        s_reapply_cfg = false;
        s_sn_read = false;
        s_ver_supported = true;
        s_ver_read = false;
        s_type_supported = true;
        s_type_read = false;
        s_320_supported = true;
        s_330_supported = true;
        s_210_supported = true;
        s_energy_supported = true;
        s_cfg_supported = true;
        s_cfg_read = false;
        s_req_cfg_refresh = false;
        s_last_energy_poll_ms = 0;
        app_state_lock();
        g_inv.energy_supported = false;
        g_inv.fan_valid = false;
        g_inv.temps_valid = false;
        g_inv_cfg.valid = false;
        g_inv_cfg.supported = true;
        app_state_unlock();
    }

    uint8_t slave = 1;
    uint32_t baud = 9600;
    bool send_wifi_icon = true;
    bool send_time_sync = false;
    bool wifi_up = false;
    bool ap_up = false;
    bool ntp_ok = false;

    app_state_lock();
    slave = g_cfg.modbus_slave_id;
    baud = g_cfg.modbus_baud;
    send_wifi_icon = g_cfg.modbus_wifi_icon;
    send_time_sync = g_cfg.modbus_time_sync;
    wifi_up = g_sys.wifi_connected;
    ap_up = g_sys.ap_active;
    ntp_ok = g_sys.ntp_synced;
    app_state_unlock();

    configure_uart(baud);

    uint16_t b40[30] = {};
    uint16_t b80[30] = {};
    uint8_t exc = 0;

    if (read_holding_regs(slave, 0x0040, 30, b40, &exc) != 0) {
        record_core_fail();
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(35));

    if (read_holding_regs(slave, 0x0080, 30, b80, &exc) != 0) {
        record_core_fail();
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(35));

    uint16_t b320[2] = {};
    bool ok320 = false;
    if (s_320_supported) {
        int r = read_holding_regs(slave, 0x0320, 2, b320, &exc);
        if (r == 0) ok320 = true;
        else if (r == -2 && (exc == 1 || exc == 2)) s_320_supported = false;
        vTaskDelay(pdMS_TO_TICKS(35));
    }

    uint16_t b330[6] = {};
    bool ok330 = false;
    if (s_330_supported) {
        int r = read_holding_regs(slave, 0x0330, 6, b330, &exc);
        if (r == 0) ok330 = true;
        else if (r == -2 && (exc == 1 || exc == 2)) s_330_supported = false;
        vTaskDelay(pdMS_TO_TICKS(35));
    }

    uint16_t b210[17] = {};
    bool ok210 = false;
    if (s_210_supported) {
        int r = read_holding_regs(slave, 0x0210, 17, b210, &exc);
        if (r == 0) ok210 = true;
        else if (r == -2 && (exc == 1 || exc == 2)) s_210_supported = false;
    }

    // Static info: fetch SN, version, device_type independently
    uint16_t b00[10] = {};
    bool ok_sn = false;
    if (!s_sn_read) {
        vTaskDelay(pdMS_TO_TICKS(35));
        if (read_holding_regs(slave, 0x0000, 10, b00, &exc) == 0) {
            ok_sn = true;
            s_sn_read = true;
        }
    }

    uint16_t b10[12] = {};
    bool ok_ver = false;
    if (!s_ver_read && s_ver_supported) {
        vTaskDelay(pdMS_TO_TICKS(35));
        int r = read_holding_regs(slave, 0x0010, 12, b10, &exc);
        if (r == 0) { ok_ver = true; s_ver_read = true; }
        else if (r == -2 && (exc == 1 || exc == 2)) s_ver_supported = false;
    }

    uint16_t b3c[2] = {};
    bool ok_type = false;
    if (!s_type_read && s_type_supported) {
        vTaskDelay(pdMS_TO_TICKS(35));
        int r = read_holding_regs(slave, 0x003C, 2, b3c, &exc);
        if (r == 0) { ok_type = true; s_type_read = true; }
        else if (r == -2 && (exc == 1 || exc == 2)) s_type_supported = false;
    }

    // Slow energy counters every 60s
    uint16_t b1b7[16] = {};
    uint16_t b221[8] = {};
    uint16_t b267[8] = {};
    bool ok_energy = false;
    uint32_t now = app_millis();
    if (s_energy_supported && (s_last_energy_poll_ms == 0 || (int32_t)(now - s_last_energy_poll_ms) >= 60000)) {
        s_last_energy_poll_ms = now;
        vTaskDelay(pdMS_TO_TICKS(35));
        uint8_t exc1 = 0, exc2 = 0, exc3 = 0;
        int r1 = read_holding_regs(slave, 0x01B7, 16, b1b7, &exc1);
        int r2 = (r1 == 0) ? read_holding_regs(slave, 0x0221, 8, b221, &exc2) : -1;
        int r3 = (r2 == 0) ? read_holding_regs(slave, 0x0267, 8, b267, &exc3) : -1;
        if (r1 == 0 && r2 == 0 && r3 == 0) {
            ok_energy = true;
        } else if (exc1 == 1 || exc1 == 2 || exc2 == 1 || exc2 == 2 || exc3 == 1 || exc3 == 2) {
            s_energy_supported = false;
            ESP_LOGW(TAG, "Extended energy counters unsupported on this inverter model");
        }
    }

    app_state_lock();
    g_inv.online = true;
    g_inv.last_ok_ms = app_millis();
    g_inv.ok_count++;

    if (ok_sn) {
        size_t pos = 0;
        for (int i = 0; i < 10 && pos < sizeof(g_inv.sn) - 2; ++i) {
            char hi = (char)(b00[i] >> 8);
            char lo = (char)(b00[i] & 0xFF);
            if (hi >= 32 && hi < 127) g_inv.sn[pos++] = hi;
            if (lo >= 32 && lo < 127) g_inv.sn[pos++] = lo;
        }
        g_inv.sn[pos] = '\0';
    }
    if (ok_ver) {
        g_inv.protocol_ver = u32_be(&b10[0]);
        g_inv.power_sw_ver = u32_be(&b10[8]);
        g_inv.ctrl_sw_ver = u32_be(&b10[10]);
    }
    if (ok_type) {
        g_inv.device_type = u32_be(&b3c[0]);
    }

    g_inv.state_code = b40[0x42 - 0x40];
    g_inv.energy_flow = b40[0x44 - 0x40];
    g_inv.fault1 = b40[0x46 - 0x40];
    g_inv.fault2 = b40[0x47 - 0x40];
    g_inv.alarm1 = b40[0x48 - 0x40];
    g_inv.alarm2 = b40[0x49 - 0x40];

    g_inv.grid_v  = b40[0x50 - 0x40] * 0.1f;
    g_inv.grid_a  = b40[0x51 - 0x40] * 0.01f;
    g_inv.grid_hz = b40[0x52 - 0x40] * 0.01f;
    g_inv.grid_w  = s16(b40[0x53 - 0x40]);

    g_inv.load_v   = b40[0x58 - 0x40] * 0.1f;
    g_inv.load_a   = b40[0x59 - 0x40] * 0.01f;
    g_inv.load_hz  = b40[0x5A - 0x40] * 0.01f;
    g_inv.load_w   = s16(b40[0x5B - 0x40]);
    g_inv.load_va  = s16(b40[0x5C - 0x40]);
    g_inv.load_pct = b40[0x5D - 0x40] * 0.1f;

    g_inv.bat_v   = b80[0x80 - 0x80] * 0.1f;
    g_inv.bat_a   = s16(b80[0x81 - 0x80]) * 0.1f;
    uint16_t soc_raw = b80[0x84 - 0x80];
    g_inv.bat_soc = (soc_raw > 100) ? 100.0f : (float)soc_raw;
    g_inv.bat_w   = s16(b80[0x85 - 0x80]);

    g_inv.can_bms_v        = b80[0x88 - 0x80] * 0.1f;
    g_inv.can_bms_a        = s16(b80[0x89 - 0x80]) * 0.1f;
    g_inv.can_bms_soc      = (float)b80[0x8A - 0x80];
    g_inv.can_bms_temp     = s16(b80[0x8B - 0x80]) * 0.1f;
    g_inv.can_bms_cv       = b80[0x8C - 0x80] * 0.1f;
    g_inv.can_bms_rated_ah = b80[0x8D - 0x80] * 0.1f;
    g_inv.can_bms_cur_ah   = b80[0x8E - 0x80] * 0.1f;
    g_inv.can_bms_connected = (b80[0x8F - 0x80] != 0);
    g_inv.can_bms_fault    = b80[0x91 - 0x80];
    g_inv.can_bms_alarm    = b80[0x92 - 0x80];

    g_inv.pv1_v = b80[0x96 - 0x80] * 0.1f;
    g_inv.pv1_a = b80[0x97 - 0x80] * 0.01f;
    g_inv.pv1_w = s16(b80[0x98 - 0x80]);
    g_inv.pv2_v = b80[0x99 - 0x80] * 0.1f;
    g_inv.pv2_a = b80[0x9A - 0x80] * 0.01f;
    g_inv.pv2_w = s16(b80[0x9B - 0x80]);
    g_inv.pv_today_kwh = b80[0x9C - 0x80] * 0.1f;
    g_inv.pv_total_kwh = b80[0x9D - 0x80] * 0.1f;

    if (ok320) {
        g_inv.fan_valid     = true;
        g_inv.fan_speed_pct = b320[0];
        g_inv.fan_fault     = (b320[1] != 0);
    }
    if (ok330) {
        // WF_NTC 0x0330..0x0335 unit is signed integer °C (x1); b330[3] (temp_chg2) unused
        g_inv.temps_valid   = true;
        g_inv.temp_pv       = (float)s16(b330[0]);
        g_inv.temp_inv      = (float)s16(b330[1]);
        g_inv.temp_chg      = (float)s16(b330[2]);
        g_inv.temp_amb      = (float)s16(b330[4]);
        g_inv.temp_disch    = (float)s16(b330[5]);
    }
    if (ok210) {
        g_inv.output_priority = b210[0x210 - 0x210];
        g_inv.operating_mode  = b210[0x211 - 0x210];
        g_inv.output_v   = b210[0x218 - 0x210] * 0.1f;
        g_inv.output_hz  = b210[0x219 - 0x210] * 0.01f;
        g_inv.output_a   = b210[0x21A - 0x210] * 0.01f;
        g_inv.output_w   = s16(b210[0x21C - 0x210]);
        g_inv.output_pct = b210[0x220 - 0x210] * 0.1f;
    }
    if (ok_energy) {
        g_inv.energy_supported = true;
        g_inv.grid_feedin_today_kwh = u32_be(&b1b7[0]) * 0.01f;
        g_inv.grid_feedin_total_kwh = u32_be(&b1b7[6]) * 0.01f;
        g_inv.grid_import_today_kwh = u32_be(&b1b7[8]) * 0.01f;
        g_inv.grid_import_total_kwh = u32_be(&b1b7[14]) * 0.01f;
        g_inv.load_today_kwh        = u32_be(&b221[0]) * 0.01f;
        g_inv.load_total_kwh        = u32_be(&b221[6]) * 0.01f;
        g_inv.pv_all_today_kwh      = u32_be(&b267[0]) * 0.01f;
        g_inv.pv_all_total_kwh      = u32_be(&b267[6]) * 0.01f;
    }
    app_state_unlock();

    // Read WF_UserSet (0x4100..0x4132 + 0x4142) once on connect or on refresh request
    if (s_cfg_supported && (!s_cfg_read || s_req_cfg_refresh)) {
        s_req_cfg_refresh = false;
        uint16_t u4100[26] = {};
        uint16_t u411a[25] = {};
        uint8_t exc_a = 0, exc_b = 0;

        vTaskDelay(pdMS_TO_TICKS(35));
        int ra = read_holding_regs(slave, 0x4100, 26, u4100, &exc_a);
        vTaskDelay(pdMS_TO_TICKS(35));
        int rb = (ra == 0) ? read_holding_regs(slave, 0x411A, 25, u411a, &exc_b) : -1;

        if (ra == 0 && rb == 0) {
            uint16_t ext_v[25] = {};
            uint8_t  ext_e[25] = {};
            for (uint16_t idx = 0; idx < 25; ++idx) {
                vTaskDelay(pdMS_TO_TICKS(35));
                esp_task_wdt_reset();
                uint16_t v = 0;
                uint8_t ex = 0;
                int rr = read_holding_regs(slave, (uint16_t)(0x4134 + idx), 1, &v, &ex);
                ext_v[idx] = (rr == 0) ? v : 0;
                ext_e[idx] = (rr == 0) ? 0 : (ex ? ex : 0xFF);
            }
            uint16_t u0350[8] = {};
            uint8_t ex350 = 0;
            vTaskDelay(pdMS_TO_TICKS(35));
            esp_task_wdt_reset();
            int r350 = read_holding_regs(slave, 0x0350, 8, u0350, &ex350);

            app_state_lock();
            memcpy(g_inv_cfg.raw_4100, u4100, sizeof(u4100));
            memcpy(g_inv_cfg.raw_411a, u411a, sizeof(u411a));
            memcpy(g_inv_cfg.ext_val, ext_v, sizeof(ext_v));
            memcpy(g_inv_cfg.ext_exc, ext_e, sizeof(ext_e));
            g_inv_cfg.has_func_sw = (r350 == 0);
            if (r350 == 0) memcpy(g_inv_cfg.raw_0350, u0350, sizeof(u0350));
            g_inv_cfg.has_4142 = (ext_e[0x4142 - 0x4134] == 0);
            g_inv_cfg.max_disch_curr = g_inv_cfg.has_4142 ? ext_v[0x4142 - 0x4134] : 0;
            g_inv_cfg.valid = true;
            g_inv_cfg.supported = true;
            g_inv_cfg.last_read_ms = app_millis();
            app_state_unlock();
            s_cfg_read = true;
            ESP_LOGI(TAG, "Read WF_UserSet (0x4100..0x414C probe, r350=%d)", r350);
        } else if (exc_a == 1 || exc_a == 2 || exc_b == 1 || exc_b == 2) {
            s_cfg_supported = false;
            app_state_lock();
            g_inv_cfg.supported = false;
            app_state_unlock();
            ESP_LOGW(TAG, "Inverter WF_UserSet settings unsupported (exc=%u/%u)", exc_a, exc_b);
        }
    } else if (s_cfg_supported && s_cfg_read) {
        // Periodic 5-min fast refresh of 0x4100..0x4132 so front-panel LCD edits are caught automatically
        uint32_t cfg_age_ms = 0;
        app_state_lock();
        cfg_age_ms = app_millis() - g_inv_cfg.last_read_ms;
        app_state_unlock();
        if (cfg_age_ms >= 300000U) {
            uint16_t u4100[26] = {}, u411a[25] = {};
            uint8_t exc_a = 0, exc_b = 0;
            vTaskDelay(pdMS_TO_TICKS(35));
            int ra = read_holding_regs(slave, 0x4100, 26, u4100, &exc_a);
            vTaskDelay(pdMS_TO_TICKS(35));
            int rb = (ra == 0) ? read_holding_regs(slave, 0x411A, 25, u411a, &exc_b) : -1;
            if (ra == 0 && rb == 0) {
                app_state_lock();
                memcpy(g_inv_cfg.raw_4100, u4100, sizeof(u4100));
                memcpy(g_inv_cfg.raw_411a, u411a, sizeof(u411a));
                g_inv_cfg.last_read_ms = app_millis();
                app_state_unlock();
            }
        } else {
            uint16_t rem_v = 0;
            uint8_t rem_ex = 0;
            vTaskDelay(pdMS_TO_TICKS(35));
            if (read_holding_regs(slave, 0x4123, 1, &rem_v, &rem_ex) == 0) {
                app_state_lock();
                g_inv_cfg.raw_411a[0x4123 - 0x411A] = rem_v;
                app_state_unlock();
            }
        }
    }

    if (send_wifi_icon) {
        uint16_t icon = wifi_up ? 4 : (ap_up ? 1 : 2);
        if (icon != s_last_wifi_icon || (int32_t)(now - s_last_wifi_icon_ms) >= 60000) {
            vTaskDelay(pdMS_TO_TICKS(35));
            if (write_wifi_icon_reg(slave, icon)) {
                s_last_wifi_icon = icon;
                s_last_wifi_icon_ms = now;
            }
        }
    }

    if (send_time_sync && ntp_ok && !s_time_synced_to_inv) {
        time_t tnow = time(nullptr);
        struct tm tm_now = {};
        localtime_r(&tnow, &tm_now);
        if (tm_now.tm_year >= 120) {
            uint16_t tvals[6] = {
                uint16_t(tm_now.tm_sec),
                uint16_t(tm_now.tm_min),
                uint16_t(tm_now.tm_hour),
                uint16_t(tm_now.tm_mday),
                uint16_t(tm_now.tm_mon + 1),
                uint16_t(tm_now.tm_year - 100)
            };
            vTaskDelay(pdMS_TO_TICKS(35));
            if (write_rtc_regs(slave, tvals)) {
                s_time_synced_to_inv = true;
                ESP_LOGI(TAG, "Synchronized inverter RTC via reg 0x4134");
            }
        }
    }
}

static uint16_t get_cfg_reg_val(const InverterSettings *cfg, uint16_t addr) {
    if (addr >= 0x4100 && addr <= 0x4119) return cfg->raw_4100[addr - 0x4100];
    if (addr >= 0x411A && addr <= 0x4132) return cfg->raw_411a[addr - 0x411A];
    return 0;
}

static bool bms_cfg_is_usable(const InverterState *inv, const JkBmsState *bms) {
    if (!bms || !bms->cfg.valid || bms->cfg.cfg_cells < 4 || bms->cfg.cfg_cells > 24) return false;
    // Same 30 min threshold as the "stale" flag in the JSON API; jkbms_ble re-requests settings every 10 min
    if ((uint32_t)(app_millis() - bms->cfg.last_rx_ms) > 1800000U) return false;
    uint8_t n = bms->cfg.cfg_cells;
    if (bms->cell_count > 0 && bms->cell_count != n) return false;
    if (inv && inv->online && inv->bat_v > 10.0f) {
        uint32_t inv_mv = (uint32_t)(inv->bat_v * 1000.0f);
        uint32_t nom_mv = (uint32_t)n * 3200U;
        if (nom_mv < (inv_mv * 70U) / 100U || nom_mv > (inv_mv * 135U) / 100U) return false;
    }
    return true;
}

size_t modbus_jsd_compute_audit(const InverterSettings *cfg, const InverterState *inv,
                                const JkBmsState *bms, InvAuditIssue *out, size_t max_out,
                                uint8_t *out_err_cnt, uint8_t *out_warn_cnt) {
    if (out_err_cnt) *out_err_cnt = 0;
    if (out_warn_cnt) *out_warn_cnt = 0;
    if (!cfg || !cfg->valid || !cfg->supported) return 0;

    size_t cnt = 0;
    uint8_t n_err = 0, n_warn = 0;
    auto push = [&](const char *key, const char *code, uint8_t sev, int32_t val, int32_t lim) {
        if (sev >= 2) n_err++; else n_warn++;
        if (out && cnt < max_out) {
            InvAuditIssue &it = out[cnt++];
            memset(&it, 0, sizeof(it));
            snprintf(it.key, sizeof(it.key), "%s", key);
            snprintf(it.code, sizeof(it.code), "%s", code);
            it.sev = sev;
            it.val = val;
            it.lim = lim;
        }
    };

    const uint16_t *a = cfg->raw_4100;
    const uint16_t *b = cfg->raw_411a;
    uint32_t low_10 = a[0x08], shut_10 = a[0x09], blk_10 = a[0x0A], flt_10 = a[0x0B];
    uint32_t to_ac_10 = a[0x0C], to_dc_10 = a[0x0D], dual_10 = a[0x18];
    uint32_t low_mv = low_10 * 100U, shut_mv = shut_10 * 100U, blk_mv = blk_10 * 100U;
    uint32_t flt_mv = flt_10 * 100U, to_ac_mv = to_ac_10 * 100U, to_dc_mv = to_dc_10 * 100U;
    uint32_t dual_mv = dual_10 * 100U;

    uint16_t ac_a = a[0x05];
    uint16_t mc_a = (a[0x06] == 0) ? 2 : (uint16_t)(a[0x06] * 10U);
    uint16_t bat_type = a[0x07];
    uint16_t eq_en = a[0x12];
    uint16_t bsu = b[0x4120 - 0x411A], stb = b[0x4121 - 0x411A], stg = b[0x4122 - 0x411A];

    bool bms_ok = bms_cfg_is_usable(inv, bms);
    uint32_t n_cells = bms_ok ? bms->cfg.cfg_cells : 0;
    bool is_lfp = bms_ok && (bms->cfg.cell_ovp_mv <= 3800U);
    bool is24 = (inv && inv->bat_v >= 18.0f && inv->bat_v <= 34.0f) || (bms_ok && n_cells <= 10);
    uint32_t hyst_mv = is24 ? 1000U : 2000U;

    // 1. Inverter internal consistency rules (always active)
    if (flt_mv > blk_mv) push("bat_float_v", "FLT_GT_BULK", 2, (int32_t)flt_10, (int32_t)blk_10);
    if (low_mv <= shut_mv) push("bat_low_v", "LOW_LE_SHUT", 2, (int32_t)low_10, (int32_t)shut_10);
    if (to_ac_mv < low_mv) push("bat_to_ac_v", "TOAC_LOW", 1, (int32_t)to_ac_10, (int32_t)low_10);
    if (to_dc_mv < to_ac_mv + hyst_mv) {
        push("bat_to_dc_v", "HYST_V", 1, (int32_t)to_dc_10, (int32_t)((to_ac_mv + hyst_mv) / 100U));
    } else if (to_dc_mv > flt_mv) {
        push("bat_to_dc_v", "HYST_V", 1, (int32_t)to_dc_10, (int32_t)flt_10);
    }
    if (dual_mv < shut_mv) push("dual_cut_v", "DUAL_SHUT", 1, (int32_t)dual_10, (int32_t)shut_10);
    if (ac_a > mc_a) push("ac_chg_a", "AC_GT_MAX", 2, (int32_t)ac_a, (int32_t)mc_a);
    if (eq_en != 0 && (bat_type == 3 || is_lfp)) push("bat_type", "EQ_LFP", 2, (int32_t)a[0x13], 0);
    if (stg != 0xFFF1 && stb != 0xFFF1 && stb <= stg) {
        push("bms_to_ac_soc", "SOC_ORDER", 2, (int32_t)stg, (int32_t)stb);
    } else if ((stg != 0xFFF1 && bsu != 0xFFF1 && stg < bsu + 5) ||
               (stg != 0xFFF1 && stb != 0xFFF1 && stb < stg + 10)) {
        push("bms_to_bat_soc", "SOC_ORDER", 1, (int32_t)stb, (int32_t)(stg + 10));
    }
    if (inv && inv->can_bms_connected && bsu == 0xFFF1) {
        push("bms_shut_soc", "SOC_BSU_OFF", 1, 0, 10);
    }

    // 2. Real JK BMS 0x01 cross-safety rules
    if (bms_ok) {
        const JkBmsSettings &c = bms->cfg;
        uint32_t ovp_safe_mv = n_cells * (c.cell_ovp_mv - 50U);
        uint32_t uvp_safe_mv = n_cells * (c.cell_uvp_mv + 50U);
        bool bulk_err = false;
        if (blk_mv >= ovp_safe_mv) {
            bulk_err = true;
            push("bat_bulk_v", "BULK_OVP", 2, (int32_t)blk_10, (int32_t)(ovp_safe_mv / 100U));
        } else if (c.cell_ovpr_mv > 0 && blk_mv > n_cells * c.cell_ovpr_mv) {
            push("bat_bulk_v", "BULK_OVPR", 1, (int32_t)blk_10, (int32_t)((n_cells * c.cell_ovpr_mv) / 100U));
        }
        if (!bulk_err && c.rcv_mv > 2500U && blk_mv > n_cells * c.rcv_mv + 200U) {
            push("bat_bulk_v", "BULK_RCV", 1, (int32_t)blk_10, (int32_t)((n_cells * c.rcv_mv) / 100U));
        }
        if (c.bal_start_mv > 2500U && blk_mv < n_cells * c.bal_start_mv) {
            push("bat_bulk_v", "BULK_LOW_BAL", 1, (int32_t)blk_10, (int32_t)((n_cells * c.bal_start_mv) / 100U));
        }
        if (bms->online && bms->delta_cell_mv >= 30 &&
            (blk_mv / n_cells) + bms->delta_cell_mv >= (uint32_t)(c.cell_ovp_mv - 20U)) {
            push("bat_bulk_v", "BULK_DELTA", 1, (int32_t)bms->delta_cell_mv, (int32_t)c.cell_ovp_mv);
        }
        if (flt_mv >= ovp_safe_mv) {
            push("bat_float_v", "FLT_OVP", 2, (int32_t)flt_10, (int32_t)(ovp_safe_mv / 100U));
        }

        uint32_t poff_floor_mv = (c.power_off_mv > 1500U) ? (n_cells * c.power_off_mv + 400U) : 0;
        uint32_t shut_floor_mv = (uvp_safe_mv > poff_floor_mv) ? uvp_safe_mv : poff_floor_mv;
        if (shut_mv <= shut_floor_mv) {
            push("bat_shut_v", "SHUT_UVP", 2, (int32_t)shut_10, (int32_t)((shut_floor_mv + 99U) / 100U));
        } else if (c.cell_uvpr_mv > c.cell_uvp_mv && shut_mv < n_cells * c.cell_uvpr_mv) {
            push("bat_shut_v", "SHUT_UVPR", 1, (int32_t)shut_10, (int32_t)((n_cells * c.cell_uvpr_mv + 99U) / 100U));
        }

        uint32_t low_floor_mv = n_cells * (c.cell_uvp_mv + 120U);
        if (low_mv <= low_floor_mv && low_mv > shut_mv) {
            push("bat_low_v", "LOW_UVP", 1, (int32_t)low_10, (int32_t)((low_floor_mv + 99U) / 100U));
        }
        if (c.cell_uvpr_mv > 0 && to_ac_mv >= low_mv && to_ac_mv <= n_cells * c.cell_uvpr_mv + 400U) {
            push("bat_to_ac_v", "TOAC_UVPR", 1, (int32_t)to_ac_10,
                 (int32_t)((n_cells * c.cell_uvpr_mv + 499U) / 100U));
        }

        uint32_t mc_ma = (uint32_t)mc_a * 1000U;
        uint32_t ac_ma = (uint32_t)ac_a * 1000U;
        uint32_t cocp_a = c.max_chg_ma / 1000U;
        if (mc_ma > c.max_chg_ma) {
            push("max_chg_idx", "MAX_CHG_COCP", 2, (int32_t)mc_a, (int32_t)cocp_a);
        } else if (mc_ma > (c.max_chg_ma * 9U) / 10U) {
            push("max_chg_idx", "MAX_CHG_90", 1, (int32_t)mc_a, (int32_t)((cocp_a * 9U) / 10U));
        }
        if (ac_ma > c.max_chg_ma && ac_a <= mc_a) {
            push("ac_chg_a", "AC_CHG_COCP", 2, (int32_t)ac_a, (int32_t)cocp_a);
        }
        if (c.nom_mah >= 10000U && mc_ma > (c.nom_mah * 55U) / 100U) {
            push("max_chg_idx", "CHG_05C", 1, (int32_t)mc_a, (int32_t)((c.nom_mah / 1000U) / 2U));
        }
        if (cfg->has_4142 && cfg->max_disch_curr != 0xFFF1) {
            uint32_t d_a = 10U + (uint32_t)cfg->max_disch_curr * 5U;
            if (d_a * 1000U > c.max_disch_ma) {
                push("max_disch_raw", "DISCH_DOCP", 1, (int32_t)d_a, (int32_t)(c.max_disch_ma / 1000U));
            }
        }
        if ((bat_type == 0 || bat_type == 1) && is_lfp) {
            push("bat_type", "BAT_LEAD", 1, (int32_t)bat_type, 3);
        }
    }

    if (out_err_cnt) *out_err_cnt = n_err;
    if (out_warn_cnt) *out_warn_cnt = n_warn;
    return cnt;
}

static bool validate_inv_write(const InvWriteSpec *sp, uint16_t raw,
                               const InverterSettings *cfg, const InverterState *inv,
                               const JkBmsState *bms, char *err, size_t err_sz) {
    auto fail = [&](const char *msg) -> bool {
        if (err && err_sz) snprintf(err, err_sz, "%s", msg);
        return false;
    };
    if (!sp) return fail("Unknown setting key");
    if (!inv->online || !cfg->valid || !cfg->supported) {
        return fail("Inverter offline or settings unread");
    }

    uint16_t cur_raw = get_cfg_reg_val(cfg, sp->addr);
    auto rv = [&](uint16_t addr) -> uint16_t {
        return (addr == sp->addr) ? raw : get_cfg_reg_val(cfg, addr);
    };
    bool bms_ok = bms_cfg_is_usable(inv, bms);

    switch (sp->kind) {
        case 0: // enum
        case 1: // bool
            if (raw < sp->min24 || raw > sp->max24) return fail("Value out of allowed range");
            if (sp->addr == 0x4103) {
                uint16_t glow = rv(0x410E), ghigh = rv(0x410F);
                if (raw == 1 && (glow < 170 || glow > 200 || ghigh != 264)) {
                    return fail("Adjust P22/P23 Grid V to UPS (170-200 / 264V) first");
                }
                if (raw != 1 && (glow < 90 || glow > 154 || ghigh < 264 || ghigh > 280)) {
                    return fail("Adjust P22/P23 Grid V to APP (90-154 / 264-280V) first");
                }
            }
            return true;

        case 6: { // ac_chg_a / max_chg_idx
            if (raw < sp->min24 || raw > sp->max24) return fail("Charge current out of safe range");
            uint16_t cur_ac = get_cfg_reg_val(cfg, 0x4105);
            uint16_t cur_mc_i = get_cfg_reg_val(cfg, 0x4106);
            uint16_t cur_mc = (cur_mc_i == 0) ? 2 : (uint16_t)(cur_mc_i * 10);
            uint16_t ac_a = rv(0x4105);
            uint16_t mc_idx = rv(0x4106);
            uint16_t mc_a = (mc_idx == 0) ? 2 : (uint16_t)(mc_idx * 10);
            if (ac_a > mc_a && !(cur_ac > cur_mc && ((sp->addr == 0x4105 && raw < cur_raw) || (sp->addr == 0x4106 && raw > cur_raw)))) {
                return fail("P06 AC charge A cannot exceed P07 Max charge A");
            }
            if (bms_ok) {
                uint16_t new_a = (sp->addr == 0x4105) ? raw : mc_a;
                uint16_t old_a = (sp->addr == 0x4105) ? cur_raw : cur_mc;
                if ((uint32_t)new_a * 1000U > bms->cfg.max_chg_ma && new_a >= old_a) {
                    char msg[64];
                    snprintf(msg, sizeof(msg), "Exceeds JK BMS COCP (%lu A)", (unsigned long)(bms->cfg.max_chg_ma / 1000U));
                    return fail(msg);
                }
            }
            return true;
        }

        case 2: { // voltages (0.1V)
            bool is24 = (inv->bat_v >= 20.0f && inv->bat_v <= 30.0f);
            bool is48 = (inv->bat_v >= 40.0f && inv->bat_v <= 60.0f);
            if (!is24 && !is48) return fail("Live battery V out of 24V/48V bounds");
            if (bms->online) {
                if (is24 && bms->cell_count != 8) return fail("BMS cell count mismatch for 24V");
                if (is48 && (bms->cell_count < 14 || bms->cell_count > 16)) return fail("BMS cell count mismatch for 48V");
            }
            if (sp->addr != 0x4118) {
                uint16_t bt = rv(0x4107);
                if (bt != 2 && bt != 3 && bt != 4) return fail("Battery Type (P17) must be LiFePO4/NMC/CUS");
            }
            uint16_t lo = is24 ? sp->min24 : (uint16_t)(sp->min24 * 2);
            uint16_t hi = is24 ? sp->max24 : (uint16_t)(sp->max24 * 2);
            if (raw < lo || raw > hi) {
                char msg[64];
                snprintf(msg, sizeof(msg), "Out of range [%.1f..%.1f V]", lo * 0.1f, hi * 0.1f);
                return fail(msg);
            }
            if (bms_ok) {
                uint32_t n = bms->cfg.cfg_cells;
                if (sp->addr == 0x410A || sp->addr == 0x410B) {
                    uint32_t cap10 = (n * (bms->cfg.cell_ovp_mv - 50U)) / 100U;
                    if (raw >= cap10 && raw >= cur_raw) {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "Must stay < %.1f V (JK OVP guard)", cap10 * 0.1f);
                        return fail(msg);
                    }
                } else if (sp->addr == 0x4109) {
                    uint32_t flr10 = (n * (bms->cfg.cell_uvp_mv + 50U) + 99U) / 100U;
                    if (raw <= flr10 && raw <= cur_raw) {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "Must stay > %.1f V (JK UVP guard)", flr10 * 0.1f);
                        return fail(msg);
                    }
                }
            }
            uint16_t c_shut = get_cfg_reg_val(cfg, 0x4109), c_low = get_cfg_reg_val(cfg, 0x4108);
            uint16_t c_tac  = get_cfg_reg_val(cfg, 0x410C), c_tdc = get_cfg_reg_val(cfg, 0x410D);
            uint16_t c_flt  = get_cfg_reg_val(cfg, 0x410B), c_blk = get_cfg_reg_val(cfg, 0x410A);
            uint16_t shut = rv(0x4109), low = rv(0x4108), to_ac = rv(0x410C);
            uint16_t to_dc = rv(0x410D), flt = rv(0x410B), blk = rv(0x410A), dual = rv(0x4118);
            uint16_t gap = is24 ? 10 : 20;
            auto mv_ok = [&](uint16_t na, uint16_t nb, uint16_t oa, uint16_t ob, uint16_t g, uint16_t addrA, uint16_t addrB) -> bool {
                if (na + g <= nb) return true;
                if (oa + g > ob) {
                    if (sp->addr == addrA && raw < cur_raw) return true;
                    if (sp->addr == addrB && raw > cur_raw) return true;
                }
                return false;
            };
            if (!mv_ok(shut, low, c_shut, c_low, 1, 0x4109, 0x4108)) return fail("P19 Shutdown must be < P18 Low V");
            if (!mv_ok(low, to_ac, c_low, c_tac, 0, 0x4108, 0x410C)) return fail("P18 Low V must be <= P15 To AC V");
            if (!mv_ok(to_ac, to_dc, c_tac, c_tdc, gap, 0x410C, 0x410D)) return fail("P16 To Bat must exceed P15 To AC by >=1V");
            if (!mv_ok(to_dc, flt, c_tdc, c_flt, 0, 0x410D, 0x410B)) return fail("P16 To Bat must be <= P21 Float V");
            if (!mv_ok(flt, blk, c_flt, c_blk, 0, 0x410B, 0x410A)) return fail("P21 Float V must be <= P20 Bulk V");
            if (dual < shut && !(get_cfg_reg_val(cfg, 0x4118) < c_shut && sp->addr == 0x4118 && raw > cur_raw)) {
                return fail("P36 Dual cutoff must be >= P19 Shutdown");
            }
            return true;
        }

        case 5: { // grid_low_v / grid_high_v
            uint16_t om = rv(0x4103);
            uint16_t lo = 0, hi = 0;
            if (sp->addr == 0x410E) {
                lo = (om == 1) ? 170 : 90;
                hi = (om == 1) ? 200 : 154;
            } else {
                lo = 264;
                hi = (om == 1) ? 264 : 280;
            }
            if (raw < lo || raw > hi) {
                char msg[64];
                snprintf(msg, sizeof(msg), "Grid V out of range [%u..%u V] for mode", lo, hi);
                return fail(msg);
            }
            return true;
        }

        case 3: { // BMS SOC
            if (sp->addr == 0x4120) {
                if (raw < 5 || raw > 50) return fail("P39 bSU must be 5..50% (OFF blocked)");
            } else {
                if (!(raw == 0xFFF1 || (raw >= sp->min24 && raw <= sp->max24))) {
                    return fail("SOC out of range");
                }
            }
            uint16_t bsu = rv(0x4120), stg = rv(0x4122), stb = rv(0x4121);
            if (stg != 0xFFF1 && stg < bsu + 5) return fail("P41 StG must be >= P39 bSU + 5%");
            if (stg != 0xFFF1 && stb != 0xFFF1 && stb < stg + 10) return fail("P40 Stb must be >= P41 StG + 10%");
            return true;
        }

        case 4: // dual_dur
            if (!(raw == 0xFFF1 || raw == 0xFFF2 || (raw >= 5 && raw <= 890))) {
                return fail("P37 dbt must be 5..890 min, OFF or FUL");
            }
            return true;
    }
    return fail("Unsupported setting kind");
}

static void record_audit(InverterSettings *cfg, const InvAuditEntry *e) {
    uint8_t idx = cfg->audit_head % 8;
    cfg->audit[idx] = *e;
    cfg->audit_head = (uint8_t)((idx + 1) % 8);
    if (cfg->audit_count < 8) cfg->audit_count++;
}

static void execute_queued_write(const InvWriteReq *req) {
    uint8_t slave = 1;
    uint32_t baud = 9600;
    app_state_lock();
    slave = g_cfg.modbus_slave_id;
    baud = g_cfg.modbus_baud;
    app_state_unlock();
    configure_uart(baud);

    const InvWriteSpec *sp = find_write_spec_by_key(req->key);
    uint16_t pre_a[26] = {}, pre_b[25] = {};
    uint8_t ex_a = 0, ex_b = 0;

    vTaskDelay(pdMS_TO_TICKS(35));
    esp_task_wdt_reset();
    int ra = read_holding_regs(slave, 0x4100, 26, pre_a, &ex_a);
    vTaskDelay(pdMS_TO_TICKS(35));
    esp_task_wdt_reset();
    int rb = (ra == 0) ? read_holding_regs(slave, 0x411A, 25, pre_b, &ex_b) : -1;

    InverterSettings fresh_cfg;
    InverterState inv_copy;
    JkBmsState bms_copy;
    uint32_t up_s = 0;
    bool snap_done = false;
    app_state_lock();
    if (ra == 0 && rb == 0) {
        memcpy(g_inv_cfg.raw_4100, pre_a, sizeof(pre_a));
        memcpy(g_inv_cfg.raw_411a, pre_b, sizeof(pre_b));
        g_inv_cfg.valid = true;
        g_inv_cfg.last_read_ms = app_millis();
    }
    fresh_cfg = g_inv_cfg;
    inv_copy = g_inv;
    bms_copy = g_bms;
    up_s = g_sys.uptime_s;
    snap_done = g_inv_cfg.snap_saved;
    app_state_unlock();

    auto finish = [&](uint8_t st, uint16_t old_v, uint16_t rb_v, uint8_t side, const char *err_msg) {
        app_state_lock();
        InvWriteStatus &w = g_inv_cfg.last_write;
        w.req_id = req->req_id;
        w.state = st;
        w.addr = req->addr;
        w.old_raw = old_v;
        w.req_raw = req->raw;
        w.readback_raw = rb_v;
        w.side_effects = side;
        strncpy(w.key, req->key, sizeof(w.key) - 1);
        w.key[sizeof(w.key) - 1] = '\0';
        snprintf(w.err, sizeof(w.err), "%s", err_msg ? err_msg : "");
        if (st != INV_WR_NOOP) {
            InvAuditEntry ae = {};
            ae.uptime_s = up_s;
            ae.addr = req->addr;
            ae.old_raw = old_v;
            ae.new_raw = req->raw;
            ae.readback_raw = rb_v;
            ae.state = st;
            strncpy(ae.key, req->key, sizeof(ae.key) - 1);
            record_audit(&g_inv_cfg, &ae);
        }
        app_state_unlock();
    };

    if (ra != 0 || rb != 0) {
        finish(INV_WR_FAILED, 0, 0, 0, "Pre-read of WF_UserSet failed");
        return;
    }

    uint16_t old_v = get_cfg_reg_val(&fresh_cfg, req->addr);
    if (old_v == req->raw) {
        finish(INV_WR_NOOP, old_v, old_v, 0, "");
        return;
    }

    char verr[64] = {};
    if (!validate_inv_write(sp, req->raw, &fresh_cfg, &inv_copy, &bms_copy, verr, sizeof(verr))) {
        finish(INV_WR_REJECTED, old_v, old_v, 0, verr);
        return;
    }

    if (!snap_done) {
        if (config_store_save_inv_snapshot(pre_a, pre_b)) {
            app_state_lock();
            g_inv_cfg.snap_saved = true;
            app_state_unlock();
        }
    }

    vTaskDelay(pdMS_TO_TICKS(35));
    esp_task_wdt_reset();
    uint8_t wr_exc = 0;
    bool wr_ok = write_single_user_reg(slave, req->addr, req->raw, &wr_exc);

    vTaskDelay(pdMS_TO_TICKS(150));
    esp_task_wdt_reset();
    uint16_t post_a[26] = {}, post_b[25] = {};
    int pa = read_holding_regs(slave, 0x4100, 26, post_a, &ex_a);
    vTaskDelay(pdMS_TO_TICKS(35));
    esp_task_wdt_reset();
    int pb = (pa == 0) ? read_holding_regs(slave, 0x411A, 25, post_b, &ex_b) : -1;

    if (pa != 0 || pb != 0) {
        char em[64];
        snprintf(em, sizeof(em), "Write=%s (exc=0x%02X); readback failed", wr_ok ? "ok" : "err", wr_exc);
        finish(INV_WR_FAILED, old_v, 0, 0, em);
        return;
    }

    app_state_lock();
    memcpy(g_inv_cfg.raw_4100, post_a, sizeof(post_a));
    memcpy(g_inv_cfg.raw_411a, post_b, sizeof(post_b));
    g_inv_cfg.valid = true;
    g_inv_cfg.last_read_ms = app_millis();
    InverterSettings post_cfg = g_inv_cfg;
    app_state_unlock();

    uint16_t rb_v = get_cfg_reg_val(&post_cfg, req->addr);
    uint8_t side = 0;
    for (int i = 0; i < 26; ++i) {
        if ((uint16_t)(0x4100 + i) != req->addr && pre_a[i] != post_a[i]) side++;
    }
    for (int i = 0; i < 25; ++i) {
        if ((uint16_t)(0x411A + i) != req->addr && pre_b[i] != post_b[i]) side++;
    }

    if (!wr_ok && rb_v != req->raw) {
        char em[64];
        snprintf(em, sizeof(em), "Modbus write error (exc=0x%02X)", wr_exc);
        finish(INV_WR_FAILED, old_v, rb_v, side, em);
    } else if (rb_v == req->raw) {
        finish(INV_WR_OK, old_v, rb_v, side, "");
        ESP_LOGI(TAG, "WF_UserSet %s (0x%04X): %u -> %u (side=%u)", req->key, req->addr, old_v, rb_v, side);
    } else {
        finish(INV_WR_MISMATCH, old_v, rb_v, side, "Readback value differs from requested");
    }
}

int modbus_jsd_enqueue_write(const char *key, uint16_t raw, uint32_t *out_req_id, char *err_buf, size_t err_sz) {
    auto ret_err = [&](int code, const char *msg) -> int {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "%s", msg);
        return code;
    };
    if (!s_write_q) return ret_err(409, "Modbus write queue uninitialized");
    const InvWriteSpec *sp = find_write_spec_by_key(key);
    if (!sp) return ret_err(400, "Setting key is read-only or unknown");

    InverterSettings cfg;
    InverterState inv;
    JkBmsState bms;
    app_state_lock();
    cfg = g_inv_cfg;
    inv = g_inv;
    bms = g_bms;
    app_state_unlock();

    char verr[64] = {};
    if (!validate_inv_write(sp, raw, &cfg, &inv, &bms, verr, sizeof(verr))) {
        return ret_err(inv.online && cfg.valid ? 400 : 409, verr);
    }

    uint32_t now_ms = app_millis();
    uint32_t now_s = now_ms / 1000U;

    portENTER_CRITICAL(&s_wr_spin);
    if (s_last_wr_ms != 0 && (now_ms - s_last_wr_ms) < 2000U) {
        portEXIT_CRITICAL(&s_wr_spin);
        return ret_err(429, "Rate limit: wait 2s between writes");
    }
    uint8_t hr_keep = 0;
    for (uint8_t i = 0; i < s_hr_wr_cnt; ++i) {
        if ((now_s - s_hr_wr_s[i]) < 3600U) s_hr_wr_s[hr_keep++] = s_hr_wr_s[i];
    }
    s_hr_wr_cnt = hr_keep;
    if (s_hr_wr_cnt >= 20) {
        portEXIT_CRITICAL(&s_wr_spin);
        return ret_err(429, "Hourly write limit (20/h) reached");
    }
    uint8_t day_keep = 0;
    for (uint8_t i = 0; i < s_day_wr_cnt; ++i) {
        if ((now_s - s_day_wr_s[i]) < 86400U) s_day_wr_s[day_keep++] = s_day_wr_s[i];
    }
    s_day_wr_cnt = day_keep;
    if (s_day_wr_cnt >= 50) {
        portEXIT_CRITICAL(&s_wr_spin);
        return ret_err(429, "Daily write limit (50/24h) reached");
    }

    // Reserve the slot here, send after leaving the critical section
    uint32_t prev_wr_ms = s_last_wr_ms;
    uint32_t new_req_id = s_next_req_id++;
    s_last_wr_ms = now_ms;
    s_hr_wr_s[s_hr_wr_cnt++] = now_s;
    s_day_wr_s[s_day_wr_cnt++] = now_s;
    portEXIT_CRITICAL(&s_wr_spin);

    InvWriteReq req = {};
    req.req_id = new_req_id;
    req.addr = sp->addr;
    req.raw = raw;
    strncpy(req.key, sp->key, sizeof(req.key) - 1);

    if (xQueueSend(s_write_q, &req, 0) != pdTRUE) {
        // Roll back: the 2s limit above keeps other callers from reserving in between
        portENTER_CRITICAL(&s_wr_spin);
        s_last_wr_ms = prev_wr_ms;
        if (s_hr_wr_cnt > 0) s_hr_wr_cnt--;
        if (s_day_wr_cnt > 0) s_day_wr_cnt--;
        portEXIT_CRITICAL(&s_wr_spin);
        return ret_err(409, "Another inverter write is already pending");
    }

    app_state_lock();
    g_inv_cfg.last_write.req_id = req.req_id;
    g_inv_cfg.last_write.state = INV_WR_PENDING;
    g_inv_cfg.last_write.addr = req.addr;
    g_inv_cfg.last_write.req_raw = req.raw;
    g_inv_cfg.last_write.old_raw = get_cfg_reg_val(&cfg, req.addr);
    g_inv_cfg.last_write.readback_raw = 0;
    g_inv_cfg.last_write.side_effects = 0;
    strncpy(g_inv_cfg.last_write.key, req.key, sizeof(g_inv_cfg.last_write.key) - 1);
    g_inv_cfg.last_write.key[sizeof(g_inv_cfg.last_write.key) - 1] = '\0';
    g_inv_cfg.last_write.err[0] = '\0';
    app_state_unlock();

    if (out_req_id) *out_req_id = req.req_id;
    return 202;
}

static void modbus_task(void *arg) {
    (void)arg;
    esp_task_wdt_add(nullptr);
    vTaskDelay(pdMS_TO_TICKS(1500));

    while (true) {
        InvWriteReq wreq = {};
        if (s_write_q && xQueueReceive(s_write_q, &wreq, 0) == pdTRUE) {
            execute_queued_write(&wreq);
            esp_task_wdt_reset();
        }

        poll_inverter_once();
        esp_task_wdt_reset();

        uint32_t poll_ms = 5000;
        app_state_lock();
        poll_ms = g_cfg.modbus_poll_ms;
        app_state_unlock();
        if (poll_ms < 1000) poll_ms = 1000;

        // Sleep in 200ms slices so queued writes execute promptly while TWDT stays fed
        uint32_t elapsed = 0;
        while (elapsed < poll_ms) {
            if (s_write_q && xQueueReceive(s_write_q, &wreq, 0) == pdTRUE) {
                execute_queued_write(&wreq);
                esp_task_wdt_reset();
            }
            uint32_t step = (poll_ms - elapsed > 200) ? 200 : (poll_ms - elapsed);
            vTaskDelay(pdMS_TO_TICKS(step));
            elapsed += step;
            esp_task_wdt_reset();
        }
    }
}

void modbus_jsd_apply_config(void) {
    s_reapply_cfg = true;
}

void modbus_jsd_refresh_settings(void) {
    s_req_cfg_refresh = true;
}

void modbus_jsd_init(void) {
    if (!s_write_q) s_write_q = xQueueCreate(1, sizeof(InvWriteReq));
    xTaskCreate(modbus_task, "modbus_jsd", 5120, nullptr, 5, nullptr);
}
