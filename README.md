# JSDSolar-Bridge

[![Release](https://img.shields.io/badge/release-v1.6.0-blue)](https://github.com/Belik1982/JSDSolar-Bridge/releases/tag/v1.6.0)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](#license)
[![Platform: ESP32-S3](https://img.shields.io/badge/platform-ESP32--S3-red)](docs/hardware-pinout.md)
[![Framework: ESP-IDF / PlatformIO](https://img.shields.io/badge/framework-ESP--IDF%20%2F%20PlatformIO-orange)](platformio.ini)

**English** | [Русский](README.ru.md)

Open-source, fully local firmware for the internal Wi-Fi daughterboard (`U.COM-2.CT6K.WIFI`, module `WT32-S3-WROVER`) of the **JSDSolar J4000E** and compatible 3KU-series hybrid inverters.

It replaces the factory firmware, reads the inverter over Modbus RTU and a **JK BMS** over Bluetooth LE, and serves everything through an embedded web UI, a JSON API and Prometheus metrics. No cloud account is required.

**Documentation:** [Hardware pinout and backup](docs/hardware-pinout.md) · [Modbus register map](docs/registers-map.md) · [Grafana and Remote Push](docs/grafana-setup.md)

> [!WARNING]
> This is unofficial firmware for equipment connected to mains voltage and a high-current battery. Disconnect all power sources before opening the inverter, and back up the factory flash before writing anything. You use this project at your own risk.

## Contents

- [Features](#features)
- [Hardware & Wiring](#hardware--wiring)
- [Quick Start](#quick-start)
- [First-Run Setup](#first-run-setup)
- [Configuration & Security](#configuration--security)
- [HTTP API Endpoints](#http-api-endpoints)
- [Monitoring](#monitoring)
- [OTA Updates & Partition Layout](#ota-updates--partition-layout)
- [Project Structure](#project-structure)
- [Troubleshooting & FAQ](#troubleshooting--faq)
- [Credits](#credits)
- [License](#license)

## Features

### Inverter (Modbus RTU)

- Grid, load, output, battery, PV1/PV2, temperature, fan, fault and alarm telemetry
- Energy counters for PV, load, grid import and grid feed-in, where supported by the inverter
- Inverter settings viewer, plus an audit that uses the JK BMS limits
- Optional settings editor, locked by default, with register read-back and a log of the last 8 writes
- Scheduler with up to 4 time-based rules for charge priority, AC charge current or output priority, each with an optional SOC limit

### JK BMS (Bluetooth LE)

- BLE scanner with click-to-select device picker
- Auto-detection of `JK02_32S` and `JK02_24S` protocols
- Up to 24 cell voltages and resistances, min/max/average/delta, SOC, SOH, current, temperatures, cycles, balancing and MOSFET state
- **Continuous** or **Periodic** polling
- **Release BLE** pause, so the phone app can connect to the BMS

### Web UI / PWA

- Responsive single-page UI embedded in the firmware, usable without internet access
- Web app manifest, icons and a service worker that caches images
- History, event log and live device logs

### Metrics

- Local Prometheus endpoint: `GET /metrics`
- Remote Push over HTTP/HTTPS using `POST` or `PUT`, with no auth, Bearer or Basic auth
- Works with VictoriaMetrics and Prometheus Pushgateway

### OTA, security and recovery

- Two OTA slots with a delayed health check and automatic rollback
- Optional password for the web UI, API and OTA
- Safe mode after repeated crashes
- Password recovery by rapid power cycling
- Core dump stored in flash and downloadable over HTTP

## Hardware & Wiring

| Item | Value |
|---|---|
| Inverter | JSDSolar J4000E (24 V, 4000 W) |
| Communication board | `U.COM.CT6K` |
| Wi-Fi daughterboard | `U.COM-2.CT6K.WIFI` |
| Module | `WT32-S3-WROVER` (ESP32-S3, 4 MB flash, no PSRAM) |
| PlatformIO environment | `wt32_s3_wrover` |
| PlatformIO board profile | `esp32-s3-devkitc-1` |

> [!CAUTION]
> The daughterboard has **no 5 V to 3.3 V regulator**. Power it with **3.3 V only** during bench flashing.

### Flashing header `CN7902` (6-pin, bottom to top)

| Pin | Signal | USB-UART adapter |
|---:|---|---|
| 1 | `GPIO0` (Boot) | Short to `GND` before reset or power-up to enter Download Mode |
| 2 | `U0RXD` (`GPIO44`) | `TX` |
| 3 | `U0TXD` (`GPIO43`) | `RX` |
| 4 | `EN` (Reset) | Leave floating, or pulse to `GND` to reset |
| 5 | `GND` | `GND` |
| 6 | `VCC` | `3.3V` |

### Inverter connector `CN7901` (5-pin)

| Pin | Signal | Role |
|---:|---|---|
| 1 | `GPIO39` | `UART_NUM_1` TX, ESP32-S3 to inverter |
| 2 | `GPIO38` | `UART_NUM_1` RX, inverter to ESP32-S3 |
| 3 | `+3.3V` | Power from the inverter |
| 4 | `EN` | Reset / service |
| 5 | `GND` | Ground |

Default link settings are `9600 8N1`, slave ID `1`. See [docs/hardware-pinout.md](docs/hardware-pinout.md) for module pin numbers and backup details, and [docs/registers-map.md](docs/registers-map.md) for the telemetry registers.

## Quick Start

In the commands below, replace `<PORT>` with your serial port, for example `COM7` or `/dev/ttyUSB0`.

### 1. Back up the factory firmware

Put the module into Download Mode, check the eFuses and read the full flash twice:

```bash
espefuse.py --port <PORT> summary
esptool.py --chip esp32s3 --port <PORT> --baud 460800 read_flash 0x0 0x400000 factory_4mb.bin
esptool.py --chip esp32s3 --port <PORT> --baud 460800 read_flash 0x0 0x400000 factory_4mb_2.bin
```

Continue only if Secure Boot and Flash Encryption are disabled and both dumps are identical. Keep the backup private, as it may contain credentials.

### 2a. Flash a prebuilt release

Download these files from the [v1.6.0 release](https://github.com/Belik1982/JSDSolar-Bridge/releases/tag/v1.6.0):

| File | Offset |
|---|---|
| `bootloader.bin` | `0x0` |
| `partitions.bin` | `0x8000` |
| `ota_data_initial.bin` | `0x19000` |
| `firmware.bin` | `0x20000` |

For a first installation over the factory firmware, erase the flash **after verifying the backup**:

```bash
esptool.py --chip esp32s3 --port <PORT> erase_flash
```

Then write the images. Re-enter Download Mode first if needed.

```bash
esptool.py --chip esp32s3 --port <PORT> --baud 460800 write_flash \
  --flash_mode dio --flash_size 4MB \
  0x0 bootloader.bin \
  0x8000 partitions.bin \
  0x19000 ota_data_initial.bin \
  0x20000 firmware.bin
```

In Windows Command Prompt, put the command on one line without the `\` characters.

Finally, disconnect `GPIO0` from `GND` and reset the module.

### 2b. Or build from source

You need Git, [PlatformIO Core](https://docs.platformio.org/en/latest/core/index.html) and Python 3.9 or newer.

```bash
git clone https://github.com/Belik1982/JSDSolar-Bridge.git
cd JSDSolar-Bridge
pio run
pio run -t upload --upload-port <PORT>
```

Build output is placed in `.pio/build/wt32_s3_wrover/`.

`scripts/build_webui.py` runs automatically before the build. It compresses `web/index.html` and embeds it with the icons and images into `src/web_ui_gz.h`. To run it manually:

```bash
python scripts/build_webui.py
```

### Restore the factory firmware

```bash
esptool.py --chip esp32s3 --port <PORT> --baud 460800 write_flash \
  --flash_mode dio --flash_size 4MB 0x0 factory_4mb.bin
```

## First-Run Setup

1. Connect to the Wi-Fi network **`JSDSolar-Bridge-XXXX`**. The default password is **`12345678`**.
2. If the captive portal does not open automatically, go to **`http://192.168.4.1`**.
3. Scan for Wi-Fi networks, select your router and enter its password.
4. Run the BLE scan and select your JK BMS. Make sure the phone app is disconnected from it.
5. Save the settings. The device reconnects using the new Wi-Fi configuration.
6. Find the device IP address in your router's client list. The default hostname is `jsdsolar`.
7. Under **Settings → Web UI & OTA Security**, set a password. Change the default AP password as well.
8. Check the time zone, especially if you plan to use the scheduler.

## Configuration & Security

Settings are stored in NVS and survive normal OTA updates.

### Main defaults

| Setting | Default | Accepted values |
|---|---|---|
| Hostname | `jsdsolar` | 1–32 letters, digits or hyphens; no hyphen at either end |
| AP password | `12345678` | Empty or 8–63 characters |
| Modbus slave ID | `1` | 1–247 |
| Modbus baud rate | `9600` | 9600, 19200, 38400, 115200 |
| Modbus polling | 5000 ms | 1000–60000 ms |
| Inverter Wi-Fi icon update | On | On / Off |
| Inverter clock sync | Off | On / Off |
| BMS protocol | Auto | Auto, `JK02_32S`, `JK02_24S` |
| BMS mode | Continuous | Continuous / Periodic |
| BMS polling interval | 15 s | 5–3600 s |
| Remote Push | Off | On / Off |
| Push interval | 15 s | 5–3600 s |
| Web username | `admin` | Up to 32 characters |
| Web password | Empty (open access) | Up to 64 characters |
| Inverter settings editor | Off | On / Off |
| Time zone | `EET-2EEST,M3.5.0/3,M10.5.0/4` | POSIX TZ string |

### Access control

- With no web password, the UI, API and OTA are open to anyone who can reach the device.
- With a password, protected endpoints accept a session cookie or HTTP Basic Auth.
- Sessions expire after 7 days of inactivity. Up to 4 can be active at once.
- Five failed form logins block the login endpoint for 15 seconds.
- `GET /api/config` reports whether secrets are set but does not return their values.

> [!IMPORTANT]
> The web server uses plain HTTP, and **`/metrics` is not password-protected**. Keep the device on a trusted network or behind a VPN. Do not forward its port to the internet.

### Inverter write protection

Editing inverter settings through the API requires **both**:

1. A web password
2. Inverter editing enabled in Settings

The write endpoint also requires an `Origin` or `Referer` header matching the device. Incorrect battery voltage, current or priority settings can damage equipment or interrupt power, so check every value against your inverter and battery documentation.

Two auxiliary writes have separate switches:

| Register | Purpose | Default |
|---|---|---|
| `0x4143` | Wi-Fi status icon on the inverter display | On |
| `0x4134` (6 registers) | Inverter clock synchronization | Off |

For no auxiliary writes at all, turn off the Wi-Fi icon option too.

### Forgotten web password

Power-cycle the module **5 times in a row**, letting the firmware start each time but cutting power before **15 seconds** of uptime. On the fifth start, the firmware:

- clears the web password
- disables inverter settings editing

Wi-Fi, BMS and other settings are kept. Set a new password immediately. This works only for power loss, not for the reset button or a software reboot.

### Safe mode

After 3 recorded crash or watchdog resets, the firmware starts without Modbus, BLE and Remote Push, leaving Wi-Fi and the web server available for recovery. The counter clears on power-on or after 180 seconds of uptime.

## HTTP API Endpoints

The server listens on port `80`. **Auth** means authentication is required when a web password is set.

### Telemetry and diagnostics

| Method | Endpoint | Auth | Description |
|---|---|:---:|---|
| `GET` | `/metrics` | No | Prometheus metrics |
| `GET` | `/api/status` | Yes | Current status in JSON |
| `GET` | `/api/history` | Yes | History; optional `range` parameter, default `24h` |
| `GET` | `/api/events` | Yes | Event log |
| `GET` | `/api/logs` | Yes | Device logs as plain text |
| `GET` | `/api/coredump` | Yes | Download the core dump; `404` if none exists |

### Session and configuration

| Method | Endpoint | Auth | Description |
|---|---|:---:|---|
| `POST` | `/api/login` | No | Log in with JSON fields `user` and `pass` |
| `POST` | `/api/logout` | No | End the current session |
| `GET` | `/api/config` | Yes | Read configuration without secret values |
| `POST` | `/api/config` | Yes | Update configuration |
| `GET` | `/api/wifi/scan` | Yes | Scan for Wi-Fi networks |
| `POST` | `/api/push/test` | Yes | Send a test push |

### Inverter and scheduler

| Method | Endpoint | Auth | Description |
|---|---|:---:|---|
| `GET` | `/api/inverter/settings` | Yes | Settings, last write, write log and audit results |
| `POST` | `/api/inverter/settings` | Yes | Queue a write using `key` and `raw`; write protection applies |
| `POST` | `/api/inverter/settings/refresh` | Yes | Request a settings refresh |
| `GET` | `/api/schedule` | Yes | Read scheduler rules |
| `POST` | `/api/schedule` | Yes | Save scheduler rules |

### JK BMS

| Method | Endpoint | Auth | Description |
|---|---|:---:|---|
| `POST` | `/api/ble/scan` | Yes | Start a BLE scan |
| `GET` | `/api/ble/scan` | Yes | Read scan status and results |
| `POST` | `/api/ble/pause` | Yes | Release BLE for `seconds`; default 300, maximum 86400 |

### OTA and system

| Method | Endpoint | Auth | Description |
|---|---|:---:|---|
| `POST` | `/api/ota` | Yes | Upload raw `firmware.bin` data |
| `POST` | `/api/ota/confirm` | Yes | Confirm the running image |
| `POST` | `/api/ota/rollback` | Yes | Roll back to the previous image, if possible |
| `POST` | `/api/reboot` | Yes | Reboot |
| `POST` | `/api/factory_reset` | Yes | Erase this firmware's saved settings and reboot |

<details>
<summary>Web UI and captive portal routes</summary>

| Method | Endpoint | Description |
|---|---|---|
| `GET` | `/` | Web UI |
| `GET` | `/manifest.json`, `/sw.js` | PWA manifest and service worker |
| `GET` | `/icon-192.png`, `/icon-512.png`, `/favicon.svg` | Icons |
| `GET` | `/favicon.ico` | Returns `204 No Content` |
| `GET` | `/img/solar.webp`, `/img/grid.webp`, `/img/inverter.webp`, `/img/house.webp`, `/img/battery.webp` | UI images |
| `GET` | `/generate_204`, `/hotspot-detect.html`, `/ncsi.txt`, `/fwlink` | Redirects to `http://192.168.4.1/` |

</details>

`POST` requests to `/api/login`, `/api/config`, `/api/schedule`, `/api/ble/pause` and `/api/inverter/settings` require `Content-Type: application/json`. If a `POST` request includes an `Origin` header, it must match the device.

### Examples

```bash
# Read status; curl prompts for the password
curl -u admin http://<DEVICE_IP>/api/status

# Release the BMS connection for 10 minutes
curl -u admin -H "Content-Type: application/json" \
  -d '{"seconds":600}' http://<DEVICE_IP>/api/ble/pause
```

## Monitoring

### Local Prometheus scrape

```yaml
scrape_configs:
  - job_name: 'jsdsolar'
    scrape_interval: 15s
    static_configs:
      - targets: ['<DEVICE_IP>:80']
```

### Remote Push

Use Remote Push when your monitoring server cannot reach the home network. For VictoriaMetrics, set the following in **Settings → Remote Metrics Push**:

| Setting | Example |
|---|---|
| Endpoint URL | `https://your-domain/api/v1/import/prometheus` |
| Method | `POST` |
| Auth | `Bearer` or `Basic` |
| Interval | `15` seconds |

Prometheus Pushgateway is also supported. Leave the insecure TLS option off unless you are testing on a trusted network.

### Grafana

1. Add a Prometheus data source pointing to Prometheus or VictoriaMetrics.
2. Import [docs/grafana-dashboard-jsdsolar.json](docs/grafana-dashboard-jsdsolar.json).

Useful queries:

```promql
# Total PV power
jsdsolar_pv_power_watts{string="1"} + jsdsolar_pv_power_watts{string="2"}

# Cell voltage imbalance
jkbms_cell_delta_volts

# Connection state
jsdsolar_inverter_online
jkbms_online
```

See the [Grafana and Remote Push guide](docs/grafana-setup.md) for the Docker example and more metrics.

## OTA Updates & Partition Layout

Upload **only `firmware.bin`** through the web UI, or use curl:

```bash
curl -u admin --data-binary @firmware.bin http://<DEVICE_IP>/api/ota
```

The endpoint expects the raw file, not a multipart form.

After the reboot, the new image is confirmed automatically when all of these conditions are met:

- uptime is at least 45 seconds
- the web server is running
- Wi-Fi is connected, or the AP is active if no Wi-Fi network is configured
- the minimum free heap is above 25,000 bytes

If the image is still unconfirmed after 300 seconds, the firmware rolls back. **Keep your router running during an update**, since a missing Wi-Fi connection can trigger a rollback.

### Flash layout (4 MB)

| Partition | Type / subtype | Offset | Size | Purpose |
|---|---|---:|---:|---|
| `nvs` | `data` / `nvs` | `0x009000` | 64 KiB | Settings |
| `otadata` | `data` / `ota` | `0x019000` | 8 KiB | Active OTA slot data |
| `phy_init` | `data` / `phy` | `0x01B000` | 4 KiB | PHY data |
| `ota_0` | `app` / `ota_0` | `0x020000` | 1920 KiB | Firmware slot 0 |
| `ota_1` | `app` / `ota_1` | `0x200000` | 1920 KiB | Firmware slot 1 |
| `coredump` | `data` / `coredump` | `0x3E0000` | 128 KiB | Crash dump |

Source: [partitions.csv](partitions.csv).

## Project Structure

This is an overview of the main files, not a complete listing.

```text
JSDSolar-Bridge/
├── docs/
│   ├── grafana-dashboard-jsdsolar.json
│   ├── grafana-setup.md
│   ├── hardware-pinout.md
│   └── registers-map.md
├── scripts/
│   └── build_webui.py       # Embeds web assets into the firmware
├── src/
│   ├── main.cpp             # Startup, safe mode, OTA health check
│   ├── app_state.h          # Shared state and configuration types
│   ├── config_store.*       # NVS settings and password recovery
│   ├── web_server.*         # Web UI, API, authentication and OTA
│   ├── wifi_manager.*       # Wi-Fi management
│   ├── modbus_jsd.*         # Inverter communication
│   ├── jkbms_ble.*          # JK BMS communication
│   ├── metrics.*            # Metrics, history, events and push
│   ├── log_buffer.*         # In-memory logs
│   └── web_ui_gz.h          # Generated web assets
├── web/
│   ├── index.html
│   ├── img/                 # UI images
│   ├── favicon.svg
│   ├── icon-192.png
│   └── icon-512.png
├── partitions.csv
├── platformio.ini
├── README.md
└── README.ru.md
```

## Troubleshooting & FAQ

<details>
<summary><strong>The module does not enter Download Mode</strong></summary>

Connect `GPIO0` to `GND` before reset or power-up. Check that TX and RX are crossed, the grounds are connected and the supply is 3.3 V.

</details>

<details>
<summary><strong>The captive portal does not open</strong></summary>

Stay connected to `JSDSolar-Bridge-XXXX` and open `http://192.168.4.1` manually. Use `http://`, not `https://`. Turning off mobile data may help on a phone.

</details>

<details>
<summary><strong>The inverter is offline</strong></summary>

Check the `CN7901` connection and confirm slave ID `1` and `9600` baud. Look for errors in the web UI logs. If the device is in safe mode, Modbus is disabled.

</details>

<details>
<summary><strong>The JK BMS is missing or does not connect</strong></summary>

Disconnect the phone app, move the BMS within range and scan again. If the protocol is not detected, try selecting `JK02_32S` or `JK02_24S` manually.

</details>

<details>
<summary><strong>How do I use the JK phone app alongside the bridge?</strong></summary>

Press **Release BLE** before opening the app. The bridge pauses its connection for the selected period.

</details>

<details>
<summary><strong>OTA returned to the previous version</strong></summary>

The new image did not pass its health check within 300 seconds. Check Wi-Fi availability and the logs, then try again.

</details>

<details>
<summary><strong>OTA reports that the current slot is pending verification</strong></summary>

Wait for the running image to pass its health check. If it works correctly, you can also confirm it with `POST /api/ota/confirm`.

</details>

<details>
<summary><strong>I cannot save inverter settings</strong></summary>

Set a web password and enable inverter editing in Settings. API clients must also send a matching `Origin` or `Referer` header.

</details>

<details>
<summary><strong>The browser does not offer to install the PWA</strong></summary>

Browsers generally require HTTPS for service workers, while the device serves plain HTTP. The web UI still works in a normal browser tab.

</details>

<details>
<summary><strong>How do I erase all settings over serial?</strong></summary>

Put the module into Download Mode and erase the NVS partition of this firmware:

```bash
esptool.py --chip esp32s3 --port <PORT> erase_region 0x9000 0x10000
```

This removes all saved settings. Do not use it while the factory firmware is installed.

</details>

When opening an [issue](https://github.com/Belik1982/JSDSolar-Bridge/issues), include the firmware version, inverter model, BMS model and relevant logs. Remove Wi-Fi names, MAC addresses, serial numbers and other private data. Do not publish core dumps or flash backups, as they may contain credentials.

## Credits

- Inverter register reference: [GamesterUnknown/ESPHome_JSDSolar_inverter](https://github.com/GamesterUnknown/ESPHome_JSDSolar_inverter)
- JK BMS BLE protocol reference: [syssi/esphome-jk-bms](https://github.com/syssi/esphome-jk-bms)

## License

Released under the **MIT** license.

This is an independent project. Product names and trademarks belong to their respective owners.
