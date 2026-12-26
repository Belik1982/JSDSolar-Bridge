#include "jkbms_ble.h"
#include "app_state.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "host/ble_att.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "syscfg/syscfg.h"

#if !MYNEWT_VAL(BLE_GATTS)
#error "BLE_GATTS=0 breaks incoming GATT notifications and leaks ACL mbufs in ESP-IDF NimBLE"
#endif

static const char *TAG = "jkbms_ble";

static const ble_uuid16_t kUuidJkSvc = BLE_UUID16_INIT(0xFFE0);
static const ble_uuid16_t kUuidJkChr = BLE_UUID16_INIT(0xFFE1);
static const ble_uuid16_t kUuidCccd  = BLE_UUID16_INIT(BLE_GATT_DSC_CLT_CFG_UUID16);

enum BleState : uint8_t {
    BLE_ST_IDLE = 0,
    BLE_ST_CONNECTING,
    BLE_ST_DISCOVERING,
    BLE_ST_READY,
    BLE_ST_DISCONNECTING,
};

struct Jk02Layout {
    uint8_t offset;
    uint8_t offset2;
    uint8_t mos_off;
    uint8_t err_off;
    bool    err_u32;
};

static const Jk02Layout kLayout24S = { 0,  0, 134, 136, false };
static const Jk02Layout kLayout32S = { 16, 32, 112 + 32, 134 + 32, true };

static volatile BleState s_ble_state = BLE_ST_IDLE;
static volatile uint32_t s_state_since_ms = 0;
static volatile bool s_ble_synced = false;
static volatile uint32_t s_ble_reset_ms = 0;
static uint8_t s_own_addr_type = 0;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_svc_start = 0;
static uint16_t s_svc_end = 0;
static uint16_t s_chr_val_handle = 0;
static uint16_t s_cccd_handle = 0;

static volatile bool s_device_info_received = false;
static volatile bool s_periodic_got_frame = false;
static uint32_t s_last_devinfo_req_ms = 0;
static uint32_t s_last_cell_poll_ms = 0;
static uint32_t s_ready_at_ms = 0;
static volatile bool s_just_subscribed = false;
static volatile bool s_reapply_cfg = false;
static volatile bool s_mac_changed = false;
static uint8_t s_conn_fail_streak = 0;      // attempts since BLE_ST_READY was last reached
static uint32_t s_conn_attempt_end_ms = 0;
static volatile bool s_req_scan = false;
static volatile bool s_logged_cell_first = false;
static uint8_t s_notify_log_cnt = 0;

static bool s_pause_active = false;
static uint32_t s_pause_start_ms = 0;
static uint32_t s_pause_dur_ms = 0;

// Frame assembly in host task -> decoded in jkbms_poll_task
static uint8_t s_notify_tmp[300];
static uint8_t s_asm_buf[384];
static size_t s_asm_len = 0;
static uint8_t s_ready_devinfo[300];
static volatile bool s_has_devinfo_frame = false;
static uint8_t s_ready_cellinfo[300];
static volatile bool s_has_cellinfo_frame = false;
static uint8_t s_ready_settings[300];
static volatile bool s_has_settings_frame = false;
static volatile bool s_crc_error_flag = false;
static portMUX_TYPE s_rx_mux = portMUX_INITIALIZER_UNLOCKED;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

static void set_ble_state(BleState st) {
    s_ble_state = st;
    s_state_since_ms = app_millis();
}

// 5s, 10s, 20s, 40s, 60s, 60s...
static uint32_t connect_backoff_ms(void) {
    if (s_conn_fail_streak == 0) return 0;
    uint32_t ms = 5000U << (s_conn_fail_streak - 1);
    return (ms > 60000U) ? 60000U : ms;
}

static void set_ble_diag(uint8_t stage, uint8_t err, int16_t rc) {
    app_state_lock();
    if (stage != 255) g_bms.diag_stage = stage;
    if (stage == 8 && err == 0) {
        g_bms.diag_err = 0;
        g_bms.diag_err_rc = 0;
    } else if (err != 0) {
        g_bms.diag_err = err;
        g_bms.diag_err_rc = rc;
    }
    app_state_unlock();
}

static void safe_terminate_from_poll(uint16_t conn_handle) {
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE) return;
    set_ble_state(BLE_ST_DISCONNECTING);
    esp_task_wdt_delete(nullptr);
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    esp_task_wdt_add(nullptr);
}

static bool parse_mac_str(const char *str, uint8_t out_le[6]) {
    if (!str || strlen(str) != 17) return false;
    unsigned int b[6] = {};
    if (sscanf(str, "%02x:%02x:%02x:%02x:%02x:%02x",
               &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) out_le[i] = (uint8_t)b[i];
    return true;
}

static void format_mac_str(const uint8_t addr_le[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             addr_le[5], addr_le[4], addr_le[3], addr_le[2], addr_le[1], addr_le[0]);
}

static inline uint16_t u16_le(const uint8_t *p, size_t off) {
    return uint16_t(p[off]) | (uint16_t(p[off + 1]) << 8);
}

static inline uint32_t u32_le(const uint8_t *p, size_t off) {
    return uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8) |
           (uint32_t(p[off + 2]) << 16) | (uint32_t(p[off + 3]) << 24);
}

static uint8_t jk_crc(const uint8_t *data, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return sum;
}

