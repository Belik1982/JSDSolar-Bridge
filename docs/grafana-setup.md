# Grafana & Prometheus Setup

## Option 1: Local Scrape (Prometheus on LAN / VPN)
Add a scrape job to `prometheus.yml`:
```yaml
scrape_configs:
  - job_name: 'jsdsolar'
    scrape_interval: 15s
    static_configs:
      - targets: ['<DEVICE_IP>:80']
```

## Option 2: Remote Push (Prometheus / Grafana on Cloud Server Behind NAT)
If Prometheus + Grafana run in Docker on a cloud VPS (e.g., Oracle Cloud) without inbound access to your home LAN, run **VictoriaMetrics** (single lightweight container) alongside Grafana as a Prometheus-compatible remote receiver, or use Prometheus Pushgateway.

### Recommended: VictoriaMetrics Receiver (Docker)
```yaml
services:
  victoriametrics:
    image: victoriametrics/victoria-metrics:latest
    container_name: victoriametrics
    restart: unless-stopped
    ports:
      - "127.0.0.1:8428:8428"
    volumes:
      - vm_data:/victoria-metrics-data
```
Expose `https://your-domain/api/v1/import/prometheus` via reverse proxy (Caddy/Nginx) with Bearer or Basic Auth, then configure in **JSDSolar-Bridge -> Settings -> Remote Metrics Push**:
- **Endpoint URL:** `https://your-domain/api/v1/import/prometheus`
- **Method:** `POST`
- **Auth:** `Bearer` or `Basic`
- **Interval:** `15` seconds

In Grafana, add a **Prometheus** datasource pointing to `http://victoriametrics:8428` — all PromQL queries work identically.

### Key Metrics for Alerts & Dashboards
- `jsdsolar_inverter_online`, `jkbms_online`, `jsdsolar_last_push_timestamp_seconds`
- `jsdsolar_pv_power_watts{string="1"} + jsdsolar_pv_power_watts{string="2"}`
- `jsdsolar_load_power_watts`, `jsdsolar_grid_power_watts`, `jsdsolar_battery_power_watts`
- `jkbms_pack_voltage_volts`, `jkbms_current_amps`, `jkbms_soc_percent`
- `jkbms_cell_delta_volts`, `jkbms_cell_min_volts`, `jkbms_cell_max_volts`
- `jkbms_cell_voltage_volts{cell=~".*"}`
- `jsdsolar_heap_min_free_bytes`
