# Inverter Modbus RTU Register Map (Used Subset)

Parameters verified from factory firmware disassembly and `INV-Modbus地址表3KU（外发）V1.20.xlsx`:
- **Protocol:** Modbus RTU (`0x03` Read Holding Registers, `0x10` Write Multiple Registers)
- **Port:** `UART_NUM_1`, `TX=GPIO39`, `RX=GPIO38`, `9600 bps`, `8N1`, Slave ID `1` (baud and ID are configurable)

The source of truth is `src/modbus_jsd.cpp`.

## Read Blocks (FC `0x03`)
"Fast" is the configured poll period (`modbus_poll_ms`, default `5s`).

| Start Hex | Count | Poll Rate | Key Registers |
|---|---|---|---|
| `0x0000` | 10 | Startup | Inverter Serial Number (20 ASCII bytes) |
| `0x0010` | 12 | Startup | Protocol, Power SW, Control SW versions |
| `0x003C` | 2 | Startup | Device Type |
| `0x0040` | 30 | Fast (`5s`) | State (`0x0042`), Energy Flow (`0x0044`), Faults (`0x0046-0x0047`), Alarms (`0x0048-0x0049`), Grid V/A/Hz/W (`0x0050-0x0053`), Load V/A/Hz/W/VA/% (`0x0058-0x005D`) |
| `0x0080` | 30 | Fast (`5s`) | Battery V/A/SOC/W (`0x0080-0x0085`), CAN BMS telemetry (`0x0088-0x0092`), PV1 (`0x0096-0x0098`), PV2 (`0x0099-0x009B`), PV Energy (`0x009C-0x009D`) |
| `0x0210` | 17 | Fast (`5s`) | Output Priority (`0x0210`), Operating Mode (`0x0211`), Output V/Hz/A/W/% (`0x0218-0x0220`) |
| `0x0320` | 2 | Fast (`5s`) | Fan Speed (`0x0320`), Fan Fault (`0x0321`) |
| `0x0330` | 6 | Fast (`5s`) | `WF_NTC` Temperatures PV/Inv/Chg/Chg2/Amb/Disch (`0x0330-0x0335`, `×1 °C`, read separately due to gap `0x0322-0x032F`) |
| `0x01B7` | 16 | Slow (`60s`) | Grid Feed-in & Grid Import energy counters (`kWh * 0.01`) |
| `0x0221` | 8 | Slow (`60s`) | Load Output energy counters (`kWh * 0.01`) |
| `0x0267` | 8 | Slow (`60s`) | PV All-Time energy counters (`kWh * 0.01`) |
| `0x4100` | 26 | Startup, on refresh, every `5 min`, before and after each user write | `WF_UserSet` part 1 (`0x4100-0x4119`) |
| `0x411A` | 25 | Same as `0x4100` | `WF_UserSet` part 2 (`0x411A-0x4132`) |
| `0x4123` | 1 | Fast (`5s`) | Remote power state |
| `0x4134`..`0x414C` | 25 × 1 | Startup, on refresh | Extended settings, probed one register at a time: RTC (`0x4134-0x4139`), Max discharge current (`0x4142`), Fan 100% shutdown (`0x4148`), Dual-output SOC (`0x414B`) |
| `0x0350` | 8 | Startup, on refresh | `WF_FunctionSwitch` (`0x0350-0x0357`, read-only) |

Optional blocks (`0x0010`, `0x003C`, `0x0210`, `0x0320`, `0x0330`, energy counters, `WF_UserSet`) are no longer polled
once the inverter answers with exception `1` or `2`, until the configuration is saved again or the bridge reboots.

## Whitelisted Writes (FC `0x10`)
Writes to any other register are blocked in firmware.

### Service registers
| Hex | Count | Setting | Default | Purpose |
|---|---|---|---|---|
| `0x4143` | 1 | `modbus_wifi_icon` | **Enabled** | Wi-Fi status icon on inverter LCD (`1=AP`, `2=Disconnected`, `4=Online`); written on change and every `60s` |
| `0x4134` | 6 | `modbus_time_sync` | Disabled | Inverter RTC sync (`[sec, min, hour, day, month, year-2000]`); written once per boot after NTP sync |

### User settings (`kInvWriteWhitelist`)
Disabled by default. Requires a Web UI password **and** the "inverter editing" option (`inv_write_enabled`).
Used by `POST /api/inverter/settings` and by the scheduler (`0x4102`, `0x4104`, `0x4105` only).

Limits: one write per `2s`, 20 per hour, 50 per 24 hours. Each write is preceded by a fresh read and verified by readback.
Before the first write, the original `0x4100-0x4132` values are stored once in NVS (`inv_snap`) and kept across reboots.

Voltages are raw `×0.1 V` for a 24 V battery; both bounds are doubled for 48 V.
Additional cross-checks (mutual order of thresholds, fresh JK BMS limits) are applied in `validate_inv_write()`.

| Hex | Key | Allowed raw values |
|---|---|---|
| `0x4102` | `out_prio` | `0..3` |
| `0x4103` | `op_mode` | `0..2` |
| `0x4104` | `chg_prio` | `0`=PV+Grid, `1`=Solar Only, `2`=Grid First, `3`=Solar First |
| `0x4105` | `ac_chg_a` | `10..100` A |
| `0x4106` | `max_chg_idx` | `2..10` (`×10 A`) |
| `0x4108` | `bat_low_v` | `206..250` |
| `0x4109` | `bat_shut_v` | `200..240` |
| `0x410A` | `bat_bulk_v` | `250..280` |
| `0x410B` | `bat_float_v` | `240..280` |
| `0x410C` | `bat_to_ac_v` | `200..250` |
| `0x410D` | `bat_to_dc_v` | `230..280` |
| `0x410E` | `grid_low_v` | `90..154` V, or `170..200` V when `op_mode=1` |
| `0x410F` | `grid_high_v` | `264..280` V, or `264` V when `op_mode=1` |
| `0x4118` | `dual_cut_v` | `220..280` |
| `0x4119` | `dual_dur` | `5..890` min, `0xFFF1`=OFF, `0xFFF2`=FUL |
| `0x4120` | `bms_shut_soc` | `5..50` % |
| `0x4121` | `bms_to_bat_soc` | `10..100` %, `0xFFF1`=OFF |
| `0x4122` | `bms_to_ac_soc` | `10..90` %, `0xFFF1`=OFF |
| `0x4123` | `rem_pwr` | `1..2` |
| `0x4125` | `backlight_auto` | `0..1` |
| `0x4127` | `ovht_rst` | `0..1` |
| `0x4128` | `ovld_rst` | `0..1` |
| `0x4129` | `ovld_byp` | `0..1` |
| `0x412A` | `eco_mode` | `0..1` |
| `0x412B` | `auto_freq` | `0..1` |
| `0x412C` | `soft_start` | `0..1` |
| `0x412D` | `bat_open_warn` | `0..1` |
| `0x4130` | `buzzer_mute` | `0..1` |
| `0x4131` | `menu_def` | `0..1` |
| `0x4132` | `warn_in_chg` | `0..1` |
