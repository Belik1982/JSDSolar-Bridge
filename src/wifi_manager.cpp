#include "wifi_manager.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "wifi_mgr";

static esp_netif_t *s_sta_netif = nullptr;
static esp_netif_t *s_ap_netif = nullptr;
static bool s_ap_enabled = false;
static bool s_sta_enabled = false;
static bool s_sntp_started = false;
static bool s_force_ap = false;
static uint32_t s_last_sta_ok_ms = 0;
static uint32_t s_sta_connected_since_ms = 0;
static uint32_t s_last_reconnect_ms = 0;
static int s_dns_sock = -1;
static int s_mdns_sock = -1;

// Copies the full field width: a 32-byte SSID and a 64-hex PSK have no room for a terminator
static void fill_sta_config(wifi_config_t *c, const char *ssid, const char *pass) {
    memset(c, 0, sizeof(*c));
    memcpy(c->sta.ssid, ssid, strnlen(ssid, sizeof(c->sta.ssid)));
    memcpy(c->sta.password, pass, strnlen(pass, sizeof(c->sta.password)));
    c->sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
}

static esp_err_t set_ap_config(void) {
    wifi_config_t ap_cfg = {};
    char ap_ssid[33] = {};
    char ap_pass[33] = {};
    app_state_lock();
    strncpy(ap_ssid, g_sys.ap_ssid, sizeof(ap_ssid) - 1);
    strncpy(ap_pass, g_cfg.ap_pass, sizeof(ap_pass) - 1);
    app_state_unlock();

    strncpy((char *)ap_cfg.ap.ssid, ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = strlen(ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    if (strlen(ap_pass) >= 8 && strlen(ap_pass) <= 63) {
        strncpy((char *)ap_cfg.ap.password, ap_pass, sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    } else if (ap_pass[0] == '\0') {
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    } else {
        strncpy((char *)ap_cfg.ap.password, "12345678", sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
    }
    return err;
}

static void start_ap_mode(void) {
    if (s_ap_enabled) return;

    esp_err_t err = esp_wifi_set_mode(s_sta_enabled ? WIFI_MODE_APSTA : WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_mode(AP) failed: %s", esp_err_to_name(err));
        return;
    }
    if (set_ap_config() != ESP_OK) return;
    s_ap_enabled = true;

    char ap_ssid[33] = {};
    app_state_lock();
    g_sys.ap_active = true;
    strncpy(g_sys.ap_ip, "192.168.4.1", sizeof(g_sys.ap_ip) - 1);
    strncpy(ap_ssid, g_sys.ap_ssid, sizeof(ap_ssid) - 1);
    app_state_unlock();

    ESP_LOGW(TAG, "Captive Portal AP enabled: SSID='%s' IP=192.168.4.1", ap_ssid);
}

static void stop_ap_mode(void) {
    if (!s_ap_enabled || s_force_ap || !s_sta_enabled) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_enabled = false;
    app_state_lock();
    g_sys.ap_active = false;
    app_state_unlock();
    ESP_LOGI(TAG, "Emergency AP disabled after stable STA connection");
}

static void sntp_sync_cb(struct timeval *tv) {
    (void)tv;
    app_state_lock();
    g_sys.ntp_synced = true;
    app_state_unlock();
    ESP_LOGI(TAG, "NTP time synchronized");
}

static void start_sntp_once(void) {
    if (s_sntp_started) return;
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            esp_wifi_connect();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            app_state_lock();
            g_sys.wifi_connected = false;
            g_sys.rssi = 0;
            g_sys.ip[0] = '\0';
            app_state_unlock();
            s_sta_connected_since_ms = 0;
            ESP_LOGW(TAG, "Wi-Fi STA disconnected");
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ipbuf[16] = {};
        esp_ip4addr_ntoa(&ev->ip_info.ip, ipbuf, sizeof(ipbuf));

        wifi_ap_record_t ap_info = {};
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            rssi = ap_info.rssi;
        }

        uint32_t now = app_millis();
        s_last_sta_ok_ms = now;
        s_sta_connected_since_ms = now;

        app_state_lock();
        g_sys.wifi_connected = true;
        g_sys.rssi = rssi;
        strncpy(g_sys.ip, ipbuf, sizeof(g_sys.ip) - 1);
        app_state_unlock();

        ESP_LOGI(TAG, "Wi-Fi STA connected: IP=%s RSSI=%d dBm", ipbuf, rssi);
        start_sntp_once();
    }
}

// Minimal UDP Captive Portal DNS server (answers all A queries with 192.168.4.1 when AP is active)
static void handle_dns_packet(void) {
    if (s_dns_sock < 0) return;
    uint8_t buf[256];
    struct sockaddr_in from = {};
    socklen_t fromlen = sizeof(from);
    int len = recvfrom(s_dns_sock, buf, sizeof(buf) - 16, MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
    if (len < 12) return;

    // Only respond when AP is active and query is standard request
    if (!s_ap_enabled || (buf[2] & 0x80) != 0) return;

    // Walk QNAME to find end of question
    int pos = 12;
    while (pos < len && buf[pos] != 0) {
        uint8_t l = buf[pos];
        if ((l & 0xC0) != 0) {
            pos += 2;
            break;
        }
        pos += 1 + l;
    }
    if (pos >= len) return;
    if (buf[pos] == 0) pos++;
    if (pos + 4 > len) return;

    uint16_t qtype = (uint16_t(buf[pos]) << 8) | buf[pos + 1];
    int resp_len = pos + 4;

    buf[2] = 0x81; // QR=1, RD=1
    buf[3] = 0x80; // RA=1, RCODE=0
    buf[4] = 0x00; buf[5] = 0x01; // QDCOUNT=1
    buf[6] = 0x00; buf[7] = (qtype == 1 || qtype == 255) ? 0x01 : 0x00; // ANCOUNT
    buf[8] = 0x00; buf[9] = 0x00;
    buf[10] = 0x00; buf[11] = 0x00;

    if (qtype == 1 || qtype == 255) {
        uint8_t ans[16] = {
            0xC0, 0x0C,             // Name pointer to QNAME
            0x00, 0x01,             // TYPE A
            0x00, 0x01,             // CLASS IN
            0x00, 0x00, 0x00, 0x3C, // TTL 60s
            0x00, 0x04,             // RDLENGTH 4
            192, 168, 4, 1          // 192.168.4.1
        };
        if (resp_len + (int)sizeof(ans) <= (int)sizeof(buf)) {
            memcpy(buf + resp_len, ans, sizeof(ans));
            resp_len += sizeof(ans);
        }
    }
    sendto(s_dns_sock, buf, resp_len, 0, (struct sockaddr *)&from, fromlen);
}

static bool match_mdns_hostname(const uint8_t *pkt, int len, int offset, const char *host) {
    char qname[96] = {};
    int out = 0;
    int pos = offset;
    while (pos < len) {
        uint8_t l = pkt[pos++];
        if (l == 0) break;
        if ((l & 0xC0) != 0 || pos + l > len) return false;
        if (out > 0 && out < (int)sizeof(qname) - 1) qname[out++] = '.';
        for (int i = 0; i < l && out < (int)sizeof(qname) - 1; ++i) {
            qname[out++] = (char)tolower((unsigned char)pkt[pos++]);
        }
    }
    qname[out] = '\0';

    char expected[64] = {};
    snprintf(expected, sizeof(expected), "%s.local", host);
    for (size_t i = 0; expected[i]; ++i) {
        expected[i] = (char)tolower((unsigned char)expected[i]);
    }
    return strcmp(qname, expected) == 0;
}

static void handle_mdns_packet(void) {
    if (s_mdns_sock < 0) return;
    uint8_t buf[256];
    struct sockaddr_in from = {};
    socklen_t fromlen = sizeof(from);
    int len = recvfrom(s_mdns_sock, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
    if (len < 12) return;
    if ((buf[2] & 0x80) != 0) return; // Only queries

    char host[33] = {};
    char ip_str[16] = {};
    bool connected = false;
    app_state_lock();
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    strncpy(ip_str, g_sys.ip, sizeof(ip_str) - 1);
    connected = g_sys.wifi_connected;
    app_state_unlock();
    if (!connected || !host[0] || !ip_str[0]) return;

    int pos = 12;
    if (!match_mdns_hostname(buf, len, pos, host)) return;
    while (pos < len && buf[pos] != 0) {
        uint8_t l = buf[pos];
        if ((l & 0xC0) != 0) { pos += 2; break; }
        pos += 1 + l;
    }
    if (pos < len && buf[pos] == 0) pos++;
    if (pos + 4 > len) return;
    uint16_t qtype = (uint16_t(buf[pos]) << 8) | buf[pos + 1];
    if (qtype != 1 && qtype != 255) return;

    struct in_addr addr = {};
    if (inet_aton(ip_str, &addr) == 0) return;

    uint8_t resp[128] = {};
    resp[2] = 0x84; // QR=1, AA=1
    resp[7] = 0x01; // ANCOUNT=1
    int rp = 12;
    size_t hlen = strlen(host);
    if (rp + 1 + (int)hlen + 1 + 5 + 1 + 10 + 4 >= (int)sizeof(resp)) return;
    resp[rp++] = (uint8_t)hlen;
    for (size_t i = 0; i < hlen; ++i) resp[rp++] = (uint8_t)tolower((unsigned char)host[i]);
    resp[rp++] = 5;
    memcpy(resp + rp, "local", 5); rp += 5;
    resp[rp++] = 0;
    resp[rp++] = 0x00; resp[rp++] = 0x01; // TYPE A
    resp[rp++] = 0x80; resp[rp++] = 0x01; // Cache flush + IN
    resp[rp++] = 0x00; resp[rp++] = 0x00; resp[rp++] = 0x00; resp[rp++] = 0x78; // TTL 120s
    resp[rp++] = 0x00; resp[rp++] = 0x04;
    memcpy(resp + rp, &addr.s_addr, 4); rp += 4;

    struct sockaddr_in mcast = {};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(5353);
    mcast.sin_addr.s_addr = inet_addr("224.0.0.251");
    sendto(s_mdns_sock, resp, rp, 0, (struct sockaddr *)&mcast, sizeof(mcast));
}

static void init_udp_services(void) {
    s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_sock >= 0) {
        int yes = 1;
        setsockopt(s_dns_sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in sa = {};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s_dns_sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            close(s_dns_sock);
            s_dns_sock = -1;
        }
    }

    s_mdns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_mdns_sock >= 0) {
        int yes = 1;
        setsockopt(s_mdns_sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in sa = {};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(5353);
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s_mdns_sock, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            struct ip_mreq mreq = {};
            mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);
            setsockopt(s_mdns_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
        } else {
            close(s_mdns_sock);
            s_mdns_sock = -1;
        }
    }
}

static void wifi_monitor_task(void *arg) {
    (void)arg;
    init_udp_services();
    uint32_t last_rssi_ms = 0;

    while (true) {
        handle_dns_packet();
        handle_mdns_packet();

        uint32_t now = app_millis();
        if (s_sta_enabled) {
            bool connected = false;
            app_state_lock();
            connected = g_sys.wifi_connected;
            app_state_unlock();

            if (!connected) {
                if (now - s_last_reconnect_ms >= 15000) {
                    s_last_reconnect_ms = now;
                    esp_wifi_connect();
                }
                if (!s_ap_enabled && (now - s_last_sta_ok_ms >= 60000)) {
                    ESP_LOGW(TAG, "STA disconnected >60s, raising emergency AP+STA");
                    start_ap_mode();
                }
            } else {
                s_last_sta_ok_ms = now;
                if (s_ap_enabled && !s_force_ap && s_sta_connected_since_ms != 0 &&
                    (now - s_sta_connected_since_ms >= 30000)) {
                    stop_ap_mode();
                }
                if (now - last_rssi_ms >= 10000) {
                    last_rssi_ms = now;
                    wifi_ap_record_t ap_info = {};
                    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                        app_state_lock();
                        g_sys.rssi = ap_info.rssi;
                        app_state_unlock();
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void wifi_manager_init(bool force_recovery_ap) {
    s_force_ap = force_recovery_ap;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr));

    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    app_state_lock();
    snprintf(g_sys.mac, sizeof(g_sys.mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(g_sys.ap_ssid, sizeof(g_sys.ap_ssid), "%s-%02X%02X", APP_NAME, mac[4], mac[5]);
    char ssid[33] = {};
    char pass[65] = {};
    char host[33] = {};
    strncpy(ssid, g_cfg.wifi_ssid, sizeof(ssid) - 1);
    strncpy(pass, g_cfg.wifi_pass, sizeof(pass) - 1);
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    app_state_unlock();

    if (host[0]) {
        esp_netif_set_hostname(s_sta_netif, host);
    }

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    bool want_ap = (ssid[0] == '\0') || force_recovery_ap;
    s_sta_enabled = (ssid[0] != '\0');
    s_last_sta_ok_ms = app_millis();
    if (s_sta_enabled) {
        wifi_config_t sta_cfg;
        fill_sta_config(&sta_cfg, ssid, pass);
        ESP_ERROR_CHECK(esp_wifi_set_mode(want_ap ? WIFI_MODE_APSTA : WIFI_MODE_STA));
        esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        if (err != ESP_OK) {
            // Bad saved credentials must not abort() into a boot loop
            ESP_LOGE(TAG, "Saved Wi-Fi config rejected (%s), falling back to AP", esp_err_to_name(err));
            s_sta_enabled = false;
            s_force_ap = true;
            want_ap = true;
        }
    }
    if (!s_sta_enabled) ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (want_ap) {
        start_ap_mode();
    } else {
        ESP_LOGI(TAG, "Starting Wi-Fi STA for SSID='%s'", ssid);
    }

    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    xTaskCreate(wifi_monitor_task, "wifi_mon", 3584, nullptr, 4, nullptr);
}

void wifi_manager_reconfigure(void) {
    char ssid[33] = {};
    char pass[65] = {};
    char host[33] = {};
    app_state_lock();
    strncpy(ssid, g_cfg.wifi_ssid, sizeof(ssid) - 1);
    strncpy(pass, g_cfg.wifi_pass, sizeof(pass) - 1);
    strncpy(host, g_cfg.hostname, sizeof(host) - 1);
    app_state_unlock();

    if (host[0] && s_sta_netif) {
        esp_netif_set_hostname(s_sta_netif, host);
    }

    esp_wifi_disconnect();
    if (ssid[0] == '\0') {
        s_sta_enabled = false;
        s_force_ap = true;
        start_ap_mode();
        return;
    }

    s_force_ap = false;
    s_sta_enabled = true;
    s_last_sta_ok_ms = app_millis();
    wifi_config_t sta_cfg;
    fill_sta_config(&sta_cfg, ssid, pass);
    esp_wifi_set_mode(s_ap_enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 5; ++i) {
        err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        if (err != ESP_ERR_WIFI_STATE) break; // still finishing the previous connect attempt
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi config rejected (%s), raising AP", esp_err_to_name(err));
        s_sta_enabled = false;
        s_force_ap = true;
        start_ap_mode();
        return;
    }
    esp_wifi_connect();
}

void wifi_manager_apply_ap_config(void) {
    if (!s_ap_enabled) return;
    if (set_ap_config() == ESP_OK) {
        esp_wifi_deauth_sta(0); // drop all clients so they rejoin with the new password
        ESP_LOGI(TAG, "AP configuration updated");
    }
}

void wifi_manager_force_ap(void) {
    s_force_ap = true;
    start_ap_mode();
}

size_t wifi_manager_scan(WifiScanItem *out_items, size_t max_items) {
    if (!out_items || max_items == 0) return 0;

    wifi_mode_t prev_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&prev_mode);
    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }

    wifi_scan_config_t sc = {};
    sc.show_hidden = false;
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        if (prev_mode == WIFI_MODE_AP) esp_wifi_set_mode(WIFI_MODE_AP);
        return 0;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > max_items) ap_num = (uint16_t)max_items;

    wifi_ap_record_t recs[MAX_WIFI_SCAN_ITEMS] = {};
    if (ap_num > MAX_WIFI_SCAN_ITEMS) ap_num = MAX_WIFI_SCAN_ITEMS;
    if (ap_num > 0) {
        esp_wifi_scan_get_ap_records(&ap_num, recs);
    }

    for (uint16_t i = 0; i < ap_num; ++i) {
        memset(&out_items[i], 0, sizeof(out_items[i]));
        strncpy(out_items[i].ssid, (const char *)recs[i].ssid, sizeof(out_items[i].ssid) - 1);
        out_items[i].rssi = recs[i].rssi;
        out_items[i].authmode = (uint8_t)recs[i].authmode;
    }

    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_AP);
    }
    return ap_num;
}
