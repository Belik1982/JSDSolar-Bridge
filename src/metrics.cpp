#include "metrics.h"
#include "app_state.h"
#include "modbus_jsd.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "metrics";
static char s_push_buf[8192];
static TaskHandle_t s_push_task = nullptr;
static SemaphoreHandle_t s_test_req_mutex = nullptr;
static SemaphoreHandle_t s_test_done_sem = nullptr;
static volatile int s_test_result = -1;

#define HIST_24H_CAP 288
#define HIST_30M_CAP 60
#define HIST_TEMP_NA INT8_MIN

struct HistPoint {
    uint32_t ts;
    int16_t  pv_w;
    int16_t  load_w;
    int16_t  grid_w;
    int16_t  bat_w;
    uint16_t bat_mv;
    uint16_t delta_mv;
    uint8_t  soc;
    int8_t   t_inv;
    int8_t   t_mos;
    uint8_t  state;
};
static_assert(sizeof(HistPoint) == 20, "HistPoint must be 20 bytes");

struct PowerPeak {
    int16_t  w;
    uint32_t ts;
};

struct DailyPeaks {
    int16_t   yday;
    PowerPeak pv;
    PowerPeak load;
    PowerPeak imp;
    PowerPeak exp;
    PowerPeak chg;
    PowerPeak dsg;
};

static HistPoint  s_hist_24h[HIST_24H_CAP];
static size_t     s_hist_24h_head = 0;
static size_t     s_hist_24h_count = 0;
static HistPoint  s_hist_30m[HIST_30M_CAP];
static size_t     s_hist_30m_head = 0;
static size_t     s_hist_30m_count = 0;
static DailyPeaks s_peaks = { -1, {}, {}, {}, {}, {}, {} };
static uint32_t   s_last_peak_ms = 0;
static uint32_t   s_last_h30_ms = 0;
static uint32_t   s_last_h24_ms = 0;

#define EVENT_RING_CAP 40

struct EventEntry {
    uint32_t ts;
    uint32_t seq;
    uint8_t  code;
    uint8_t  sev; // 0=info, 1=warn, 2=crit
    int16_t  v1;
    int32_t  v2;
};
static_assert(sizeof(EventEntry) == 16, "EventEntry must be 16 bytes");

static EventEntry s_events[EVENT_RING_CAP];
static size_t     s_ev_head = 0;
static size_t     s_ev_count = 0;
static uint32_t   s_ev_seq = 0;
static uint32_t   s_last_sched_ms = 0;

#define SCHED_ACTIONS          3    // 0=chg_prio, 1=ac_chg_a, 2=out_prio
#define SCHED_CHG_SOLAR_ONLY   1    // 0x4104: 0=PV+Grid, 1=Solar Only, 2=Grid First, 3=Solar First
#define SCHED_SOC_HYST_PCT     3

static uint32_t   s_last_sched_wr_ms[SCHED_ACTIONS] = {};
static uint8_t    s_sched_next_act = 0;
static bool       s_sched_soc_hold[MAX_SCHED_RULES] = {};

static void appendf(char *buf, size_t max_len, size_t *pos, const char *fmt, ...) {
    if (*pos >= max_len) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, max_len - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t adv = (size_t)n;
        if (*pos + adv >= max_len) *pos = max_len - 1;
        else *pos += adv;
    }
}

