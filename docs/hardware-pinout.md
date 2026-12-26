# Hardware Pinout & Factory Backup Guide

## Module & Board
- **Inverter:** JSDSolar J4000E (24V, 4000W)
- **Communication Board:** `U.COM.CT6K`
- **Wi-Fi Daughterboard:** `U.COM-2.CT6K.WIFI`
- **MCU Module:** `WT32-S3-WROVER` (ESP32-S3 QFN56, 4 MB Quad Flash, **0 KB PSRAM**, 41-pin non-standard footprint)

> **WARNING:** There is no 5V-to-3.3V regulator on `U.COM-2.CT6K.WIFI`. Supply strictly **3.3 V** during bench flashing.

## Flashing Header `CN7902` (6-pin, bottom-to-top)
| Pin | Signal | Module Pin | USB-UART Connection |
|---:|---|---|---|
| 1 | `GPIO0` (Boot) | Pin 23 | Short to `GND` before reset/power-up for Download Mode |
| 2 | `U0RXD` (`GPIO44`) | Pin 33 | Adapter `TX` |
| 3 | `U0TXD` (`GPIO43`) | Pin 34 | Adapter `RX` |
| 4 | `EN` (Reset) | Chip EN | Leave floating or pulse to `GND` for reset |
| 5 | `GND` | Pins 1, 41 | Adapter `GND` |
| 6 | `VCC` (+3.3V) | Pin 26 | Adapter `3.3V` |

## Inverter Connector `CN7901` (5-pin)
Verified by disassembling the factory `ESP-IDF v4.4.7` firmware (`IOT_Modbus_Task` / `IOT_UART_Init`):
| Pin | Signal | Module Pin | Role |
|---:|---|---|---|
| 1 | `GPIO39` | Pin 32 | `UART_NUM_1` **TX** (ESP32-S3 -> Inverter, 9600 8N1 TTL) |
| 2 | `GPIO38` | Pin 31 | `UART_NUM_1` **RX** (Inverter -> ESP32-S3, 9600 8N1 TTL) |
| 3 | `+3.3V` | Pin 26 | Power from inverter |
| 4 | `EN` | - | Reset / service |
| 5 | `GND` | Pins 1, 41 | Ground |

## Factory Flash Backup & Rollback
Check eFuses (ensure Secure Boot / Flash Encryption are disabled) and dump full 4 MB twice before flashing:
```bash
espefuse.py --port COM7 summary
esptool.py --chip esp32s3 --port COM7 --baud 460800 read_flash 0x0 0x400000 factory_4mb.bin
```
To restore factory firmware:
```bash
esptool.py --chip esp32s3 --port COM7 --baud 460800 write_flash --flash_mode dio --flash_size 4MB 0x0 factory_4mb.bin
```
