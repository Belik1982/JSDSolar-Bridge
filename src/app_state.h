#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define APP_VERSION "1.5.6"
#define APP_NAME    "JSDSolar-Bridge"

#define MAX_BMS_CELLS       24
#define MAX_BLE_SCAN_ITEMS  16
#define MAX_WIFI_SCAN_ITEMS 16
#define MAX_SCHED_RULES     4

enum BmsProtoMode : uint8_t {
    BMS_PROTO_AUTO     = 0,
    BMS_PROTO_JK02_32S = 1,
    BMS_PROTO_JK02_24S = 2,
};

enum BmsPollMode : uint8_t {
    BMS_MODE_CONTINUOUS = 0,
    BMS_MODE_PERIODIC   = 1,
};

enum PushAuthType : uint8_t {
    PUSH_AUTH_NONE   = 0,
    PUSH_AUTH_BEARER = 1,
    PUSH_AUTH_BASIC  = 2,
};

struct AppConfig {
    // Wi-Fi & Identity
    char wifi_ssid[33];
    char wifi_pass[65];
    char hostname[33];
    char ap_pass[33];

    // Inverter Modbus RTU (UART1 GPIO39 TX / GPIO38 RX)
    uint8_t  modbus_slave_id;
    uint32_t modbus_baud;
    uint32_t modbus_poll_ms;
    bool     modbus_wifi_icon;
    bool     modbus_time_sync;

    // JK BMS BLE
    bool     bms_enabled;
    char     bms_mac[18];
    uint8_t  bms_addr_type; // 0 = public, 1 = random
    uint8_t  bms_proto;     // BmsProtoMode
    uint8_t  bms_mode;      // BmsPollMode
    uint16_t bms_poll_s;

    // Remote Prometheus / VictoriaMetrics Push
    bool     push_enabled;
    char     push_url[192];
    uint8_t  push_method;   // 0 = POST, 1 = PUT
    uint8_t  push_auth_type;
    char     push_user[49];
    char     push_secret[97];
    uint16_t push_interval_s;
    bool     push_insecure_tls;

    // Local Web UI / OTA Auth (empty web_pass = open access)
    char     web_user[33];
    char     web_pass[65];
    bool     inv_write_enabled;
    char     tz_posix[49];
};

struct InverterState {
    bool     online;
    uint32_t last_ok_ms;
    uint32_t ok_count;
    uint32_t err_count;

    char     sn[24];
    uint32_t device_type;
    uint32_t protocol_ver;
    uint32_t power_sw_ver;
    uint32_t ctrl_sw_ver;

    uint16_t state_code;
    uint16_t energy_flow;
    uint16_t output_priority;
    uint16_t operating_mode;
    uint16_t fault1;
    uint16_t fault2;
    uint16_t alarm1;
    uint16_t alarm2;

    float grid_v;
    float grid_a;
    float grid_hz;
    int32_t grid_w;

    float load_v;
    float load_a;
    float load_hz;
    int32_t load_w;
    int32_t load_va;
    float load_pct;

    float output_v;
    float output_a;
    float output_hz;
    int32_t output_w;
    float output_pct;

    float bat_v;
    float bat_a;
    float bat_soc;
    int32_t bat_w;

    bool  can_bms_connected;
    float can_bms_v;
    float can_bms_a;
    float can_bms_soc;
    float can_bms_temp;
    float can_bms_cv;
    float can_bms_rated_ah;
    float can_bms_cur_ah;
    uint16_t can_bms_fault;
    uint16_t can_bms_alarm;

    float pv1_v;
    float pv1_a;
    int32_t pv1_w;
    float pv2_v;
    float pv2_a;
    int32_t pv2_w;
    float pv_today_kwh;
    float pv_total_kwh;

    float temp_pv;
    float temp_inv;
    float temp_chg;
    float temp_amb;
    float temp_disch;
    uint16_t fan_speed_pct;
    bool  fan_fault;
    bool  fan_valid;
    bool  temps_valid;

    bool  energy_supported;
    float grid_feedin_today_kwh;
    float grid_feedin_total_kwh;
    float grid_import_today_kwh;
    float grid_import_total_kwh;
    float load_today_kwh;
    float load_total_kwh;
    float pv_all_today_kwh;
    float pv_all_total_kwh;
};

enum InvWriteResultState : uint8_t {
    INV_WR_IDLE = 0,
    INV_WR_PENDING = 1,
    INV_WR_OK = 2,
    INV_WR_NOOP = 3,
    INV_WR_MISMATCH = 4,
    INV_WR_REJECTED = 5,
    INV_WR_FAILED = 6,
};

struct InvWriteStatus {
    uint32_t req_id;
    uint8_t  state; // InvWriteResultState
    uint16_t addr;
    uint16_t old_raw;
    uint16_t req_raw;
    uint16_t readback_raw;
    uint8_t  side_effects;
    char     key[20];
    char     err[64];
};

struct InvAuditEntry {
    uint32_t uptime_s;
    uint16_t addr;
    uint16_t old_raw;
    uint16_t new_raw;
    uint16_t readback_raw;
    uint8_t  state;
    char     key[20];
};

struct InverterSettings {
    bool     valid;
    bool     supported;
    uint32_t last_read_ms;
    uint16_t raw_4100[26];   // 0x4100..0x4119
    uint16_t raw_411a[25];   // 0x411A..0x4132
    bool     has_4142;
    uint16_t max_disch_curr; // 0x4142
    uint16_t ext_val[25];    // 0x4134..0x414C (25 regs)
    uint8_t  ext_exc[25];    // 0=ok, 0xFF=io/timeout, else Modbus exception code
    bool     has_func_sw;
    uint16_t raw_0350[8];    // 0x0350..0x0357 (WF_FunctionSwitch, read-only)
    InvWriteStatus last_write;
    InvAuditEntry  audit[8];
    uint8_t  audit_count;
    uint8_t  audit_head;
    bool     snap_saved;
};