size_t metrics_render_prometheus(char *buf, size_t max_len) {
    if (!buf || max_len == 0) return 0;

    InverterState inv;
    InverterSettings inv_cfg;
    JkBmsState bms;
    SystemState sys;
    char host[33] = {};

    DailyPeaks peaks;
    uint32_t ev_seq = 0;
    app_state_lock();
    inv = g_inv;
    inv_cfg = g_inv_cfg;
    bms = g_bms;
    sys = g_sys;
    peaks = s_peaks;
    ev_seq = s_ev_seq;
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    app_state_unlock();

    uint8_t aud_err = 0, aud_warn = 0;
    modbus_jsd_compute_audit(&inv_cfg, &inv, &bms, nullptr, 0, &aud_err, &aud_warn);
    uint16_t rem_pwr = (inv_cfg.valid && inv_cfg.supported) ? inv_cfg.raw_411a[0x4123 - 0x411A] : 0;

    size_t p = 0;
    buf[0] = '\0';

    appendf(buf, max_len, &p,
            "# HELP jsdsolar_uptime_seconds Device uptime in seconds\n"
            "# TYPE jsdsolar_uptime_seconds counter\n"
            "jsdsolar_uptime_seconds{device=\"%s\"} %lu\n"
            "# HELP jsdsolar_heap_free_bytes Current free heap bytes\n"
            "# TYPE jsdsolar_heap_free_bytes gauge\n"
            "jsdsolar_heap_free_bytes{device=\"%s\"} %lu\n"
            "# HELP jsdsolar_heap_min_free_bytes Minimum ever free heap bytes\n"
            "# TYPE jsdsolar_heap_min_free_bytes gauge\n"
            "jsdsolar_heap_min_free_bytes{device=\"%s\"} %lu\n"
            "jsdsolar_wifi_rssi_dbm{device=\"%s\"} %d\n"
            "jsdsolar_reset_reason{device=\"%s\"} %d\n"
            "jsdsolar_last_push_timestamp_seconds{device=\"%s\"} %lld\n"
            "jsdsolar_modbus_ok_total{device=\"%s\"} %lu\n"
            "jsdsolar_modbus_errors_total{device=\"%s\"} %lu\n"
            "jsdsolar_bms_ok_total{device=\"%s\"} %lu\n"
            "jsdsolar_bms_errors_total{device=\"%s\"} %lu\n"
            "jsdsolar_inverter_online{device=\"%s\"} %d\n"
            "jkbms_online{device=\"%s\"} %d\n"
            "jsdsolar_audit_errors{device=\"%s\"} %u\n"
            "jsdsolar_audit_warnings{device=\"%s\"} %u\n"
            "jsdsolar_push_backlog_points{device=\"%s\"} %u\n"
            "jsdsolar_events_total{device=\"%s\"} %lu\n"
            "jsdsolar_scheduler_active_rule %u\n"
            "jsdsolar_daily_peak_watts{type=\"pv\"} %d\n"
            "jsdsolar_daily_peak_watts{type=\"load\"} %d\n"
            "jsdsolar_daily_peak_watts{type=\"grid_import\"} %d\n"
            "jsdsolar_daily_peak_watts{type=\"grid_export\"} %d\n"
            "jsdsolar_daily_peak_watts{type=\"bat_charge\"} %d\n"
            "jsdsolar_daily_peak_watts{type=\"bat_discharge\"} %d\n",
            host, (unsigned long)sys.uptime_s,
            host, (unsigned long)sys.free_heap,
            host, (unsigned long)sys.min_free_heap,
            host, (int)sys.rssi,
            host, sys.reset_reason,
            host, (long long)sys.last_push_epoch,
            host, (unsigned long)inv.ok_count,
            host, (unsigned long)inv.err_count,
            host, (unsigned long)bms.ok_count,
            host, (unsigned long)bms.err_count,
            host, inv.online ? 1 : 0,
            host, bms.online ? 1 : 0,
            host, (unsigned)aud_err,
            host, (unsigned)aud_warn,
            host, (unsigned)sys.push_backlog,
            host, (unsigned long)ev_seq,
            (unsigned)sys.sched_active_rule,
            (int)peaks.pv.w, (int)peaks.load.w,
            (int)peaks.imp.w, (int)peaks.exp.w,
            (int)peaks.chg.w, (int)peaks.dsg.w);

    if (inv.online) {
        appendf(buf, max_len, &p,
                "jsdsolar_state_code %u\n"
                "jsdsolar_remote_power %u\n",
                (unsigned)inv.state_code, (unsigned)rem_pwr);
        appendf(buf, max_len, &p,
                "jsdsolar_grid_voltage_volts %.1f\n"
                "jsdsolar_grid_current_amps %.2f\n"
                "jsdsolar_grid_frequency_hz %.2f\n"
                "jsdsolar_grid_power_watts %ld\n"
                "jsdsolar_load_voltage_volts %.1f\n"
                "jsdsolar_load_current_amps %.2f\n"
                "jsdsolar_load_frequency_hz %.2f\n"
                "jsdsolar_load_power_watts %ld\n"
                "jsdsolar_load_apparent_va %ld\n"
                "jsdsolar_load_percent %.1f\n"
                "jsdsolar_battery_voltage_volts %.1f\n"
                "jsdsolar_battery_current_amps %.1f\n"
                "jsdsolar_battery_soc_percent %.1f\n"
                "jsdsolar_battery_power_watts %ld\n"
                "jsdsolar_can_bms_connected %d\n"
                "jsdsolar_can_bms_voltage_volts %.1f\n"
                "jsdsolar_can_bms_current_amps %.1f\n"
                "jsdsolar_can_bms_soc_percent %.0f\n"
                "jsdsolar_can_bms_temp_celsius %.1f\n"
                "jsdsolar_pv_voltage_volts{string=\"1\"} %.1f\n"
                "jsdsolar_pv_current_amps{string=\"1\"} %.2f\n"
                "jsdsolar_pv_power_watts{string=\"1\"} %ld\n"
                "jsdsolar_pv_voltage_volts{string=\"2\"} %.1f\n"
                "jsdsolar_pv_current_amps{string=\"2\"} %.2f\n"
                "jsdsolar_pv_power_watts{string=\"2\"} %ld\n"
                "jsdsolar_temperature_celsius{sensor=\"pv\"} %.0f\n"
                "jsdsolar_temperature_celsius{sensor=\"inverter\"} %.0f\n"
                "jsdsolar_temperature_celsius{sensor=\"charger\"} %.0f\n"
                "jsdsolar_temperature_celsius{sensor=\"ambient\"} %.0f\n"
                "jsdsolar_fan_speed_percent %u\n"
                "jsdsolar_fault_code{slot=\"1\"} %u\n"
                "jsdsolar_fault_code{slot=\"2\"} %u\n"
                "jsdsolar_alarm_code{slot=\"1\"} %u\n"
                "jsdsolar_alarm_code{slot=\"2\"} %u\n"
                "jsdsolar_energy_kwh{type=\"pv_today\"} %.1f\n"
                "jsdsolar_energy_kwh{type=\"pv_total\"} %.1f\n",
                inv.grid_v, inv.grid_a, inv.grid_hz, (long)inv.grid_w,
                inv.load_v, inv.load_a, inv.load_hz, (long)inv.load_w, (long)inv.load_va, inv.load_pct,
                inv.bat_v, inv.bat_a, inv.bat_soc, (long)inv.bat_w,
                inv.can_bms_connected ? 1 : 0, inv.can_bms_v, inv.can_bms_a, inv.can_bms_soc, inv.can_bms_temp,
                inv.pv1_v, inv.pv1_a, (long)inv.pv1_w,
                inv.pv2_v, inv.pv2_a, (long)inv.pv2_w,
                inv.temp_pv, inv.temp_inv, inv.temp_chg, inv.temp_amb,
                (unsigned)inv.fan_speed_pct,
                (unsigned)inv.fault1, (unsigned)inv.fault2, (unsigned)inv.alarm1, (unsigned)inv.alarm2,
                inv.pv_today_kwh, inv.pv_total_kwh);

        if (inv.energy_supported) {
            appendf(buf, max_len, &p,
                    "jsdsolar_energy_kwh{type=\"load_today\"} %.2f\n"
                    "jsdsolar_energy_kwh{type=\"load_total\"} %.2f\n"
                    "jsdsolar_energy_kwh{type=\"grid_import_today\"} %.2f\n"
                    "jsdsolar_energy_kwh{type=\"grid_import_total\"} %.2f\n"
                    "jsdsolar_energy_kwh{type=\"grid_feedin_today\"} %.2f\n"
                    "jsdsolar_energy_kwh{type=\"grid_feedin_total\"} %.2f\n",
                    inv.load_today_kwh, inv.load_total_kwh,
                    inv.grid_import_today_kwh, inv.grid_import_total_kwh,
                    inv.grid_feedin_today_kwh, inv.grid_feedin_total_kwh);
        }
    }

    if (bms.online) {
        appendf(buf, max_len, &p,
                "jkbms_pack_voltage_volts %.3f\n"
                "jkbms_current_amps %.3f\n"
                "jkbms_power_watts %.1f\n"
                "jkbms_soc_percent %.0f\n"
                "jkbms_soh_percent %.0f\n"
                "jkbms_capacity_remaining_ah %.3f\n"
                "jkbms_capacity_nominal_ah %.3f\n"
                "jkbms_cycles_total %lu\n"
                "jkbms_cell_min_volts %.3f\n"
                "jkbms_cell_max_volts %.3f\n"
                "jkbms_cell_avg_volts %.3f\n"
                "jkbms_cell_delta_volts %.3f\n"
                "jkbms_balance_current_amps %.3f\n"
                "jkbms_balance_active %d\n"
                "jkbms_charge_mos_enabled %d\n"
                "jkbms_discharge_mos_enabled %d\n"
                "jkbms_heating_active %d\n"
                "jkbms_errors_bitmask %lu\n",
                bms.pack_v, bms.current_a, bms.power_w, bms.soc_pct, bms.soh_pct,
                bms.remain_ah, bms.nominal_ah, (unsigned long)bms.cycles,
                bms.min_cell_mv * 0.001f, bms.max_cell_mv * 0.001f,
                bms.avg_cell_mv * 0.001f, bms.delta_cell_mv * 0.001f,
                bms.balance_current_a, bms.balance_action ? 1 : 0,
                bms.chg_mos ? 1 : 0, bms.disch_mos ? 1 : 0,
                bms.heating ? 1 : 0, (unsigned long)bms.errors_mask);

        if (!isnan(bms.mosfet_temp_c))
            appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"mosfet\"} %.1f\n", bms.mosfet_temp_c);
        if (!isnan(bms.temp1_c))
            appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"t1\"} %.1f\n", bms.temp1_c);
        if (!isnan(bms.temp2_c))
            appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"t2\"} %.1f\n", bms.temp2_c);

        for (uint8_t i = 0; i < MAX_BMS_CELLS; ++i) {
            if (bms.cell_mv[i] > 0) {
                appendf(buf, max_len, &p,
                        "jkbms_cell_voltage_volts{cell=\"%u\"} %.3f\n"
                        "jkbms_cell_resistance_ohms{cell=\"%u\"} %.3f\n",
                        (unsigned)(i + 1), bms.cell_mv[i] * 0.001f,
                        (unsigned)(i + 1), bms.cell_res_mohm[i] * 0.001f);
            }
        }
    }
    return p;
}

static void append_json_str(char *buf, size_t max_len, size_t *pos, const char *s) {
    appendf(buf, max_len, pos, "\"");
    for (; s && *s; ++s) {
        if (*s == '"' || *s == '\\') appendf(buf, max_len, pos, "\\%c", *s);
        else if ((unsigned char)*s >= 32) appendf(buf, max_len, pos, "%c", *s);
    }
    appendf(buf, max_len, pos, "\"");
}

static void append_f_or_null(char *buf, size_t max_len, size_t *pos, float v, int dec) {
    if (isnan(v) || isinf(v)) appendf(buf, max_len, pos, "null");
    else appendf(buf, max_len, pos, "%.*f", dec, v);
}