static bool send_jk_cmd(uint8_t reg) {
    uint16_t ch = s_conn_handle;
    uint16_t vh = s_chr_val_handle;
    if (s_ble_state != BLE_ST_READY || ch == BLE_HS_CONN_HANDLE_NONE || vh == 0) {
        return false;
    }
    uint8_t frame[20] = {0xAA, 0x55, 0x90, 0xEB, reg, 0x00};
    frame[19] = jk_crc(frame, 19);
    int rc = ble_gattc_write_no_rsp_flat(ch, vh, frame, sizeof(frame));
    if (rc != 0) {
        ESP_LOGW(TAG, "send_jk_cmd(0x%02X) failed: rc=%d", reg, rc);
        return false;
    }
    ESP_LOGI(TAG, "Sent JK cmd 0x%02X", reg);
    return true;
}

static void decode_device_info(const uint8_t *raw) {
    char model[20] = {};
    char hw[12] = {};
    char sw[12] = {};
    char ser[16] = {};

    memcpy(model, raw + 6, 16); model[16] = '\0';
    memcpy(hw, raw + 22, 8);   hw[8] = '\0';
    memcpy(sw, raw + 30, 8);   sw[8] = '\0';
    memcpy(ser, raw + 86, 11); ser[11] = '\0';

    const char *p = sw;
    while (*p && !isdigit((unsigned char)*p)) ++p;
    unsigned long sw_major = strtoul(p, nullptr, 10);
    uint8_t auto_proto = (sw_major >= 11) ? BMS_PROTO_JK02_32S : BMS_PROTO_JK02_24S;

    app_state_lock();
    strncpy(g_bms.model, model, sizeof(g_bms.model) - 1);
    strncpy(g_bms.hw_ver, hw, sizeof(g_bms.hw_ver) - 1);
    strncpy(g_bms.sw_ver, sw, sizeof(g_bms.sw_ver) - 1);
    strncpy(g_bms.serial, ser, sizeof(g_bms.serial) - 1);
    g_bms.detected_proto = (g_cfg.bms_proto == BMS_PROTO_AUTO) ? auto_proto : g_cfg.bms_proto;
    g_bms.frames_rx_mask |= 0x01;
    g_bms.diag_stage = 7;
    app_state_unlock();

    s_device_info_received = true;
    ESP_LOGI(TAG, "JK BMS DeviceInfo: model='%s' hw='%s' sw='%s' proto=%s",
             model, hw, sw, (auto_proto == BMS_PROTO_JK02_32S) ? "JK02_32S" : "JK02_24S");
}

static float decode_temp(int16_t raw_t) {
    return (raw_t == -2000) ? NAN : ((float)raw_t * 0.1f);
}

static void decode_cell_info(const uint8_t *raw) {
    uint8_t proto = 0;
    app_state_lock();
    if (g_cfg.bms_proto != BMS_PROTO_AUTO) {
        proto = g_cfg.bms_proto;
    } else {
        proto = g_bms.detected_proto;
    }
    app_state_unlock();

    if (proto == 0) {
        ESP_LOGD(TAG, "Ignoring 0x02 frame until DeviceInfo (0x03) determines 24S/32S");
        return;
    }

    const Jk02Layout &ly = (proto == BMS_PROTO_JK02_32S) ? kLayout32S : kLayout24S;

    uint16_t cells_mv[MAX_BMS_CELLS] = {};
    uint16_t cells_res[MAX_BMS_CELLS] = {};
    uint8_t active_cells = 0;
    uint16_t min_mv = 0xFFFF;
    uint16_t max_mv = 0;
    uint8_t min_idx = 0;
    uint8_t max_idx = 0;
    uint32_t sum_mv = 0;

    for (uint8_t i = 0; i < MAX_BMS_CELLS; ++i) {
        uint16_t mv = u16_le(raw, 6 + i * 2);
        uint16_t rm = u16_le(raw, 64 + ly.offset + i * 2);
        cells_mv[i] = mv;
        cells_res[i] = rm;
        if (mv > 0) {
            active_cells++;
            sum_mv += mv;
            if (mv < min_mv) { min_mv = mv; min_idx = i + 1; }
            if (mv > max_mv) { max_mv = mv; max_idx = i + 1; }
        }
    }

    float pack_v = u32_le(raw, 118 + ly.offset2) * 0.001f;
    float current_a = (int32_t)u32_le(raw, 126 + ly.offset2) * 0.001f;
    float power_w = pack_v * current_a;

    float temp1 = decode_temp((int16_t)u16_le(raw, 130 + ly.offset2));
    float temp2 = decode_temp((int16_t)u16_le(raw, 132 + ly.offset2));
    float mos_t = decode_temp((int16_t)u16_le(raw, ly.mos_off));

    uint32_t err_mask = ly.err_u32
        ? u32_le(raw, ly.err_off)
        : u16_le(raw, ly.err_off);

    float bal_cur = (int16_t)u16_le(raw, 138 + ly.offset2) * 0.001f;
    uint8_t bal_act = raw[140 + ly.offset2];
    float soc = (float)raw[141 + ly.offset2];
    float rem_ah = u32_le(raw, 142 + ly.offset2) * 0.001f;
    float nom_ah = u32_le(raw, 146 + ly.offset2) * 0.001f;
    uint32_t cyc = u32_le(raw, 150 + ly.offset2);
    float cyc_ah = u32_le(raw, 154 + ly.offset2) * 0.001f;
    float soh = (float)raw[158 + ly.offset2];
    uint32_t runtime_s = u32_le(raw, 162 + ly.offset2);
    bool chg_mos = (raw[166 + ly.offset2] != 0);
    bool disch_mos = (raw[167 + ly.offset2] != 0);
    bool heat = (raw[183 + ly.offset2] != 0);

    app_state_lock();
    g_bms.online = true;
    g_bms.last_ok_ms = app_millis();
    g_bms.ok_count++;
    g_bms.detected_proto = proto;
    g_bms.cell_count = active_cells;
    memcpy(g_bms.cell_mv, cells_mv, sizeof(cells_mv));
    memcpy(g_bms.cell_res_mohm, cells_res, sizeof(cells_res));
    g_bms.min_cell_mv = (active_cells > 0) ? min_mv : 0;
    g_bms.max_cell_mv = (active_cells > 0) ? max_mv : 0;
    g_bms.min_cell_idx = min_idx;
    g_bms.max_cell_idx = max_idx;
    g_bms.avg_cell_mv = (active_cells > 0) ? (uint16_t)(sum_mv / active_cells) : 0;
    g_bms.delta_cell_mv = (active_cells > 0 && max_mv >= min_mv) ? (max_mv - min_mv) : 0;

    g_bms.pack_v = pack_v;
    g_bms.current_a = current_a;
    g_bms.power_w = power_w;
    g_bms.temp1_c = temp1;
    g_bms.temp2_c = temp2;
    g_bms.mosfet_temp_c = mos_t;
    g_bms.errors_mask = err_mask;
    g_bms.balance_current_a = bal_cur;
    g_bms.balance_action = bal_act;
    g_bms.soc_pct = soc;
    g_bms.remain_ah = rem_ah;
    g_bms.nominal_ah = nom_ah;
    g_bms.cycles = cyc;
    g_bms.cycle_cap_ah = cyc_ah;
    g_bms.soh_pct = soh;
    g_bms.runtime_s = runtime_s;
    g_bms.chg_mos = chg_mos;
    g_bms.disch_mos = disch_mos;
    g_bms.heating = heat;
    g_bms.frames_rx_mask |= 0x02;
    g_bms.diag_stage = 8;
    g_bms.diag_err = 0;
    g_bms.diag_err_rc = 0;
    uint16_t delta_mv = g_bms.delta_cell_mv;
    app_state_unlock();

    s_periodic_got_frame = true;
    if (!s_logged_cell_first) {
        s_logged_cell_first = true;
        ESP_LOGI(TAG, "JK BMS CellInfo: %uS %.2fV %.2fA SOC=%u%% delta=%umV",
                 (unsigned)active_cells, pack_v, current_a, (unsigned)soc, (unsigned)delta_mv);
    }
}

