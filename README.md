# JSDSolar-Bridge

Open-source, fully local, zero-cloud firmware for the internal Wi-Fi daughterboard (`U.COM-2.CT6K.WIFI` / `WT32-S3-WROVER`) inside **JSDSolar J4000E** and compatible 3KU-series hybrid inverters, with simultaneous **JK BMS BLE** cell-level monitoring, offline Web UI, anti-brick OTA, and Prometheus/Grafana metrics (local pull + remote push).

## Key Features
- **Zero Cloud & Zero Hardcoded Secrets:** Initial Wi-Fi setup via Captive Portal (`JSDSolar-Bridge-XXXX` -> `192.168.4.1`), all configuration stored in NVS.
- **Inverter Telemetry (Modbus RTU):** Uses `UART_NUM_1` (`TX=GPIO39`, `RX=GPIO38`, `9600 8N1`, Slave ID `1`) verified against the factory firmware. Writes disabled by default (only optional safe Wi-Fi icon `0x4143` and NTP time sync `0x4134`).
- **JK BMS Cell-Level Telemetry (NimBLE):** Built-in BLE scanner and click-to-select MAC picker in the Web UI. Auto-detects `JK02_32S` and `JK02_24S` frames (`0xFFE0`/`0xFFE1`), supports **Continuous** or **Periodic** polling and a **Release BLE** pause button so the mobile app can still connect.
- **Offline Responsive Web UI:** Gzipped vanilla SPA embedded directly into firmware `.rodata` (atomic OTA updates, works without internet).
- **Prometheus & Grafana Ready:**
  - Local scrape endpoint: `GET /metrics` (`text/plain; version=0.0.4`) + `GET /api/status` (JSON)
  - Remote Push for NAT/cloud deployments: HTTP/HTTPS `POST`/`PUT` to VictoriaMetrics (`/api/v1/import/prometheus`) or Prometheus Pushgateway, with Bearer/Basic auth.
- **Anti-Brick OTA & Diagnostics:** Dual 1.9 MB OTA slots with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`, delayed health-check verification, RTC boot-loop recovery AP, live ring-buffer logs in Web UI, and flash coredump download.

## Quick Start
1. **Back up the factory 4 MB Flash first** — see [Hardware Pinout & Backup Guide](docs/hardware-pinout.md).
2. Build & flash with PlatformIO:
   ```bash
   pio run
   pio run -t upload
   ```
3. Connect to the `JSDSolar-Bridge-XXXX` Wi-Fi AP (default password `12345678`), open `http://192.168.4.1`, configure your router Wi-Fi and select your JK BMS from the BLE scan list.
4. *(Recommended)* Set a Web UI & OTA password under **Settings -> Web UI & OTA Security** once connected to your home network.
5. Set up Grafana metrics collection — see [Grafana & Remote Push Guide](docs/grafana-setup.md).

## Credits
- Inverter Modbus register map reference: [GamesterUnknown/ESPHome_JSDSolar_inverter](https://github.com/GamesterUnknown/ESPHome_JSDSolar_inverter) (`INV-Modbus地址表3KU（外发）V1.20.xlsx`)
- JK BMS BLE JK02 protocol reference: [syssi/esphome-jk-bms](https://github.com/syssi/esphome-jk-bms)

## License
MIT