size_t metrics_render_status_json(char *buf, size_t max_len) {
    if (!buf || max_len == 0) return 0;

    InverterState inv;
    InverterSettings inv_cfg;
    JkBmsState bms;
    SystemState sys;
    char host[33] = {};
    bool ble_scan = false;
    bool auth_en = false;
    uint32_t now = app_millis();

    app_state_lock();
    inv = g_inv;
    inv_cfg = g_inv_cfg;
    bms = g_bms;
    sys = g_sys;
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    ble_scan = g_ble_scanning;
    auth_en = (g_cfg.web_pass[0] != '\0');
    app_state_unlock();

    uint8_t aud_err = 0, aud_warn = 0;
    modbus_jsd_compute_audit(&inv_cfg, &inv, &bms, nullptr, 0, &aud_err, &aud_warn);
    uint16_t rem_pwr = (inv_cfg.valid && inv_cfg.supported) ? inv_cfg.raw_411a[0x4123 - 0x411A] : 0;

    uint32_t bms_pause_left = 0;
    if (bms.paused_until_ms != 0 && (int32_t)(bms.paused_until_ms - now) > 0) {
        bms_pause_left = (bms.paused_until_ms - now) / 1000U;
    }

    time_t tnow = time(nullptr);
    long long epoch_s = (sys.ntp_synced && (int64_t)tnow > 1700000000LL) ? (long long)tnow : 0LL;
    long tz_off_s = 0;
    if (epoch_s > 0) {
        struct tm lt = {}, gt = {};
        localtime_r(&tnow, &lt);
        gmtime_r(&tnow, &gt);
        int yday_diff = lt.tm_yday - gt.tm_yday;
        if (yday_diff > 1) yday_diff = -1;
        else if (yday_diff < -1) yday_diff = 1;
        tz_off_s = (long)yday_diff * 86400L + (long)(lt.tm_hour - gt.tm_hour) * 3600L +
                   (long)(lt.tm_min - gt.tm_min) * 60L + (long)(lt.tm_sec - gt.tm_sec);
    }

    DailyPeaks peaks;
    app_state_lock();
    peaks = s_peaks;
    app_state_unlock();

    size_t p = 0;
    buf[0] = '\0';

    appendf(buf, max_len, &p, "{\"version\":\"%s\",\"hostname\":", APP_VERSION);
    append_json_str(buf, max_len, &p, host);

    appendf(buf, max_len, &p,
            ",\"sys\":{\"uptime_s\":%lu,\"epoch_s\":%lld,\"tz_off_s\":%ld,\"free_heap\":%lu,\"min_free_heap\":%lu,"
            "\"wifi_ok\":%s,\"ap_active\":%s,\"ntp_ok\":%s,\"rssi\":%d,"
            "\"ip\":",
            (unsigned long)sys.uptime_s, epoch_s, tz_off_s, (unsigned long)sys.free_heap, (unsigned long)sys.min_free_heap,
            sys.wifi_connected ? "true" : "false", sys.ap_active ? "true" : "false",
            sys.ntp_synced ? "true" : "false", (int)sys.rssi);
    append_json_str(buf, max_len, &p, sys.ip);
    appendf(buf, max_len, &p, ",\"mac\":");
    append_json_str(buf, max_len, &p, sys.mac);
    appendf(buf, max_len, &p, ",\"ap_ssid\":");
    append_json_str(buf, max_len, &p, sys.ap_ssid);
    appendf(buf, max_len, &p, ",\"ota_slot\":");
    append_json_str(buf, max_len, &p, sys.ota_slot);
    appendf(buf, max_len, &p,
            ",\"ota_pending\":%s,\"auth_enabled\":%s,\"reset_reason\":%d,"
            "\"last_push_epoch\":%lld,\"last_push_status\":%d,"
            "\"push_ok\":%lu,\"push_err\":%lu,\"push_backlog\":%u,"
            "\"ev_seq\":%lu,\"sched_rule\":%u}",
            sys.ota_pending_verify ? "true" : "false", auth_en ? "true" : "false", sys.reset_reason,
            (long long)sys.last_push_epoch, sys.last_push_http_status,
            (unsigned long)sys.push_ok_count, (unsigned long)sys.push_err_count,
            (unsigned)sys.push_backlog, (unsigned long)sys.ev_seq, (unsigned)sys.sched_active_rule);

    appendf(buf, max_len, &p, ",\"inv\":{\"online\":%s,\"ok\":%lu,\"err\":%lu,\"sn\":",
            inv.online ? "true" : "false", (unsigned long)inv.ok_count, (unsigned long)inv.err_count);
    append_json_str(buf, max_len, &p, inv.sn);
    appendf(buf, max_len, &p,
            ",\"state\":%u,\"flow\":%u,\"out_prio\":%u,\"op_mode\":%u,"
            "\"fault1\":%u,\"fault2\":%u,\"alarm1\":%u,\"alarm2\":%u,"
            "\"grid_v\":%.1f,\"grid_a\":%.2f,\"grid_hz\":%.2f,\"grid_w\":%ld,"
            "\"load_v\":%.1f,\"load_a\":%.2f,\"load_hz\":%.2f,\"load_w\":%ld,\"load_va\":%ld,\"load_pct\":%.1f,"
            "\"output_v\":%.1f,\"output_a\":%.2f,\"output_hz\":%.2f,\"output_w\":%ld,\"output_pct\":%.1f,"
            "\"bat_v\":%.1f,\"bat_a\":%.1f,\"bat_soc\":%.1f,\"bat_w\":%ld,"
            "\"can_bms\":%s,\"can_v\":%.1f,\"can_a\":%.1f,\"can_soc\":%.0f,\"can_t\":%.1f,"
            "\"pv1_v\":%.1f,\"pv1_a\":%.2f,\"pv1_w\":%ld,"
            "\"pv2_v\":%.1f,\"pv2_a\":%.2f,\"pv2_w\":%ld,"
            "\"pv_today\":%.1f,\"pv_total\":%.1f,"
            "\"t_pv\":%.0f,\"t_inv\":%.0f,\"t_chg\":%.0f,\"t_amb\":%.0f,\"fan_pct\":%u,\"fan_fault\":%s,\"fan_ok\":%s,\"temps_ok\":%s,"
            "\"load_today\":%.2f,\"load_total\":%.2f,\"grid_import_today\":%.2f,\"grid_import_total\":%.2f,"
            "\"grid_feedin_today\":%.2f,\"grid_feedin_total\":%.2f,\"audit_err\":%u,\"audit_warn\":%u,\"rem_pwr\":%u}",
            (unsigned)inv.state_code, (unsigned)inv.energy_flow, (unsigned)inv.output_priority, (unsigned)inv.operating_mode,
            (unsigned)inv.fault1, (unsigned)inv.fault2, (unsigned)inv.alarm1, (unsigned)inv.alarm2,
            inv.grid_v, inv.grid_a, inv.grid_hz, (long)inv.grid_w,
            inv.load_v, inv.load_a, inv.load_hz, (long)inv.load_w, (long)inv.load_va, inv.load_pct,
            inv.output_v, inv.output_a, inv.output_hz, (long)inv.output_w, inv.output_pct,
            inv.bat_v, inv.bat_a, inv.bat_soc, (long)inv.bat_w,
            inv.can_bms_connected ? "true" : "false", inv.can_bms_v, inv.can_bms_a, inv.can_bms_soc, inv.can_bms_temp,
            inv.pv1_v, inv.pv1_a, (long)inv.pv1_w,
            inv.pv2_v, inv.pv2_a, (long)inv.pv2_w,
            inv.pv_today_kwh, inv.pv_total_kwh,
            inv.temp_pv, inv.temp_inv, inv.temp_chg, inv.temp_amb, (unsigned)inv.fan_speed_pct,
            inv.fan_fault ? "true" : "false", inv.fan_valid ? "true" : "false", inv.temps_valid ? "true" : "false",
            inv.load_today_kwh, inv.load_total_kwh, inv.grid_import_today_kwh, inv.grid_import_total_kwh,
            inv.grid_feedin_today_kwh, inv.grid_feedin_total_kwh, (unsigned)aud_err, (unsigned)aud_warn, (unsigned)rem_pwr);

    appendf(buf, max_len, &p,
            ",\"bms\":{\"online\":%s,\"connected\":%s,\"scanning\":%s,\"pause_left_s\":%lu,"
            "\"ok\":%lu,\"err\":%lu,\"proto\":%u,\"model\":",
            bms.online ? "true" : "false", bms.connected ? "true" : "false",
            ble_scan ? "true" : "false", (unsigned long)bms_pause_left,
            (unsigned long)bms.ok_count, (unsigned long)bms.err_count, (unsigned)bms.detected_proto);
    append_json_str(buf, max_len, &p, bms.model);
    appendf(buf, max_len, &p, ",\"hw\":");
    append_json_str(buf, max_len, &p, bms.hw_ver);
    appendf(buf, max_len, &p, ",\"serial\":");
    append_json_str(buf, max_len, &p, bms.serial);
    appendf(buf, max_len, &p, ",\"sw\":");
    append_json_str(buf, max_len, &p, bms.sw_ver);
    appendf(buf, max_len, &p,
            ",\"v\":%.3f,\"a\":%.3f,\"w\":%.1f,\"soc\":%.0f,\"soh\":%.0f,"
            "\"rem_ah\":%.2f,\"nom_ah\":%.2f,\"cycles\":%lu,\"runtime_s\":%lu,"
            "\"bal_a\":%.3f,\"bal_act\":%u,\"chg_mos\":%s,\"disch_mos\":%s,\"heat\":%s,\"err_mask\":%lu,"
            "\"t_mos\":",
            bms.pack_v, bms.current_a, bms.power_w, bms.soc_pct, bms.soh_pct,
            bms.remain_ah, bms.nominal_ah, (unsigned long)bms.cycles, (unsigned long)bms.runtime_s,
            bms.balance_current_a, (unsigned)bms.balance_action,
            bms.chg_mos ? "true" : "false", bms.disch_mos ? "true" : "false",
            bms.heating ? "true" : "false", (unsigned long)bms.errors_mask);
    append_f_or_null(buf, max_len, &p, bms.mosfet_temp_c, 1);
    appendf(buf, max_len, &p, ",\"t1\":");
    append_f_or_null(buf, max_len, &p, bms.temp1_c, 1);
    appendf(buf, max_len, &p, ",\"t2\":");
    append_f_or_null(buf, max_len, &p, bms.temp2_c, 1);

    appendf(buf, max_len, &p,
            ",\"cell_count\":%u,\"min_mv\":%u,\"max_mv\":%u,\"min_idx\":%u,\"max_idx\":%u,\"avg_mv\":%u,\"delta_mv\":%u,\"cells\":[",
            (unsigned)bms.cell_count, (unsigned)bms.min_cell_mv, (unsigned)bms.max_cell_mv,
            (unsigned)bms.min_cell_idx, (unsigned)bms.max_cell_idx,
            (unsigned)bms.avg_cell_mv, (unsigned)bms.delta_cell_mv);

    bool first_cell = true;
    for (uint8_t i = 0; i < MAX_BMS_CELLS; ++i) {
        if (bms.cell_mv[i] > 0) {
            if (!first_cell) appendf(buf, max_len, &p, ",");
            first_cell = false;
            appendf(buf, max_len, &p, "{\"i\":%u,\"mv\":%u,\"mohm\":%u}",
                    (unsigned)(i + 1), (unsigned)bms.cell_mv[i], (unsigned)bms.cell_res_mohm[i]);
        }
    }
    bool bcfg_stale = !bms.online || ((uint32_t)(now - bms.cfg.last_rx_ms) > 1800000U);
    uint32_t bcfg_age = bms.cfg.valid ? ((now - bms.cfg.last_rx_ms) / 1000U) : 0;
    appendf(buf, max_len, &p,
            "],\"cfg\":{\"valid\":%s,\"stale\":%s,\"age_s\":%lu,\"cells\":%u,"
            "\"uvp\":%.3f,\"uvpr\":%.3f,\"ovp\":%.3f,\"ovpr\":%.3f,\"poff\":%.3f,"
            "\"bal_start\":%.3f,\"bal_trig\":%.3f,\"rcv\":%.3f,\"rfv\":%.3f,"
            "\"max_chg_a\":%.1f,\"max_disch_a\":%.1f,\"nom_ah\":%.1f},"
            "\"diag\":{\"stage\":%u,\"err\":%u,\"rc\":%d,\"rx\":%u}},"
            "\"peaks\":{\"pv\":[%d,%lu],\"load\":[%d,%lu],\"imp\":[%d,%lu],\"exp\":[%d,%lu],\"chg\":[%d,%lu],\"dsg\":[%d,%lu]}}",
            bms.cfg.valid ? "true" : "false", bcfg_stale ? "true" : "false",
            (unsigned long)bcfg_age, (unsigned)bms.cfg.cfg_cells,
            bms.cfg.cell_uvp_mv * 0.001f, bms.cfg.cell_uvpr_mv * 0.001f,
            bms.cfg.cell_ovp_mv * 0.001f, bms.cfg.cell_ovpr_mv * 0.001f,
            bms.cfg.power_off_mv * 0.001f, bms.cfg.bal_start_mv * 0.001f,
            bms.cfg.bal_trig_mv * 0.001f, bms.cfg.rcv_mv * 0.001f,
            bms.cfg.rfv_mv * 0.001f, bms.cfg.max_chg_ma * 0.001f,
            bms.cfg.max_disch_ma * 0.001f, bms.cfg.nom_mah * 0.001f,
            (unsigned)bms.diag_stage, (unsigned)bms.diag_err, (int)bms.diag_err_rc, (unsigned)bms.frames_rx_mask,
            (int)peaks.pv.w, (unsigned long)peaks.pv.ts,
            (int)peaks.load.w, (unsigned long)peaks.load.ts,
            (int)peaks.imp.w, (unsigned long)peaks.imp.ts,
            (int)peaks.exp.w, (unsigned long)peaks.exp.ts,
            (int)peaks.chg.w, (unsigned long)peaks.chg.ts,
            (int)peaks.dsg.w, (unsigned long)peaks.dsg.ts);
    return p;
}