static void decode_bms_settings(const uint8_t *raw) {
    uint32_t uvp   = u32_le(raw, 10);
    uint32_t uvpr  = u32_le(raw, 14);
    uint32_t ovp   = u32_le(raw, 18);
    uint32_t ovpr  = u32_le(raw, 22);
    uint32_t btrig = u32_le(raw, 26);
    uint32_t s100  = u32_le(raw, 30);
    uint32_t s0    = u32_le(raw, 34);
    uint32_t rcv   = u32_le(raw, 38);
    uint32_t rfv   = u32_le(raw, 42);
    uint32_t poff  = u32_le(raw, 46);
    uint32_t mchg  = u32_le(raw, 50);
    uint32_t mdis  = u32_le(raw, 62);
    uint32_t mbal  = u32_le(raw, 78);
    uint32_t cells = u32_le(raw, 114);
    uint32_t nom   = u32_le(raw, 130);
    uint32_t bstr  = u32_le(raw, 138);

    bool sane = (cells >= 4 && cells <= 24) &&
                (uvp >= 2000 && uvp <= 3300) &&
                (ovp >= 3400 && ovp <= 4350) &&
                (ovp > uvp + 300) &&
                (ovpr == 0 || (ovpr > uvp && ovpr < ovp)) &&
                (uvpr == 0 || (uvpr > uvp && uvpr < ovp)) &&
                (poff == 0 || poff <= uvp) &&
                (mchg >= 1000 && mchg <= 500000) &&
                (mdis >= 1000 && mdis <= 600000);
    if (!sane) {
        ESP_LOGW(TAG, "JK BMS 0x01 settings failed sanity check (cells=%lu uvp=%lu ovp=%lu chg=%lu dis=%lu)",
                 (unsigned long)cells, (unsigned long)uvp, (unsigned long)ovp,
                 (unsigned long)mchg, (unsigned long)mdis);
        return;
    }

    uint32_t now = app_millis();
    app_state_lock();
    bool first = !g_bms.cfg.valid;
    bool changed = g_bms.cfg.valid &&
                   (g_bms.cfg.cell_ovp_mv != (uint16_t)ovp ||
                    g_bms.cfg.cell_uvp_mv != (uint16_t)uvp ||
                    g_bms.cfg.max_chg_ma != mchg ||
                    g_bms.cfg.max_disch_ma != mdis);
    g_bms.cfg.valid = true;
    g_bms.cfg.last_rx_ms = now;
    g_bms.cfg.cell_uvp_mv = (uint16_t)uvp;
    g_bms.cfg.cell_uvpr_mv = (uint16_t)uvpr;
    g_bms.cfg.cell_ovp_mv = (uint16_t)ovp;
    g_bms.cfg.cell_ovpr_mv = (uint16_t)ovpr;
    g_bms.cfg.bal_trig_mv = (uint16_t)(btrig > 65535 ? 65535 : btrig);
    g_bms.cfg.soc100_mv = (uint16_t)(s100 > 65535 ? 65535 : s100);
    g_bms.cfg.soc0_mv = (uint16_t)(s0 > 65535 ? 65535 : s0);
    g_bms.cfg.rcv_mv = (uint16_t)(rcv > 65535 ? 65535 : rcv);
    g_bms.cfg.rfv_mv = (uint16_t)(rfv > 65535 ? 65535 : rfv);
    g_bms.cfg.power_off_mv = (uint16_t)(poff > 65535 ? 65535 : poff);
    g_bms.cfg.max_chg_ma = mchg;
    g_bms.cfg.max_disch_ma = mdis;
    g_bms.cfg.max_bal_ma = mbal;
    g_bms.cfg.cfg_cells = (uint8_t)cells;
    g_bms.cfg.nom_mah = nom;
    g_bms.cfg.bal_start_mv = (uint16_t)(bstr > 65535 ? 65535 : bstr);
    g_bms.cfg.chg_sw = (raw[118] != 0);
    g_bms.cfg.dsg_sw = (raw[122] != 0);
    g_bms.cfg.bal_sw = (raw[126] != 0);
    g_bms.frames_rx_mask |= 0x04;
    app_state_unlock();

    if (first || changed) {
        ESP_LOGI(TAG, "JK BMS 0x01 settings %s: %luS OVP=%lumV OVPR=%lumV UVP=%lumV UVPR=%lumV POff=%lumV COCP=%luA DOCP=%luA BalStart=%lumV",
                 changed ? "CHANGED" : "decoded",
                 (unsigned long)cells, (unsigned long)ovp, (unsigned long)ovpr,
                 (unsigned long)uvp, (unsigned long)uvpr, (unsigned long)poff,
                 (unsigned long)(mchg / 1000U), (unsigned long)(mdis / 1000U), (unsigned long)bstr);
    }
}