struct InvAuditIssue {
    char     key[20];
    char     code[20];
    uint8_t  sev; // 1=WARN, 2=ERR
    int32_t  val;
    int32_t  lim;
};

struct JkBmsSettings {
    bool     valid;
    uint32_t last_rx_ms;
    uint16_t cell_uvp_mv;    // off 10
    uint16_t cell_uvpr_mv;   // off 14
    uint16_t cell_ovp_mv;    // off 18
    uint16_t cell_ovpr_mv;   // off 22
    uint16_t bal_trig_mv;    // off 26
    uint16_t soc100_mv;      // off 30
    uint16_t soc0_mv;        // off 34
    uint16_t rcv_mv;         // off 38
    uint16_t rfv_mv;         // off 42
    uint16_t power_off_mv;   // off 46
    uint32_t max_chg_ma;     // off 50 (COCP)
    uint32_t max_disch_ma;   // off 62 (DOCP)
    uint32_t max_bal_ma;     // off 78
    uint8_t  cfg_cells;      // off 114
    uint32_t nom_mah;        // off 130
    uint16_t bal_start_mv;   // off 138
    bool     chg_sw;         // off 118
    bool     dsg_sw;         // off 122
    bool     bal_sw;         // off 126
};

struct JkBmsState {
    bool     connected;
    bool     online;
    uint32_t paused_until_ms;
    uint32_t last_ok_ms;
    uint32_t ok_count;
    uint32_t err_count;

    uint8_t  detected_proto; // 0=unknown, 1=JK02_32S, 2=JK02_24S
    char     model[20];
    char     hw_ver[12];
    char     sw_ver[12];
    char     serial[16];

    uint8_t  cell_count;
    uint16_t cell_mv[MAX_BMS_CELLS];
    uint16_t cell_res_mohm[MAX_BMS_CELLS];
    uint16_t min_cell_mv;
    uint16_t max_cell_mv;
    uint8_t  min_cell_idx;
    uint8_t  max_cell_idx;
    uint16_t avg_cell_mv;
    uint16_t delta_cell_mv;

    float    pack_v;
    float    current_a;
    float    power_w;
    float    mosfet_temp_c;
    float    temp1_c;
    float    temp2_c;

    float    soc_pct;
    float    soh_pct;
    float    remain_ah;
    float    nominal_ah;
    uint32_t cycles;
    float    cycle_cap_ah;

    float    balance_current_a;
    uint8_t  balance_action; // 0=off, 1=charging, 2=discharging
    bool     chg_mos;
    bool     disch_mos;
    bool     heating;
    uint32_t errors_mask;
    uint32_t runtime_s;
    uint8_t  diag_stage;     // 0=idle, 1=synced, 2=connect, 3=svc, 4=chr, 5=cccd, 6=devinfo, 7=telemetry, 8=ready
    uint8_t  diag_err;       // 0=none, 1..11 diagnostic error codes
    int16_t  diag_err_rc;
    uint8_t  frames_rx_mask; // bit0=0x03 devinfo, bit1=0x02 cellinfo, bit2=0x01 settings
    JkBmsSettings cfg;
};

struct SystemState {
    uint32_t uptime_s;
    uint32_t free_heap;
    uint32_t min_free_heap;
    bool     wifi_connected;
    bool     ap_active;
    bool     ntp_synced;
    int8_t   rssi;
    char     ip[16];
    char     ap_ip[16];
    char     mac[18];
    char     ap_ssid[33];
    int      reset_reason;
    char     ota_slot[16];
    bool     ota_pending_verify;
    bool     web_server_up;
    int64_t  last_push_epoch;
    int      last_push_http_status;
    uint32_t push_ok_count;
    uint32_t push_err_count;
    uint16_t push_backlog;
    uint32_t ev_seq;
    uint8_t  sched_active_rule;
};

struct SchedRule {
    uint8_t enabled; // 0/1
    uint8_t start_h; // 0..23
    uint8_t start_m; // 0..59
    uint8_t end_h;   // 0..23
    uint8_t end_m;   // 0..59
    uint8_t action;  // 0=chg_prio(0x4104), 1=ac_chg_a(0x4105), 2=out_prio(0x4102)
    uint8_t value;   // target raw value
    uint8_t max_soc; // 0=ignore, 20..100=stop SOC: action 0 falls back to Solar Only, others are not applied
};

struct ScheduleConfig {
    bool      enabled;
    SchedRule rules[MAX_SCHED_RULES];
};

struct BleScanItem {
    char    mac[18];
    uint8_t addr_type;
    int8_t  rssi;
    char    name[32];
    bool    is_jk;
};

struct WifiScanItem {
    char    ssid[33];
    int8_t  rssi;
    uint8_t authmode;
};

extern AppConfig        g_cfg;
extern InverterState    g_inv;
extern InverterSettings g_inv_cfg;
extern JkBmsState       g_bms;
extern SystemState   g_sys;
extern ScheduleConfig g_sched;
extern BleScanItem   g_ble_scan[MAX_BLE_SCAN_ITEMS];
extern size_t        g_ble_scan_count;
extern bool          g_ble_scanning;
extern volatile bool g_ota_in_progress;

void app_state_init(void);
void app_state_lock(void);
void app_state_unlock(void);

bool net_ble_lock(uint32_t timeout_ms);
void net_ble_unlock(void);
uint32_t app_millis(void);