#define OFFLINE_RING_CAP          90
#define OFFLINE_RECORD_INTERVAL_MS 60000U
#define OFFLINE_TEMP_NA           INT8_MIN

struct OfflineSample {
    int64_t  epoch_s;
    uint8_t  flags;      // bit0=inv_online, bit1=bms_online, bit2=inv_temps_ok
    uint8_t  state_code;
    uint8_t  rem_pwr;
    uint8_t  fan_pct;
    int16_t  grid_v_x10;
    int16_t  load_v_x10;
    uint16_t grid_hz_x100;
    int16_t  grid_w;
    int16_t  load_w;
    int16_t  pv1_w;
    int16_t  pv2_w;
    uint16_t pack_mv;
    int16_t  bms_a_x10;
    int16_t  bms_w;
    uint8_t  soc_pct;
    uint8_t  aud_err;
    uint8_t  aud_warn;
    int8_t   rssi;
    uint16_t cell_min_mv;
    uint16_t cell_max_mv;
    uint16_t cell_avg_mv;
    uint16_t cell_delta_mv;
    uint16_t cell_mv[8];
    uint16_t remain_ah_x10;
    int8_t   t_inv;
    int8_t   t_chg;
    int8_t   t_mos;
    int8_t   t_bms1;
    int8_t   t_bms2;
    uint8_t  _pad;
};

static OfflineSample s_ring[OFFLINE_RING_CAP];
static size_t s_ring_head = 0;
static size_t s_ring_count = 0;
static uint32_t s_last_rec_ms = 0;

static int16_t clamp_i16(int32_t v) {
    if (v > INT16_MAX) return INT16_MAX;
    if (v < INT16_MIN) return INT16_MIN;
    return (int16_t)v;
}

static int8_t clamp_temp_i8(float t) {
    if (isnan(t) || isinf(t)) return OFFLINE_TEMP_NA;
    long r = lroundf(t);
    if (r < -120) r = -120;
    if (r > 125) r = 125;
    return (int8_t)r;
}

static void push_hist_ring(HistPoint *ring, size_t cap, size_t *head, size_t *count, const HistPoint &pt) {
    size_t idx;
    if (*count < cap) {
        idx = (*head + *count) % cap;
        (*count)++;
    } else {
        idx = *head;
        *head = (*head + 1) % cap;
    }
    ring[idx] = pt;
}

static void upd_peak(PowerPeak *pk, int32_t val, uint32_t ts) {
    int16_t c = clamp_i16(val);
    if (c > pk->w) {
        pk->w = c;
        pk->ts = ts;
    }
}

void metrics_record_event(uint8_t code, uint8_t sev, int16_t v1, int32_t v2) {
    time_t tnow = time(nullptr);
    app_state_lock();
    uint32_t ts = (g_sys.ntp_synced && (int64_t)tnow > 1700000000LL) ? (uint32_t)tnow : g_sys.uptime_s;
    uint32_t seq = ++s_ev_seq;
    size_t idx;
    if (s_ev_count < EVENT_RING_CAP) {
        idx = (s_ev_head + s_ev_count) % EVENT_RING_CAP;
        s_ev_count++;
    } else {
        idx = s_ev_head;
        s_ev_head = (s_ev_head + 1) % EVENT_RING_CAP;
    }
    s_events[idx] = { ts, seq, code, sev, v1, v2 };
    g_sys.ev_seq = seq;
    app_state_unlock();
}