static void resync_asm_buf(size_t skip_bytes) {
    static const uint8_t PRE[4] = {0x55, 0xAA, 0xEB, 0x90};
    if (skip_bytes >= s_asm_len) {
        s_asm_len = 0;
        return;
    }
    size_t rem = s_asm_len - skip_bytes;
    memmove(s_asm_buf, s_asm_buf + skip_bytes, rem);
    s_asm_len = rem;
    if (s_asm_len >= 4) {
        for (size_t i = 0; i <= s_asm_len - 4; ++i) {
            if (memcmp(s_asm_buf + i, PRE, 4) == 0) {
                if (i > 0) {
                    memmove(s_asm_buf, s_asm_buf + i, s_asm_len - i);
                    s_asm_len -= i;
                }
                return;
            }
        }
        // Keep last 3 bytes in case preamble splits across notifications
        if (s_asm_len > 3) {
            memmove(s_asm_buf, s_asm_buf + s_asm_len - 3, 3);
            s_asm_len = 3;
        }
    }
}

static void check_completed_asm_frame(void) {
    if (s_asm_len < 300) return;
    if (jk_crc(s_asm_buf, 299) != s_asm_buf[299]) {
        s_crc_error_flag = true;
        resync_asm_buf(4);
        return;
    }
    portENTER_CRITICAL(&s_rx_mux);
    if (s_asm_buf[4] == 0x03) {
        memcpy(s_ready_devinfo, s_asm_buf, 300);
        s_has_devinfo_frame = true;
    } else if (s_asm_buf[4] == 0x02) {
        memcpy(s_ready_cellinfo, s_asm_buf, 300);
        s_has_cellinfo_frame = true;
    } else if (s_asm_buf[4] == 0x01) {
        memcpy(s_ready_settings, s_asm_buf, 300);
        s_has_settings_frame = true;
    }
    portEXIT_CRITICAL(&s_rx_mux);
    resync_asm_buf(300);
}

static void assemble_jk_chunk(const uint8_t *data, uint16_t len) {
    static const uint8_t PRE[4] = {0x55, 0xAA, 0xEB, 0x90};
    bool starts_with_pre = (len >= 4 && memcmp(data, PRE, 4) == 0);

    if (s_asm_len == 0) {
        const uint8_t *pre = nullptr;
        if (len >= 4) {
            for (uint16_t i = 0; i <= len - 4; ++i) {
                if (memcmp(data + i, PRE, 4) == 0) {
                    pre = data + i;
                    break;
                }
            }
        }
        if (!pre) return;
        uint16_t tail = (uint16_t)((data + len) - pre);
        if (tail > sizeof(s_asm_buf)) tail = sizeof(s_asm_buf);
        memcpy(s_asm_buf, pre, tail);
        s_asm_len = tail;
        check_completed_asm_frame();
        return;
    }

    if (starts_with_pre) {
        uint16_t copy_n = (len > sizeof(s_asm_buf)) ? sizeof(s_asm_buf) : len;
        memcpy(s_asm_buf, data, copy_n);
        s_asm_len = copy_n;
        check_completed_asm_frame();
        return;
    }

    size_t copy_n = len;
    if (s_asm_len + copy_n > sizeof(s_asm_buf)) {
        copy_n = sizeof(s_asm_buf) - s_asm_len;
    }
    memcpy(s_asm_buf + s_asm_len, data, copy_n);
    s_asm_len += copy_n;
    check_completed_asm_frame();
}

