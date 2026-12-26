# Inverter Modbus RTU Register Map (Used Subset)

Parameters verified from factory firmware disassembly and `INV-Modbus地址表3KU（外发）V1.20.xlsx`:
- **Protocol:** Modbus RTU (`0x03` Read Holding Registers, `0x10` Write Multiple Registers)
- **Port:** `UART_NUM_1`, `TX=GPIO39`, `RX=GPIO38`, `9600 bps`, `8N1`, Slave ID `1`

## Read Blocks (FC `0x03`)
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

## Whitelisted Safe Writes (FC `0x10`)
All arbitrary writes are blocked in firmware. Only these two non-destructive registers can be enabled in Settings:
- `0x4143` (1 reg): Wi-Fi status icon on inverter LCD (`1=AP`, `2=Disconnected`, `4=Online`)
- `0x4134` (6 regs): Inverter RTC sync (`[sec, min, hour, day, month, year-2000]`)