bool metrics_stream_events_json(HistChunkFn emit, void *ctx) {
    if (!emit) return false;
    uint32_t seq = 0, up_s = 0;
    size_t count = 0;
    app_state_lock();
    seq = s_ev_seq;
    up_s = g_sys.uptime_s;
    count = s_ev_count;
    app_state_unlock();

    char buf[512];
    int hn = snprintf(buf, sizeof(buf), "{\"seq\":%lu,\"uptime_s\":%lu,\"events\":[",
                      (unsigned long)seq, (unsigned long)up_s);
    if (hn <= 0 || !emit(buf, (size_t)hn, ctx)) return false;

    size_t sent = 0;
    while (sent < count) {
        EventEntry batch[8];
        size_t take = count - sent;
        if (take > 8) take = 8;

        app_state_lock();
        if (sent + take > s_ev_count) {
            take = (s_ev_count > sent) ? (s_ev_count - sent) : 0;
        }
        // Emit newest first
        for (size_t k = 0; k < take; ++k) {
            size_t pos = (s_ev_head + s_ev_count - 1 - (sent + k)) % EVENT_RING_CAP;
            batch[k] = s_events[pos];
        }
        app_state_unlock();

        if (take == 0) break;
        size_t p = 0;
        for (size_t k = 0; k < take; ++k) {
            const EventEntry &ev = batch[k];
            if (sent + k > 0) buf[p++] = ',';
            int n = snprintf(buf + p, sizeof(buf) - p, "[%lu,%lu,%u,%u,%d,%ld]",
                             (unsigned long)ev.seq, (unsigned long)ev.ts,
                             (unsigned)ev.code, (unsigned)ev.sev,
                             (int)ev.v1, (long)ev.v2);
            if (n > 0) {
                size_t adv = (size_t)n;
                p = (p + adv < sizeof(buf)) ? (p + adv) : (sizeof(buf) - 1);
            }
            if (p > sizeof(buf) - 64) {
                if (!emit(buf, p, ctx)) return false;
                p = 0;
            }
        }
        if (p > 0 && !emit(buf, p, ctx)) return false;
        sent += take;
    }
    return emit("]}", 2, ctx);
}

static void events_detect_tick(const InverterState &inv, const JkBmsState &bms) {
    static bool     s_inv_seen = false;
    static bool     s_grid_ok = true;
    static uint8_t  s_grid_bad_cnt = 0;
    static uint8_t  s_grid_ok_cnt = 0;
    static uint32_t s_grid_lost_up_s = 0;
    static uint8_t  s_last_mode = 0;
    static bool     s_low_soc_armed = true;
    static bool     s_hi_delta_armed = true;
    static uint32_t s_last_fault = 0;
    static uint32_t s_last_alarm = 0;
    static bool     s_bms_seen = false;
    static bool     s_bms_was_on = false;

    // Monotonic: wall clock jumps from uptime to epoch once NTP syncs mid-outage
    uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000LL);

    if (inv.online) {
        bool g_now = (inv.grid_v >= 100.0f);
        if (!s_inv_seen) {
            s_inv_seen = true;
            s_grid_ok = g_now;
            if (!g_now) s_grid_lost_up_s = up_s;
        } else {
            if (s_grid_ok && !g_now) {
                s_grid_ok_cnt = 0;
                if (++s_grid_bad_cnt >= 2) {
                    s_grid_ok = false;
                    s_grid_bad_cnt = 0;
                    s_grid_lost_up_s = up_s;
                    metrics_record_event(EV_GRID_LOST, 1, (int16_t)lroundf(inv.grid_v * 10.0f), 0);
                }
            } else if (!s_grid_ok && g_now) {
                s_grid_bad_cnt = 0;
                if (++s_grid_ok_cnt >= 2) {
                    s_grid_ok = true;
                    s_grid_ok_cnt = 0;
                    int32_t dur = (int32_t)(up_s - s_grid_lost_up_s);
                    metrics_record_event(EV_GRID_RESTORED, 0, (int16_t)lroundf(inv.grid_v * 10.0f), dur);
                }
            } else {
                s_grid_bad_cnt = 0;
                s_grid_ok_cnt = 0;
            }
        }

        if (inv.state_code == 3 || inv.state_code == 4) {
            if (s_last_mode != 0 && s_last_mode != inv.state_code) {
                metrics_record_event(inv.state_code == 3 ? EV_MODE_BYPASS : EV_MODE_BATTERY,
                                     inv.state_code == 3 ? 0 : 1, (int16_t)inv.load_w, 0);
            }
            s_last_mode = (uint8_t)inv.state_code;
        }

        uint32_t fmask = ((uint32_t)inv.fault2 << 16) | inv.fault1;
        uint32_t amask = ((uint32_t)inv.alarm2 << 16) | inv.alarm1;
        if (fmask != 0 && fmask != s_last_fault) {
            metrics_record_event(EV_INV_FAULT, 2, (int16_t)inv.fault1, (int32_t)inv.fault2);
        }
        if (amask != 0 && amask != s_last_alarm) {
            metrics_record_event(EV_INV_ALARM, 1, (int16_t)inv.alarm1, (int32_t)inv.alarm2);
        }
        s_last_fault = fmask;
        s_last_alarm = amask;
    }

    float soc = bms.online ? bms.soc_pct : (inv.online ? inv.bat_soc : -1.0f);
    if (soc >= 0.0f) {
        if (soc <= 20.0f && s_low_soc_armed) {
            s_low_soc_armed = false;
            metrics_record_event(EV_LOW_SOC, 2, (int16_t)lroundf(soc), 0);
        } else if (soc >= 25.0f) {
            s_low_soc_armed = true;
        }
    }

    if (bms.online && bms.cell_count > 0) {
        if (bms.delta_cell_mv >= 60 && s_hi_delta_armed) {
            s_hi_delta_armed = false;
            metrics_record_event(EV_HIGH_DELTA, 1, (int16_t)bms.delta_cell_mv, (int32_t)bms.max_cell_idx);
        } else if (bms.delta_cell_mv <= 40) {
            s_hi_delta_armed = true;
        }
    }

    if (bms.online && !s_bms_seen) {
        s_bms_seen = true;
        s_bms_was_on = true;
    } else if (s_bms_seen && bms.online != s_bms_was_on) {
        s_bms_was_on = bms.online;
        metrics_record_event(bms.online ? EV_BMS_ONLINE : EV_BMS_OFFLINE, bms.online ? 0 : 1, 0, 0);
    }
}

static void scheduler_tick(void) {
    uint32_t now = app_millis();
    if (s_last_sched_ms != 0 && (uint32_t)(now - s_last_sched_ms) < 60000U) return;
    s_last_sched_ms = now;

    ScheduleConfig sc;
    AppConfig cfg;
    SystemState sys;
    InverterState inv;
    InverterSettings inv_cfg;
    JkBmsState bms;
    app_state_lock();
    sc = g_sched;
    cfg = g_cfg;
    sys = g_sys;
    inv = g_inv;
    inv_cfg = g_inv_cfg;
    bms = g_bms;
    app_state_unlock();

    uint8_t active = 0;
    time_t tnow = time(nullptr);
    struct tm lt = {};
    bool time_ok = (sys.ntp_synced && (int64_t)tnow > 1700000000LL);
    if (time_ok) localtime_r(&tnow, &lt);

    if (!sc.enabled) memset(s_sched_soc_hold, 0, sizeof(s_sched_soc_hold));

    if (sc.enabled && cfg.inv_write_enabled && cfg.web_pass[0] != '\0' &&
        time_ok && lt.tm_year >= 120 && inv.online && inv_cfg.valid && inv_cfg.supported) {
        int cur_m = lt.tm_hour * 60 + lt.tm_min;
        float soc = bms.online ? bms.soc_pct : inv.bat_soc;

        // First matching rule wins independently for each action
        int sel[SCHED_ACTIONS] = {-1, -1, -1};
        for (size_t i = 0; i < MAX_SCHED_RULES; ++i) {
            const SchedRule &r = sc.rules[i];
            int st = (int)r.start_h * 60 + (int)r.start_m;
            int en = (int)r.end_h * 60 + (int)r.end_m;
            bool in_win = r.enabled && r.action < SCHED_ACTIONS && st != en &&
                          ((st < en) ? (cur_m >= st && cur_m < en) : (cur_m >= st || cur_m < en));
            if (!in_win || sel[r.action] >= 0) {
                s_sched_soc_hold[i] = false;
                continue;
            }
            sel[r.action] = (int)i;
            if (active == 0) active = (uint8_t)(i + 1);

            // Stop SOC latch: set at max_soc, released only below max_soc - hysteresis
            int soc_lim = (int)r.max_soc - (s_sched_soc_hold[i] ? SCHED_SOC_HYST_PCT : 0);
            s_sched_soc_hold[i] = (r.max_soc >= 20 && soc >= (float)soc_lim);
        }

        static const struct { const char *key; uint16_t addr; } kActs[SCHED_ACTIONS] = {
            {"chg_prio", 0x4104}, {"ac_chg_a", 0x4105}, {"out_prio", 0x4102},
        };
        // One write per tick (Modbus queue depth is 1), round-robin so no action starves another
        for (uint8_t k = 0; k < SCHED_ACTIONS; ++k) {
            uint8_t act = (uint8_t)((s_sched_next_act + k) % SCHED_ACTIONS);
            if (sel[act] < 0) continue;
            uint16_t target = sc.rules[sel[act]].value;
            if (s_sched_soc_hold[sel[act]]) {
                if (act != 0) continue; // max_soc only gates non-source actions
                target = SCHED_CHG_SOLAR_ONLY;
            }
            if (inv_cfg.raw_4100[kActs[act].addr - 0x4100] == target) continue;
            if (s_last_sched_wr_ms[act] != 0 && (uint32_t)(now - s_last_sched_wr_ms[act]) < 120000U) continue;

            s_last_sched_wr_ms[act] = now;
            s_sched_next_act = (uint8_t)((act + 1) % SCHED_ACTIONS);
            int16_t rule_no = (int16_t)(sel[act] + 1);
            uint32_t req_id = 0;
            char err[64] = {};
            int code = modbus_jsd_enqueue_write(kActs[act].key, target, &req_id, err, sizeof(err));
            if (code == 202) {
                metrics_record_event(EV_SCHED_APPLIED, 0, rule_no, ((int32_t)act << 16) | target);
            } else {
                metrics_record_event(EV_SCHED_ERR, 1, rule_no, (int32_t)code);
            }
            break;
        }
    }

    app_state_lock();
    g_sys.sched_active_rule = active;
    app_state_unlock();
}