static int cccd_write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg) {
    (void)attr; (void)arg;
    if (error->status == 0) {
        s_device_info_received = false;
        s_just_subscribed = true;
        s_logged_cell_first = false;
        s_ready_at_ms = app_millis();
        set_ble_state(BLE_ST_READY);
        set_ble_diag(6, 0, 0);
        ESP_LOGI(TAG, "Subscribed to JK BMS notifications (0xFFE1)");
    } else {
        ESP_LOGW(TAG, "CCCD write failed: status=%d", error->status);
        set_ble_diag(5, 6, (int16_t)error->status);
        set_ble_state(BLE_ST_DISCONNECTING);
        ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

static int disc_dsc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg) {
    (void)chr_val_handle; (void)arg;
    if (error->status == 0 && dsc) {
        if (ble_uuid_cmp(&dsc->uuid.u, &kUuidCccd.u) == 0) {
            s_cccd_handle = dsc->handle;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        if (s_cccd_handle != 0) {
            uint8_t val[2] = {0x01, 0x00};
            if (ble_gattc_write_flat(conn_handle, s_cccd_handle, val, sizeof(val), cccd_write_cb, nullptr) != 0) {
                set_ble_diag(5, 6, -1);
                set_ble_state(BLE_ST_DISCONNECTING);
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else {
            ESP_LOGW(TAG, "CCCD not found on JK BMS");
            set_ble_diag(5, 6, 0);
            set_ble_state(BLE_ST_DISCONNECTING);
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    ESP_LOGW(TAG, "DSC discovery error=%d", error->status);
    set_ble_diag(5, 6, (int16_t)error->status);
    set_ble_state(BLE_ST_DISCONNECTING);
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    return 0;
}

static int disc_chr_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg) {
    (void)arg;
    if (error->status == 0 && chr) {
        s_chr_val_handle = chr->val_handle;
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        if (s_chr_val_handle != 0) {
            s_cccd_handle = 0;
            set_ble_diag(5, 0, 0);
            if (ble_gattc_disc_all_dscs(conn_handle, s_chr_val_handle, s_svc_end, disc_dsc_cb, nullptr) != 0) {
                set_ble_diag(5, 6, -1);
                set_ble_state(BLE_ST_DISCONNECTING);
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else {
            ESP_LOGW(TAG, "Characteristic 0xFFE1 not found");
            set_ble_diag(4, 5, 0);
            set_ble_state(BLE_ST_DISCONNECTING);
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    ESP_LOGW(TAG, "CHR discovery error=%d", error->status);
    set_ble_diag(4, 5, (int16_t)error->status);
    set_ble_state(BLE_ST_DISCONNECTING);
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    return 0;
}

static int disc_svc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *service, void *arg) {
    (void)arg;
    if (error->status == 0 && service) {
        s_svc_start = service->start_handle;
        s_svc_end = service->end_handle;
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        if (s_svc_start != 0) {
            s_chr_val_handle = 0;
            set_ble_diag(4, 0, 0);
            if (ble_gattc_disc_chrs_by_uuid(conn_handle, s_svc_start, s_svc_end,
                                            &kUuidJkChr.u, disc_chr_cb, nullptr) != 0) {
                set_ble_diag(4, 5, -1);
                set_ble_state(BLE_ST_DISCONNECTING);
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else {
            ESP_LOGW(TAG, "Service 0xFFE0 not found");
            set_ble_diag(3, 4, 0);
            set_ble_state(BLE_ST_DISCONNECTING);
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    ESP_LOGW(TAG, "SVC discovery error=%d", error->status);
    set_ble_diag(3, 4, (int16_t)error->status);
    set_ble_state(BLE_ST_DISCONNECTING);
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    return 0;
}

static int mtu_exchange_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg) {
    (void)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "BLE ATT MTU negotiated: %u", (unsigned)mtu);
    } else {
        ESP_LOGW(TAG, "MTU exchange status=%d, continuing discovery", error->status);
    }
    if (s_ble_state == BLE_ST_DISCOVERING) {
        if (ble_gattc_disc_svc_by_uuid(conn_handle, &kUuidJkSvc.u, disc_svc_cb, nullptr) != 0) {
            set_ble_state(BLE_ST_DISCONNECTING);
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

static void handle_scan_result(const struct ble_gap_disc_desc *disc) {
    struct ble_hs_adv_fields fields = {};
    ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);

    char name[32] = {};
    if (fields.name && fields.name_len > 0) {
        size_t nl = fields.name_len;
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, fields.name, nl);
        name[nl] = '\0';
    }

    bool is_jk = (strncasecmp(name, "JK", 2) == 0);
    for (uint8_t i = 0; i < fields.num_uuids16; ++i) {
        if (fields.uuids16[i].value == 0xFFE0) is_jk = true;
    }

    char mac[18] = {};
    format_mac_str(disc->addr.val, mac);

    app_state_lock();
    int found = -1;
    for (size_t i = 0; i < g_ble_scan_count; ++i) {
        if (strcmp(g_ble_scan[i].mac, mac) == 0) { found = (int)i; break; }
    }
    if (found < 0 && g_ble_scan_count < MAX_BLE_SCAN_ITEMS) {
        found = (int)g_ble_scan_count++;
        memset(&g_ble_scan[found], 0, sizeof(g_ble_scan[found]));
        strncpy(g_ble_scan[found].mac, mac, sizeof(g_ble_scan[found].mac) - 1);
    }
    if (found >= 0) {
        g_ble_scan[found].addr_type = disc->addr.type;
        g_ble_scan[found].rssi = disc->rssi;
        if (name[0]) strncpy(g_ble_scan[found].name, name, sizeof(g_ble_scan[found].name) - 1);
        if (is_jk) g_ble_scan[found].is_jk = true;
    }
    app_state_unlock();
}

static int gap_event_cb(struct ble_gap_event *event, void *arg) {
    (void)arg;
    switch (event->type) {
        case BLE_GAP_EVENT_DISC:
            handle_scan_result(&event->disc);
            break;

        case BLE_GAP_EVENT_DISC_COMPLETE:
            app_state_lock();
            g_ble_scanning = false;
            app_state_unlock();
            ESP_LOGI(TAG, "BLE scan complete");
            break;

        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                s_conn_handle = event->connect.conn_handle;
                s_asm_len = 0;
                s_svc_start = 0;
                s_svc_end = 0;
                s_chr_val_handle = 0;
                s_cccd_handle = 0;
                s_notify_log_cnt = 0;
                set_ble_state(BLE_ST_DISCOVERING);
                app_state_lock();
                g_bms.connected = true;
                g_bms.diag_stage = 3;
                app_state_unlock();
                ESP_LOGI(TAG, "Connected to JK BMS (handle=%u)", s_conn_handle);
                if (ble_gattc_exchange_mtu(s_conn_handle, mtu_exchange_cb, nullptr) != 0) {
                    if (ble_gattc_disc_svc_by_uuid(s_conn_handle, &kUuidJkSvc.u, disc_svc_cb, nullptr) != 0) {
                        set_ble_diag(3, 4, -1);
                        set_ble_state(BLE_ST_DISCONNECTING);
                        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                    }
                }
            } else {
                set_ble_state(BLE_ST_IDLE);
                app_state_lock();
                g_bms.connected = false;
                g_bms.err_count++;
                g_bms.diag_stage = 1;
                g_bms.diag_err = 2;
                g_bms.diag_err_rc = (int16_t)event->connect.status;
                app_state_unlock();
                ESP_LOGW(TAG, "BLE connect failed: status=%d", event->connect.status);
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            set_ble_state(BLE_ST_IDLE);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            s_svc_start = 0;
            s_svc_end = 0;
            s_chr_val_handle = 0;
            s_cccd_handle = 0;
            s_asm_len = 0;
            s_device_info_received = false;
            s_just_subscribed = false;
            portENTER_CRITICAL(&s_rx_mux);
            s_has_devinfo_frame = false;
            s_has_cellinfo_frame = false;
            portEXIT_CRITICAL(&s_rx_mux);
            app_state_lock();
            g_bms.connected = false;
            g_bms.diag_stage = s_ble_synced ? 1 : 0;
            g_bms.diag_err = 10;
            g_bms.diag_err_rc = (int16_t)event->disconnect.reason;
            app_state_unlock();
            ESP_LOGI(TAG, "Disconnected from JK BMS (reason=%d)", event->disconnect.reason);
            break;

        case BLE_GAP_EVENT_NOTIFY_RX: {
            if (event->notify_rx.conn_handle != s_conn_handle ||
                event->notify_rx.attr_handle != s_chr_val_handle) {
                break;
            }
            if (s_ble_state == BLE_ST_DISCONNECTING) break; // late frames may belong to a replaced BMS
            uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
            if (len > sizeof(s_notify_tmp)) len = sizeof(s_notify_tmp);
            if (os_mbuf_copydata(event->notify_rx.om, 0, len, s_notify_tmp) == 0) {
                if (s_notify_log_cnt < 3) {
                    s_notify_log_cnt++;
                    ESP_LOGI(TAG, "NOTIFY_RX #%u len=%u hdr=%02X %02X %02X %02X %02X %02X",
                             (unsigned)s_notify_log_cnt, (unsigned)len,
                             len > 0 ? s_notify_tmp[0] : 0, len > 1 ? s_notify_tmp[1] : 0,
                             len > 2 ? s_notify_tmp[2] : 0, len > 3 ? s_notify_tmp[3] : 0,
                             len > 4 ? s_notify_tmp[4] : 0, len > 5 ? s_notify_tmp[5] : 0);
                }
                assemble_jk_chunk(s_notify_tmp, len);
            }
            break;
        }

        default:
            break;
    }
    return 0;
}

static void on_ble_sync(void) {
    ble_att_set_preferred_mtu(247);
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) == 0) {
        s_ble_synced = true;
        s_ble_reset_ms = 0;
        set_ble_diag(1, 0, 0);
        ESP_LOGI(TAG, "NimBLE host synced (addr_type=%u)", s_own_addr_type);
    } else {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed");
    }
}

static void on_ble_reset(int reason) {
    s_ble_synced = false;
    s_ble_reset_ms = app_millis();
    set_ble_state(BLE_ST_IDLE);
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_svc_start = 0;
    s_svc_end = 0;
    s_chr_val_handle = 0;
    s_cccd_handle = 0;
    s_asm_len = 0;
    s_device_info_received = false;
    s_just_subscribed = false;
    portENTER_CRITICAL(&s_rx_mux);
    s_has_devinfo_frame = false;
    s_has_cellinfo_frame = false;
    portEXIT_CRITICAL(&s_rx_mux);
    app_state_lock();
    g_bms.connected = false;
    g_bms.diag_stage = 0;
    g_bms.diag_err = 1;
    g_bms.diag_err_rc = (int16_t)reason;
    app_state_unlock();
    ESP_LOGW(TAG, "NimBLE host reset (reason=%d)", reason);
}

static void ble_host_task(void *param) {
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void process_pending_ble_frame(void) {
    if (s_crc_error_flag) {
        s_crc_error_flag = false;
        app_state_lock();
        g_bms.err_count++;
        g_bms.diag_err = 9;
        g_bms.diag_err_rc = 0;
        app_state_unlock();
        ESP_LOGW(TAG, "JK BMS frame CRC mismatch");
    }

    uint8_t local[300];
    bool have_devinfo = false;
    portENTER_CRITICAL(&s_rx_mux);
    if (s_has_devinfo_frame) {
        memcpy(local, s_ready_devinfo, sizeof(local));
        s_has_devinfo_frame = false;
        have_devinfo = true;
    }
    portEXIT_CRITICAL(&s_rx_mux);
    if (have_devinfo) {
        decode_device_info(local);
    }

    bool have_settings = false;
    portENTER_CRITICAL(&s_rx_mux);
    if (s_has_settings_frame) {
        memcpy(local, s_ready_settings, sizeof(local));
        s_has_settings_frame = false;
        have_settings = true;
    }
    portEXIT_CRITICAL(&s_rx_mux);
    if (have_settings) {
        decode_bms_settings(local);
    }

    bool have_cellinfo = false;
    portENTER_CRITICAL(&s_rx_mux);
    if (s_has_cellinfo_frame) {
        memcpy(local, s_ready_cellinfo, sizeof(local));
        s_has_cellinfo_frame = false;
        have_cellinfo = true;
    }
    portEXIT_CRITICAL(&s_rx_mux);
    if (have_cellinfo) {
        decode_cell_info(local);
    }
}

static void jkbms_poll_task(void *arg) {
    (void)arg;
    esp_task_wdt_add(nullptr);
    vTaskDelay(pdMS_TO_TICKS(3500));

    while (true) {
        esp_task_wdt_reset();

        if (!s_ble_synced && s_ble_reset_ms != 0 && (app_millis() - s_ble_reset_ms) > 30000) {
            ESP_LOGE(TAG, "BLE controller wedged >30s after reset, rebooting...");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }

        if (s_reapply_cfg) {
            s_reapply_cfg = false;
            if (s_ble_state != BLE_ST_IDLE && s_ble_state != BLE_ST_DISCONNECTING) {
                safe_terminate_from_poll(s_conn_handle);
            }
            s_device_info_received = false;
            s_last_cell_poll_ms = 0;
            s_conn_fail_streak = 0;
            portENTER_CRITICAL(&s_rx_mux);
            s_has_devinfo_frame = false;
            s_has_cellinfo_frame = false;
            s_has_settings_frame = false;
            portEXIT_CRITICAL(&s_rx_mux);
            app_state_lock();
            g_bms.detected_proto = 0;
            g_bms.online = false;
            if (s_mac_changed) {
                s_mac_changed = false;
                g_bms.cfg.valid = false;
            }
            app_state_unlock();
        }

        process_pending_ble_frame();

        uint32_t now = app_millis();
        bool enabled = false;
        char mac_str[18] = {};
        uint8_t addr_type = 0;
        uint8_t poll_mode = BMS_MODE_CONTINUOUS;
        uint16_t poll_s = 15;
        bool scanning = false;
        uint32_t bms_last_ok_ms = 0;

        app_state_lock();
        enabled = g_cfg.bms_enabled;
        strncpy(mac_str, g_cfg.bms_mac, sizeof(mac_str) - 1);
        addr_type = g_cfg.bms_addr_type;
        poll_mode = g_cfg.bms_mode;
        poll_s = g_cfg.bms_poll_s;
        scanning = g_ble_scanning;
        bms_last_ok_ms = g_bms.last_ok_ms;
        if (s_pause_active) {
            uint32_t elapsed = now - s_pause_start_ms;
            if (elapsed >= s_pause_dur_ms) {
                s_pause_active = false;
                g_bms.paused_until_ms = 0;
            } else {
                g_bms.paused_until_ms = now + (s_pause_dur_ms - elapsed);
            }
        }
        if (g_bms.online && (int32_t)(now - g_bms.last_ok_ms) > (int32_t)(poll_s * 3000U + 30000U)) {
            g_bms.online = false;
            g_bms.diag_err = 8;
            g_bms.diag_err_rc = 0;
        }
        app_state_unlock();

        BleState st = s_ble_state;
        uint32_t st_age = now - s_state_since_ms;
        if (st == BLE_ST_CONNECTING && st_age > 8500) {
            ESP_LOGW(TAG, "BLE connect timeout, cancelling");
            ble_gap_conn_cancel();
            set_ble_state(BLE_ST_IDLE);
            set_ble_diag(1, 3, 0);
        } else if (st == BLE_ST_DISCOVERING && st_age > 12000) {
            ESP_LOGW(TAG, "BLE GATT discovery timeout, disconnecting");
            set_ble_diag(255, 7, 0);
            safe_terminate_from_poll(s_conn_handle);
        } else if (st == BLE_ST_DISCONNECTING && st_age > 10000) {
            ESP_LOGW(TAG, "BLE disconnect timeout, resetting state");
            set_ble_state(BLE_ST_IDLE);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            app_state_lock();
            g_bms.connected = false;
            app_state_unlock();
        }

        uint8_t target_le[6] = {};
        bool valid_mac = parse_mac_str(mac_str, target_le);

        if (s_ble_synced && s_req_scan) {
            s_req_scan = false;
            if (s_ble_state == BLE_ST_CONNECTING) {
                ble_gap_conn_cancel();
                set_ble_state(BLE_ST_IDLE);
            } else if (s_ble_state == BLE_ST_DISCOVERING || s_ble_state == BLE_ST_READY) {
                safe_terminate_from_poll(s_conn_handle);
                uint32_t wait_start = app_millis();
                while (s_ble_state != BLE_ST_IDLE && (app_millis() - wait_start) < 1000) {
                    esp_task_wdt_reset();
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
            }
            if (net_ble_lock(3000)) {
                struct ble_gap_disc_params dp = {};
                dp.filter_duplicates = 1;
                dp.passive = 0;
                dp.itvl = 0x0050;
                dp.window = 0x0030;
                int rc = ble_gap_disc(s_own_addr_type, 5000, &dp, gap_event_cb, nullptr);
                net_ble_unlock();
                if (rc != 0) {
                    app_state_lock();
                    g_ble_scanning = false;
                    app_state_unlock();
                    ESP_LOGW(TAG, "ble_gap_disc rc=%d", rc);
                }
            } else {
                app_state_lock();
                g_ble_scanning = false;
                app_state_unlock();
                ESP_LOGW(TAG, "ble_gap_disc skipped: net_ble_lock timeout");
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (!s_ble_synced || !enabled || !valid_mac || s_pause_active || scanning) {
            if (!s_ble_synced) {
                set_ble_diag(0, 1, 0);
            } else if (!enabled || s_pause_active) {
                set_ble_diag(1, 0, 0);
            } else if (enabled && !valid_mac) {
                set_ble_diag(1, 11, 0);
            }
            if ((s_ble_state == BLE_ST_DISCOVERING || s_ble_state == BLE_ST_READY) &&
                (!enabled || !valid_mac || s_pause_active)) {
                safe_terminate_from_poll(s_conn_handle);
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        if (s_ble_state == BLE_ST_IDLE) {
            if (poll_mode == BMS_MODE_PERIODIC && s_last_cell_poll_ms != 0 &&
                (uint32_t)(now - s_last_cell_poll_ms) < (uint32_t)poll_s * 1000U) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if ((uint32_t)(now - s_conn_attempt_end_ms) < connect_backoff_ms()) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if (net_ble_lock(3000)) {
                if (s_conn_fail_streak < 5) s_conn_fail_streak++; // cleared once BLE_ST_READY is reached
                ble_addr_t peer = {};
                peer.type = addr_type ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
                memcpy(peer.val, target_le, 6);

                struct ble_gap_conn_params cp = {};
                cp.scan_itvl = 0x0050;
                cp.scan_window = 0x0030;
                cp.itvl_min = 24;   // 30ms
                cp.itvl_max = 40;   // 50ms
                cp.latency = 0;
                cp.supervision_timeout = 500; // 5s (coex friendly)
                cp.min_ce_len = 0;
                cp.max_ce_len = 0;

                set_ble_state(BLE_ST_CONNECTING);
                set_ble_diag(2, 0, 0);
                s_periodic_got_frame = false;
                int rc = ble_gap_connect(s_own_addr_type, &peer, 8000, &cp, gap_event_cb, nullptr);
                if (rc != 0) {
                    set_ble_state(BLE_ST_IDLE);
                    set_ble_diag(1, 2, (int16_t)rc);
                    ESP_LOGW(TAG, "ble_gap_connect rc=%d", rc);
                } else {
                    while (s_ble_state == BLE_ST_CONNECTING && (app_millis() - s_state_since_ms) < 8500) {
                        esp_task_wdt_reset();
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }
                    if (s_ble_state == BLE_ST_CONNECTING) {
                        ble_gap_conn_cancel();
                        set_ble_state(BLE_ST_IDLE);
                        set_ble_diag(1, 3, 0);
                    }
                }
                net_ble_unlock();
                s_conn_attempt_end_ms = app_millis();
            }
        } else if (s_ble_state == BLE_ST_READY) {
            s_conn_fail_streak = 0;
            if (s_just_subscribed) {
                s_just_subscribed = false;
                s_last_devinfo_req_ms = 0;
                s_last_cell_poll_ms = 0;
            }
            // Wait 300ms after CCCD write before first command; never burst 0x97 + 0x96 together
            if (now - s_ready_at_ms >= 300) {
                uint32_t interval_ms = (uint32_t)poll_s * 1000U;
                if (interval_ms < 5000) interval_ms = 5000;

                if (!s_device_info_received) {
                    if (s_last_devinfo_req_ms == 0 || (uint32_t)(now - s_last_devinfo_req_ms) >= 1500) {
                        s_last_devinfo_req_ms = now;
                        send_jk_cmd(0x97);
                    }
                } else if ((s_last_cell_poll_ms == 0 && (uint32_t)(now - s_last_devinfo_req_ms) >= 300) ||
                           // 0x01 settings only arrive in reply to 0x96: refresh them on long-lived links
                           (s_last_cell_poll_ms != 0 && (uint32_t)(now - s_last_cell_poll_ms) >= 600000U) ||
                           (s_last_cell_poll_ms != 0 &&
                            (uint32_t)(now - s_last_cell_poll_ms) >= interval_ms &&
                            (bms_last_ok_ms == 0 || (uint32_t)(now - bms_last_ok_ms) >= interval_ms))) {
                    s_last_cell_poll_ms = now;
                    send_jk_cmd(0x96);
                }
            }
            if (poll_mode == BMS_MODE_PERIODIC && (s_periodic_got_frame || (now - s_state_since_ms) > 10000)) {
                vTaskDelay(pdMS_TO_TICKS(150));
                safe_terminate_from_poll(s_conn_handle);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void jkbms_ble_init(void) {
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_ble_sync;
    ble_hs_cfg.reset_cb = on_ble_reset;
    nimble_port_freertos_init(ble_host_task);
    xTaskCreate(jkbms_poll_task, "jkbms_ble", 4096, nullptr, 4, nullptr);
}

void jkbms_ble_apply_config(bool mac_changed) {
    if (mac_changed) {
        // Drop the old BMS limits right away; the poll task repeats this after disconnecting
        app_state_lock();
        g_bms.cfg.valid = false;
        app_state_unlock();
        s_mac_changed = true;
    }
    s_reapply_cfg = true;
}

bool jkbms_ble_start_scan(void) {
    if (!s_ble_synced) return false;
    app_state_lock();
    if (g_ble_scanning) {
        app_state_unlock();
        return true;
    }
    g_ble_scan_count = 0;
    g_ble_scanning = true;
    app_state_unlock();
    s_req_scan = true;
    return true;
}

void jkbms_ble_pause(uint32_t seconds) {
    if (seconds > 86400) seconds = 86400;
    uint32_t now = app_millis();
    app_state_lock();
    if (seconds == 0) {
        s_pause_active = false;
        g_bms.paused_until_ms = 0;
    } else {
        s_pause_active = true;
        s_pause_start_ms = now;
        s_pause_dur_ms = seconds * 1000U;
        g_bms.paused_until_ms = now + s_pause_dur_ms;
    }
    app_state_unlock();
    ESP_LOGI(TAG, "JK BMS BLE pause=%lu s", (unsigned long)seconds);
}