static void history_and_peaks_tick(void) {
    uint32_t now = app_millis();
    bool do_peak = (s_last_peak_ms == 0 || (uint32_t)(now - s_last_peak_ms) >= 5000U);
    bool do_h30  = (s_last_h30_ms == 0  || (uint32_t)(now - s_last_h30_ms)  >= 30000U);
    bool do_h24  = (s_last_h24_ms == 0  || (uint32_t)(now - s_last_h24_ms)  >= 300000U);
    if (!do_peak && !do_h30 && !do_h24) return;

    InverterState inv;
    JkBmsState bms;
    SystemState sys;
    app_state_lock();
    inv = g_inv;
    bms = g_bms;
    sys = g_sys;
    app_state_unlock();

    time_t tnow = time(nullptr);
    bool ntp_ok = (sys.ntp_synced && (int64_t)tnow > 1700000000LL);
    uint32_t ts = ntp_ok ? (uint32_t)tnow : sys.uptime_s;

    if (do_peak) {
        s_last_peak_ms = now;
        int16_t cur_yday = -1;
        if (ntp_ok) {
            struct tm lt = {};
            localtime_r(&tnow, &lt);
            if (lt.tm_year >= 120) cur_yday = (int16_t)lt.tm_yday;
        }
        int32_t pv_w = inv.online ? (inv.pv1_w + inv.pv2_w) : 0;
        int32_t load_w = inv.online ? inv.load_w : 0;
        int32_t grid_w = inv.online ? inv.grid_w : 0;
        int32_t bat_w = bms.online ? (int32_t)lroundf(bms.power_w) : (inv.online ? inv.bat_w : 0);

        app_state_lock();
        if (cur_yday >= 0 && s_peaks.yday != cur_yday) {
            memset(&s_peaks, 0, sizeof(s_peaks));
            s_peaks.yday = cur_yday;
        }
        if (inv.online || bms.online) {
            upd_peak(&s_peaks.pv, pv_w, ts);
            upd_peak(&s_peaks.load, load_w, ts);
            upd_peak(&s_peaks.imp, grid_w < 0 ? -grid_w : 0, ts);
            upd_peak(&s_peaks.exp, grid_w > 0 ? grid_w : 0, ts);
            upd_peak(&s_peaks.chg, bat_w > 0 ? bat_w : 0, ts);
            upd_peak(&s_peaks.dsg, bat_w < 0 ? -bat_w : 0, ts);
        }
        app_state_unlock();
        events_detect_tick(inv, bms);
    }

    if ((do_h30 || do_h24) && (inv.online || bms.online)) {
        HistPoint pt = {};
        pt.ts = ts;
        pt.pv_w = inv.online ? clamp_i16(inv.pv1_w + inv.pv2_w) : 0;
        pt.load_w = inv.online ? clamp_i16(inv.load_w) : 0;
        pt.grid_w = inv.online ? clamp_i16(inv.grid_w) : 0;
        pt.bat_w = bms.online ? clamp_i16((int32_t)lroundf(bms.power_w)) : (inv.online ? clamp_i16(inv.bat_w) : 0);
        float bv = bms.online ? bms.pack_v : (inv.online ? inv.bat_v : 0.0f);
        long bmv = lroundf(bv * 1000.0f);
        pt.bat_mv = (bmv > 0 && bmv <= 65535) ? (uint16_t)bmv : 0;
        pt.delta_mv = bms.online ? bms.delta_cell_mv : 0;
        if (bms.online) {
            long sc = lroundf(bms.soc_pct);
            pt.soc = (sc < 0) ? 0 : (sc > 100 ? 100 : (uint8_t)sc);
        } else if (inv.online && inv.bat_soc >= 0.0f) {
            long sc = lroundf(inv.bat_soc);
            pt.soc = (sc < 0) ? 0 : (sc > 100 ? 100 : (uint8_t)sc);
        } else {
            pt.soc = 255;
        }
        pt.t_inv = (inv.online && inv.temps_valid) ? clamp_temp_i8(inv.temp_inv) : HIST_TEMP_NA;
        pt.t_mos = bms.online ? clamp_temp_i8(bms.mosfet_temp_c) : HIST_TEMP_NA;
        pt.state = inv.online ? (uint8_t)inv.state_code : 255;

        app_state_lock();
        if (do_h30) {
            s_last_h30_ms = now;
            push_hist_ring(s_hist_30m, HIST_30M_CAP, &s_hist_30m_head, &s_hist_30m_count, pt);
        }
        if (do_h24) {
            s_last_h24_ms = now;
            push_hist_ring(s_hist_24h, HIST_24H_CAP, &s_hist_24h_head, &s_hist_24h_count, pt);
        }
        app_state_unlock();
    }
}

bool metrics_stream_history_json(const char *range, HistChunkFn emit, void *ctx) {
    if (!emit) return false;
    const char *rng = (range && range[0]) ? range : "24h";

    bool use_24h = false;
    size_t cap = HIST_30M_CAP;
    size_t total = 0, limit = HIST_30M_CAP;
    uint32_t step_s = 30;
    uint32_t up_s = 0;

    app_state_lock();
    up_s = g_sys.uptime_s;
    if (strcmp(rng, "30m") != 0 && s_hist_24h_count >= 2) {
        use_24h = true;
        cap = HIST_24H_CAP;
        total = s_hist_24h_count;
        step_s = 300;
        if (strcmp(rng, "3h") == 0) limit = 36;
        else if (strcmp(rng, "12h") == 0) limit = 144;
        else limit = HIST_24H_CAP;
    } else {
        cap = HIST_30M_CAP;
        total = s_hist_30m_count;
        step_s = 30;
        limit = HIST_30M_CAP;
    }
    app_state_unlock();

    size_t skip = (total > limit) ? (total - limit) : 0;
    size_t count = total - skip;

    char buf[512];
    int hn = snprintf(buf, sizeof(buf), "{\"range\":\"%s\",\"step_s\":%lu,\"uptime_s\":%lu,\"pts\":[",
                      rng, (unsigned long)step_s, (unsigned long)up_s);
    if (hn <= 0 || !emit(buf, (size_t)hn, ctx)) return false;

    size_t sent = 0;
    while (sent < count) {
        HistPoint batch[8];
        size_t take = count - sent;
        if (take > 8) take = 8;

        app_state_lock();
        const HistPoint *ring = use_24h ? s_hist_24h : s_hist_30m;
        size_t rhead = use_24h ? s_hist_24h_head : s_hist_30m_head;
        size_t rcnt = use_24h ? s_hist_24h_count : s_hist_30m_count;
        size_t rskip = (rcnt > limit) ? (rcnt - limit) : 0;
        if (sent + take > rcnt - rskip) {
            take = (rcnt > rskip + sent) ? (rcnt - rskip - sent) : 0;
        }
        for (size_t k = 0; k < take; ++k) {
            batch[k] = ring[(rhead + rskip + sent + k) % cap];
        }
        app_state_unlock();

        if (take == 0) break;
        size_t p = 0;
        for (size_t k = 0; k < take; ++k) {
            const HistPoint &pt = batch[k];
            if (sent + k > 0) buf[p++] = ',';
            int n = snprintf(buf + p, sizeof(buf) - p, "[%lu,%d,%d,%d,%d,%u,%u,%u,%d]",
                             (unsigned long)pt.ts, (int)pt.pv_w, (int)pt.load_w,
                             (int)pt.grid_w, (int)pt.bat_w, (unsigned)pt.bat_mv,
                             (unsigned)pt.soc, (unsigned)pt.delta_mv, (int)pt.t_inv);
            if (n > 0) {
                size_t adv = (size_t)n;
                p = (p + adv < sizeof(buf)) ? (p + adv) : (sizeof(buf) - 1);
            }
            if (p > sizeof(buf) - 64) {
                if (!emit(buf, p, ctx)) return false;
                p = 0;
            }
        }
        if (p > 0 && !emit(buf, p, ctx)) return false;
        sent += take;
    }

    return emit("]}", 2, ctx);
}

static void offline_ring_record(void) {
    time_t now_epoch = time(nullptr);
    if ((int64_t)now_epoch < 1700000000LL) {
        return; // SNTP not synced yet; avoid emitting 1970 timestamps
    }

    InverterState inv;
    InverterSettings inv_cfg;
    JkBmsState bms;
    SystemState sys;
    app_state_lock();
    inv = g_inv;
    inv_cfg = g_inv_cfg;
    bms = g_bms;
    sys = g_sys;
    app_state_unlock();

    uint8_t aud_err = 0, aud_warn = 0;
    modbus_jsd_compute_audit(&inv_cfg, &inv, &bms, nullptr, 0, &aud_err, &aud_warn);
    uint16_t rem_pwr = (inv_cfg.valid && inv_cfg.supported) ? inv_cfg.raw_411a[0x4123 - 0x411A] : 0;

    OfflineSample s = {};
    s.epoch_s = (int64_t)now_epoch;
    if (inv.online) s.flags |= 0x01;
    if (bms.online) s.flags |= 0x02;
    if (inv.temps_valid) s.flags |= 0x04;
    s.state_code = (uint8_t)inv.state_code;
    s.rem_pwr = (uint8_t)rem_pwr;
    s.fan_pct = inv.fan_speed_pct;
    s.grid_v_x10 = clamp_i16((int32_t)lroundf(inv.grid_v * 10.0f));
    s.load_v_x10 = clamp_i16((int32_t)lroundf(inv.load_v * 10.0f));
    long hz = lroundf(inv.grid_hz * 100.0f);
    s.grid_hz_x100 = (hz > 0 && hz <= 65535) ? (uint16_t)hz : 0;
    s.grid_w = clamp_i16(inv.grid_w);
    s.load_w = clamp_i16(inv.load_w);
    s.pv1_w = clamp_i16(inv.pv1_w);
    s.pv2_w = clamp_i16(inv.pv2_w);
    long pmv = lroundf(bms.pack_v * 1000.0f);
    s.pack_mv = (pmv > 0 && pmv <= 65535) ? (uint16_t)pmv : 0;
    s.bms_a_x10 = clamp_i16((int32_t)lroundf(bms.current_a * 10.0f));
    s.bms_w = clamp_i16((int32_t)lroundf(bms.power_w));
    long soc = lroundf(bms.soc_pct);
    s.soc_pct = (soc < 0) ? 0 : ((soc > 100) ? 100 : (uint8_t)soc);
    s.aud_err = aud_err;
    s.aud_warn = aud_warn;
    s.rssi = sys.rssi;
    s.cell_min_mv = bms.min_cell_mv;
    s.cell_max_mv = bms.max_cell_mv;
    s.cell_avg_mv = bms.avg_cell_mv;
    s.cell_delta_mv = bms.delta_cell_mv;
    for (size_t i = 0; i < 8; ++i) s.cell_mv[i] = bms.cell_mv[i];
    long rah = lroundf(bms.remain_ah * 10.0f);
    s.remain_ah_x10 = (rah > 0 && rah <= 65535) ? (uint16_t)rah : 0;
    s.t_inv = clamp_temp_i8(inv.temp_inv);
    s.t_chg = clamp_temp_i8(inv.temp_chg);
    s.t_mos = clamp_temp_i8(bms.mosfet_temp_c);
    s.t_bms1 = clamp_temp_i8(bms.temp1_c);
    s.t_bms2 = clamp_temp_i8(bms.temp2_c);

    size_t idx;
    if (s_ring_count < OFFLINE_RING_CAP) {
        idx = (s_ring_head + s_ring_count) % OFFLINE_RING_CAP;
        s_ring_count++;
    } else {
        idx = s_ring_head;
        s_ring_head = (s_ring_head + 1) % OFFLINE_RING_CAP;
    }
    s_ring[idx] = s;
    s_last_rec_ms = app_millis();

    app_state_lock();
    g_sys.push_backlog = (uint16_t)s_ring_count;
    app_state_unlock();
}

static size_t offline_render_batch(char *buf, size_t max_len, size_t max_samples, size_t *out_len) {
    char host[33] = {};
    app_state_lock();
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    app_state_unlock();

    size_t p = 0;
    buf[0] = '\0';
    size_t rendered = 0;
    size_t n = (s_ring_count < max_samples) ? s_ring_count : max_samples;

    for (size_t k = 0; k < n; ++k) {
        size_t prev_p = p;
        const OfflineSample &s = s_ring[(s_ring_head + k) % OFFLINE_RING_CAP];
        long long ts_ms = (long long)s.epoch_s * 1000LL;

        appendf(buf, max_len, &p,
                "jsdsolar_wifi_rssi_dbm{device=\"%s\"} %d %lld\n"
                "jsdsolar_inverter_online{device=\"%s\"} %d %lld\n"
                "jkbms_online{device=\"%s\"} %d %lld\n"
                "jsdsolar_audit_errors{device=\"%s\"} %u %lld\n"
                "jsdsolar_audit_warnings{device=\"%s\"} %u %lld\n",
                host, (int)s.rssi, ts_ms,
                host, (s.flags & 0x01) ? 1 : 0, ts_ms,
                host, (s.flags & 0x02) ? 1 : 0, ts_ms,
                host, (unsigned)s.aud_err, ts_ms,
                host, (unsigned)s.aud_warn, ts_ms);

        if (s.flags & 0x01) {
            appendf(buf, max_len, &p,
                    "jsdsolar_state_code %u %lld\n"
                    "jsdsolar_remote_power %u %lld\n"
                    "jsdsolar_grid_voltage_volts %.1f %lld\n"
                    "jsdsolar_grid_frequency_hz %.2f %lld\n"
                    "jsdsolar_grid_power_watts %d %lld\n"
                    "jsdsolar_load_voltage_volts %.1f %lld\n"
                    "jsdsolar_load_power_watts %d %lld\n"
                    "jsdsolar_pv_power_watts{string=\"1\"} %d %lld\n"
                    "jsdsolar_pv_power_watts{string=\"2\"} %d %lld\n"
                    "jsdsolar_fan_speed_percent %u %lld\n",
                    (unsigned)s.state_code, ts_ms,
                    (unsigned)s.rem_pwr, ts_ms,
                    s.grid_v_x10 * 0.1f, ts_ms,
                    s.grid_hz_x100 * 0.01f, ts_ms,
                    (int)s.grid_w, ts_ms,
                    s.load_v_x10 * 0.1f, ts_ms,
                    (int)s.load_w, ts_ms,
                    (int)s.pv1_w, ts_ms,
                    (int)s.pv2_w, ts_ms,
                    (unsigned)s.fan_pct, ts_ms);
            if (s.t_inv != OFFLINE_TEMP_NA) {
                appendf(buf, max_len, &p, "jsdsolar_temperature_celsius{sensor=\"inverter\"} %d %lld\n", (int)s.t_inv, ts_ms);
            }
            if (s.t_chg != OFFLINE_TEMP_NA) {
                appendf(buf, max_len, &p, "jsdsolar_temperature_celsius{sensor=\"charger\"} %d %lld\n", (int)s.t_chg, ts_ms);
            }
        }

        if (s.flags & 0x02) {
            appendf(buf, max_len, &p,
                    "jkbms_pack_voltage_volts %.3f %lld\n"
                    "jkbms_current_amps %.1f %lld\n"
                    "jkbms_power_watts %d %lld\n"
                    "jkbms_soc_percent %u %lld\n"
                    "jkbms_capacity_remaining_ah %.1f %lld\n"
                    "jkbms_cell_min_volts %.3f %lld\n"
                    "jkbms_cell_max_volts %.3f %lld\n"
                    "jkbms_cell_avg_volts %.3f %lld\n"
                    "jkbms_cell_delta_volts %.3f %lld\n",
                    s.pack_mv * 0.001f, ts_ms,
                    s.bms_a_x10 * 0.1f, ts_ms,
                    (int)s.bms_w, ts_ms,
                    (unsigned)s.soc_pct, ts_ms,
                    s.remain_ah_x10 * 0.1f, ts_ms,
                    s.cell_min_mv * 0.001f, ts_ms,
                    s.cell_max_mv * 0.001f, ts_ms,
                    s.cell_avg_mv * 0.001f, ts_ms,
                    s.cell_delta_mv * 0.001f, ts_ms);
            if (s.t_mos != OFFLINE_TEMP_NA) {
                appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"mosfet\"} %d %lld\n", (int)s.t_mos, ts_ms);
            }
            if (s.t_bms1 != OFFLINE_TEMP_NA) {
                appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"t1\"} %d %lld\n", (int)s.t_bms1, ts_ms);
            }
            if (s.t_bms2 != OFFLINE_TEMP_NA) {
                appendf(buf, max_len, &p, "jkbms_temperature_celsius{sensor=\"t2\"} %d %lld\n", (int)s.t_bms2, ts_ms);
            }
            for (size_t c = 0; c < 8; ++c) {
                if (s.cell_mv[c] > 0) {
                    appendf(buf, max_len, &p, "jkbms_cell_voltage_volts{cell=\"%u\"} %.3f %lld\n",
                            (unsigned)(c + 1), s.cell_mv[c] * 0.001f, ts_ms);
                }
            }
        }

        if (p >= max_len - 32 && rendered > 0) {
            p = prev_p;
            buf[p] = '\0';
            break;
        }
        rendered++;
    }

    if (out_len) *out_len = p;
    return rendered;
}

static int push_payload_http(const char *body, size_t body_len) {
    char url[192] = {};
    uint8_t method = 0;
    uint8_t auth_type = 0;
    char user[49] = {};
    char secret[97] = {};
    bool insecure = false;
    bool wifi_ok = false;

    app_state_lock();
    strncpy(url, g_cfg.push_url, sizeof(url) - 1);
    method = g_cfg.push_method;
    auth_type = g_cfg.push_auth_type;
    strncpy(user, g_cfg.push_user, sizeof(user) - 1);
    strncpy(secret, g_cfg.push_secret, sizeof(secret) - 1);
    insecure = g_cfg.push_insecure_tls;
    wifi_ok = g_sys.wifi_connected;
    app_state_unlock();

    if (!wifi_ok || url[0] == '\0' || body_len == 0) {
        return -1;
    }
    // Must outlast a full BLE connect attempt (up to 8.5s under the lock when BMS is off)
    if (!net_ble_lock(12000)) {
        return -2;
    }

    esp_http_client_config_t hcfg = {};
    hcfg.url = url;
    hcfg.method = (method == 1) ? HTTP_METHOD_PUT : HTTP_METHOD_POST;
    hcfg.timeout_ms = 10000;
    if (strncasecmp(url, "https://", 8) == 0 && !insecure) {
        hcfg.crt_bundle_attach = esp_crt_bundle_attach;
    } else if (strncasecmp(url, "https://", 8) == 0 && insecure) {
        hcfg.skip_cert_common_name_check = true;
    }

    int status = -3;
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "text/plain; version=0.0.4");

        char auth_hdr[220] = {};
        if (auth_type == PUSH_AUTH_BEARER && secret[0]) {
            snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", secret);
            esp_http_client_set_header(client, "Authorization", auth_hdr);
        } else if (auth_type == PUSH_AUTH_BASIC && (user[0] || secret[0])) {
            char creds[150] = {};
            snprintf(creds, sizeof(creds), "%s:%s", user, secret);
            unsigned char b64[210] = {};
            size_t olen = 0;
            if (mbedtls_base64_encode(b64, sizeof(b64) - 1, &olen,
                                      (const unsigned char *)creds, strlen(creds)) == 0) {
                b64[olen] = '\0';
                snprintf(auth_hdr, sizeof(auth_hdr), "Basic %s", (const char *)b64);
                esp_http_client_set_header(client, "Authorization", auth_hdr);
            }
        }

        esp_http_client_set_post_field(client, body, (int)body_len);
        esp_err_t err = esp_http_client_perform(client);
        if (err == ESP_OK) {
            status = esp_http_client_get_status_code(client);
        } else {
            ESP_LOGW(TAG, "Push failed: %s", esp_err_to_name(err));
            status = -(int)err;
        }
        esp_http_client_cleanup(client);
    }
    net_ble_unlock();
    return status;
}

int metrics_push_now(void) {
    size_t body_len = metrics_render_prometheus(s_push_buf, sizeof(s_push_buf));
    int status = push_payload_http(s_push_buf, body_len);

    app_state_lock();
    g_sys.last_push_http_status = status;
    if (status >= 200 && status < 300) {
        g_sys.push_ok_count++;
        g_sys.last_push_epoch = (int64_t)time(nullptr);
    } else {
        g_sys.push_err_count++;
    }
    app_state_unlock();
    return status;
}

static void metrics_push_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(8000));
    uint32_t last_auto_ms = 0;
    uint8_t fail_streak = 0;

    while (true) {
        // Wait up to 1s for manual test trigger notification
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (notified > 0) {
            s_test_result = metrics_push_now();
            if (s_test_done_sem) xSemaphoreGive(s_test_done_sem);
        }

        history_and_peaks_tick();
        scheduler_tick();
        if (g_ota_in_progress) continue;

        bool enabled = false;
        uint16_t interval_s = 15;
        char url[8] = {};
        app_state_lock();
        enabled = g_cfg.push_enabled;
        interval_s = g_cfg.push_interval_s;
        strncpy(url, g_cfg.push_url, sizeof(url) - 1);
        app_state_unlock();

        if (!enabled || url[0] == '\0') {
            fail_streak = 0;
            continue;
        }

        if (interval_s < 5) interval_s = 5;
        uint32_t eff_interval_s = interval_s;
        if (fail_streak == 1 && eff_interval_s < 30) eff_interval_s = 30;
        else if (fail_streak >= 2 && eff_interval_s < 60) eff_interval_s = 60;

        uint32_t now = app_millis();
        if (last_auto_ms == 0 || (uint32_t)(now - last_auto_ms) >= eff_interval_s * 1000U) {
            last_auto_ms = now;
            int st = metrics_push_now();
            if (st >= 200 && st < 300) {
                fail_streak = 0;
                if (s_ring_count > 0) {
                    // Pace backfill after live push to respect Nginx 1 r/s rate limit
                    vTaskDelay(pdMS_TO_TICKS(1500));
                    size_t blen = 0;
                    size_t cnt = offline_render_batch(s_push_buf, sizeof(s_push_buf), 4, &blen);
                    if (cnt > 0 && blen > 0) {
                        int bst = push_payload_http(s_push_buf, blen);
                        if (bst >= 200 && bst < 300) {
                            s_ring_head = (s_ring_head + cnt) % OFFLINE_RING_CAP;
                            s_ring_count -= cnt;
                            app_state_lock();
                            g_sys.push_ok_count++;
                            g_sys.push_backlog = (uint16_t)s_ring_count;
                            app_state_unlock();
                        }
                    }
                }
            } else {
                if (fail_streak < 10) fail_streak++;
                now = app_millis();
                if (s_ring_count == 0 || (uint32_t)(now - s_last_rec_ms) >= OFFLINE_RECORD_INTERVAL_MS) {
                    offline_ring_record();
                }
            }
        } else if (fail_streak > 0 && (uint32_t)(now - s_last_rec_ms) >= OFFLINE_RECORD_INTERVAL_MS) {
            // Maintain 1-minute sampling granularity even while in 60s push backoff
            offline_ring_record();
        }
    }
}

int metrics_push_trigger_test(void) {
    if (!s_push_task || !s_test_req_mutex || !s_test_done_sem) return -1;
    if (xSemaphoreTake(s_test_req_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return -2;
    xSemaphoreTake(s_test_done_sem, 0); // drain stale signal
    xTaskNotifyGive(s_push_task);
    int res = -4;
    // 12s net/BLE lock + 10s HTTP timeout + margin
    if (xSemaphoreTake(s_test_done_sem, pdMS_TO_TICKS(24000)) == pdTRUE) {
        res = s_test_result;
    }
    xSemaphoreGive(s_test_req_mutex);
    return res;
}

void metrics_push_init(void) {
    s_test_req_mutex = xSemaphoreCreateMutex();
    s_test_done_sem = xSemaphoreCreateBinary();
    xTaskCreate(metrics_push_task, "metrics_push", 8192, nullptr, 3, &s_push_task);
}
