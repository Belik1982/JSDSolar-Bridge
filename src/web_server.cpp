#include "web_server.h"
#include "app_state.h"
#include "config_store.h"
#include "jkbms_ble.h"
#include "log_buffer.h"
#include "metrics.h"
#include "modbus_jsd.h"
#include "web_ui_gz.h"
#include "wifi_manager.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_core_dump.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "web_srv";
static httpd_handle_t s_srv = nullptr;
// Note: esp_http_server runs URI handlers sequentially in its single server task.
static char s_http_buf[12288];

static void delayed_reboot_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void schedule_reboot(void) {
    if (xTaskCreate(delayed_reboot_task, "reboot", 2048, nullptr, 5, nullptr) != pdPASS) {
        esp_restart();
    }
}

static bool ct_streq(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    uint8_t diff = (la != lb) ? 1 : 0;
    size_t n = (la < lb) ? la : lb;
    for (size_t i = 0; i < n; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static constexpr size_t   MAX_WEB_SESSIONS = 4;
static constexpr uint32_t SESSION_TTL_MS   = 604800000U; // 7 days

struct WebSession {
    char token[33];
    uint32_t last_seen_ms;
    bool active;
};

static WebSession s_sessions[MAX_WEB_SESSIONS] = {};
static uint8_t s_login_fails = 0;
static uint32_t s_login_lock_until_ms = 0;

static void clear_all_sessions(void) {
    memset(s_sessions, 0, sizeof(s_sessions));
}

static void create_session(char out_tok[33]) {
    uint8_t rnd[16] = {};
    esp_fill_random(rnd, sizeof(rnd));
    for (size_t i = 0; i < 16; ++i) {
        snprintf(out_tok + i * 2, 3, "%02x", (unsigned)rnd[i]);
    }
    out_tok[32] = '\0';

    uint32_t now = app_millis();
    size_t slot = 0;
    uint32_t oldest_age = 0;
    for (size_t i = 0; i < MAX_WEB_SESSIONS; ++i) {
        if (!s_sessions[i].active || (uint32_t)(now - s_sessions[i].last_seen_ms) >= SESSION_TTL_MS) {
            slot = i;
            break;
        }
        uint32_t age = (uint32_t)(now - s_sessions[i].last_seen_ms);
        if (age >= oldest_age) {
            oldest_age = age;
            slot = i;
        }
    }
    memcpy(s_sessions[slot].token, out_tok, 33);
    s_sessions[slot].last_seen_ms = now;
    s_sessions[slot].active = true;
}

static bool extract_cookie_sid(httpd_req_t *req, char out_sid[33]) {
    char cbuf[320] = {};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cbuf, sizeof(cbuf)) != ESP_OK) return false;
    const char *p = cbuf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') ++p;
        if (strncmp(p, "jsd_sid=", 8) == 0) {
            p += 8;
            size_t len = 0;
            while (p[len] && p[len] != ';' && p[len] != ' ' && p[len] != '\t' && len < 32) {
                out_sid[len] = p[len];
                ++len;
            }
            if (len == 32 && (p[len] == '\0' || p[len] == ';' || p[len] == ' ' || p[len] == '\t')) {
                out_sid[32] = '\0';
                return true;
            }
        }
        while (*p && *p != ';') ++p;
    }
    return false;
}

static bool validate_session_cookie(httpd_req_t *req) {
    char sid[33] = {};
    if (!extract_cookie_sid(req, sid)) return false;
    uint32_t now = app_millis();
    bool ok = false;
    for (size_t i = 0; i < MAX_WEB_SESSIONS; ++i) {
        if (!s_sessions[i].active) continue;
        if ((uint32_t)(now - s_sessions[i].last_seen_ms) >= SESSION_TTL_MS) {
            memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
            continue;
        }
        if (ct_streq(sid, s_sessions[i].token)) {
            s_sessions[i].last_seen_ms = now;
            ok = true;
        }
    }
    return ok;
}

static void revoke_current_session(httpd_req_t *req) {
    char sid[33] = {};
    if (!extract_cookie_sid(req, sid)) return;
    for (size_t i = 0; i < MAX_WEB_SESSIONS; ++i) {
        if (s_sessions[i].active && ct_streq(sid, s_sessions[i].token)) {
            memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
        }
    }
}

// Note: hdr_buf must stay alive until httpd_resp_send / send_json finishes.
static void set_session_cookie_hdr(httpd_req_t *req, char hdr_buf[112], const char *tok) {
    if (tok && tok[0]) {
        snprintf(hdr_buf, 112, "jsd_sid=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=604800", tok);
    } else {
        snprintf(hdr_buf, 112, "jsd_sid=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
    }
    httpd_resp_set_hdr(req, "Set-Cookie", hdr_buf);
}

static void set_sec_hdrs(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
}

static void set_api_hdrs(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    set_sec_hdrs(req);
}

// Failed-attempt counter and lockout shared by /api/login and Basic Auth
static bool login_locked(void) {
    return s_login_lock_until_ms != 0 && (int32_t)(s_login_lock_until_ms - app_millis()) > 0;
}

static void login_failed(void) {
    if (++s_login_fails >= 5) {
        s_login_lock_until_ms = app_millis() + 15000U;
        s_login_fails = 0;
    }
}

static bool check_auth(httpd_req_t *req) {
    char user[33] = {};
    char pass[65] = {};
    app_state_lock();
    strncpy(user, g_cfg.web_user, sizeof(user) - 1);
    strncpy(pass, g_cfg.web_pass, sizeof(pass) - 1);
    app_state_unlock();

    if (pass[0] == '\0') return true;
    if (validate_session_cookie(req)) return true;

    char hdr[180] = {};
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncasecmp(hdr, "Basic ", 6) == 0) {
        if (login_locked()) {
            httpd_resp_set_status(req, "429 Too Many Requests");
            httpd_resp_set_type(req, "application/json; charset=utf-8");
            set_api_hdrs(req);
            httpd_resp_send(req, "{\"ok\":false,\"err\":\"rate_limited\"}", HTTPD_RESP_USE_STRLEN);
            return false;
        }
        unsigned char dec[140] = {};
        size_t olen = 0;
        if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &olen,
                                  (const unsigned char *)(hdr + 6), strlen(hdr + 6)) == 0) {
            dec[olen] = '\0';
            char expected[104] = {};
            snprintf(expected, sizeof(expected), "%s:%s", user, pass);
            if (ct_streq((const char *)dec, expected)) {
                // Counter is not reset here: a polling client must not mask a parallel brute force
                return true;
            }
        }
        login_failed();
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    set_api_hdrs(req);
    httpd_resp_send(req, "{\"ok\":false,\"auth_required\":true}", HTTPD_RESP_USE_STRLEN);
    return false;
}

static bool host_matches_url_hdr(const char *hdr_val, const char *host) {
    const char *p = strstr(hdr_val, "://");
    p = p ? (p + 3) : hdr_val;
    size_t hlen = strlen(host);
    return hlen > 0 && strncasecmp(p, host, hlen) == 0 && (p[hlen] == '\0' || p[hlen] == '/');
}

// Host must be our own STA/AP address or <hostname>[.local]; blocks DNS rebinding
static bool host_is_device(const char *host) {
    char h[64] = {};
    char ip[16] = {};
    char ap_ip[16] = {};
    char name[33] = {};
    strncpy(h, host, sizeof(h) - 1);
    char *colon = strchr(h, ':');
    if (colon) *colon = '\0';

    app_state_lock();
    strncpy(ip, g_sys.ip, sizeof(ip) - 1);
    if (g_sys.ap_active) strncpy(ap_ip, g_sys.ap_ip, sizeof(ap_ip) - 1);
    strncpy(name, g_cfg.hostname, sizeof(name) - 1);
    app_state_unlock();

    if (h[0] == '\0') return false;
    if (strcmp(h, ip) == 0 || strcmp(h, ap_ip) == 0) return true;
    size_t n = strlen(name);
    return n > 0 && strncasecmp(h, name, n) == 0 && (h[n] == '\0' || strcasecmp(h + n, ".local") == 0);
}

// Basic CSRF guard for mutating POST endpoints: checks Origin/Host match if Origin present
static bool check_same_origin(httpd_req_t *req) {
    char origin[128] = {};
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (err == ESP_ERR_NOT_FOUND) {
        return true; // Non-browser clients (curl) omit Origin
    }
    if (err != ESP_OK) return false; // e.g. oversized (truncated) Origin
    char host[64] = {};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    return host_is_device(host) && host_matches_url_hdr(origin, host);
}

// Strict CSRF guard for critical hardware-write endpoints: Origin OR Referer REQUIRED
static bool check_strict_origin(httpd_req_t *req) {
    char host[64] = {};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || !host_is_device(host)) {
        return false;
    }
    char origin[128] = {};
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (err == ESP_OK) {
        return host_matches_url_hdr(origin, host);
    }
    if (err != ESP_ERR_NOT_FOUND) return false;
    char ref[160] = {};
    if (httpd_req_get_hdr_value_str(req, "Referer", ref, sizeof(ref)) == ESP_OK) {
        return host_matches_url_hdr(ref, host);
    }
    return false;
}

static bool require_json_ct(httpd_req_t *req) {
    char ct[64] = {};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) != ESP_OK) {
        return false;
    }
    return strncasecmp(ct, "application/json", 16) == 0;
}

static esp_err_t send_json(httpd_req_t *req, const char *json, const char *status = "200 OK") {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    set_api_hdrs(req);
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static int read_body(httpd_req_t *req, char *buf, size_t max_len) {
    int total = req->content_len;
    if (total <= 0 || (size_t)total >= max_len) return -1;
    int got = 0;
    int timeouts = 0;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) continue;
            return -1;
        }
        timeouts = 0;
        got += r;
    }
    buf[got] = '\0';
    return got;
}

static void buf_appendf(char *buf, size_t max_len, size_t *pos, const char *fmt, ...) {
    if (*pos >= max_len - 1) return;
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

static void json_esc_append(char *dst, size_t max_len, size_t *pos, const char *s) {
    if (*pos < max_len - 1) dst[(*pos)++] = '"';
    for (; s && *s && *pos < max_len - 3; ++s) {
        if (*s == '"' || *s == '\\') dst[(*pos)++] = '\\';
        if ((unsigned char)*s >= 32) dst[(*pos)++] = *s;
    }
    if (*pos < max_len - 1) dst[(*pos)++] = '"';
    dst[*pos] = '\0';
}

static bool valid_mac(const char *s) {
    if (!s || s[0] == '\0') return true; // empty = disabled
    if (strlen(s) != 17) return false;
    for (int i = 0; i < 17; ++i) {
        if ((i % 3) == 2) { if (s[i] != ':') return false; }
        else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool valid_hostname(const char *s) {
    size_t len = s ? strlen(s) : 0;
    if (len == 0 || len > 32) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '-') return false;
    }
    return s[0] != '-' && s[len - 1] != '-';
}

static bool valid_http_url(const char *s) {
    if (!s || s[0] == '\0') return true;
    return strncasecmp(s, "http://", 7) == 0 || strncasecmp(s, "https://", 8) == 0;
}

// Compares scheme://host[:port] of two URLs
static bool same_url_origin(const char *a, const char *b) {
    auto origin_len = [](const char *u) -> size_t {
        const char *p = strstr(u, "://");
        p = p ? (p + 3) : u;
        return (size_t)(p - u) + strcspn(p, "/?#");
    };
    size_t la = origin_len(a), lb = origin_len(b);
    return la == lb && strncasecmp(a, b, la) == 0;
}

// Empty (open network), 8..63 printable ASCII chars, or 64 hex digits (raw PSK)
static bool valid_wifi_pass(const char *s) {
    size_t len = strlen(s);
    if (len == 0) return true;
    if (len < 8 || len > 64) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (len == 64 ? !isxdigit(c) : (c < 0x20 || c > 0x7E)) return false;
    }
    return true;
}

static esp_err_t handle_captive_redirect(httpd_req_t *req);

static esp_err_t handle_root(httpd_req_t *req) {
    // Captive DNS maps any name to the AP; move the browser to an address accepted by check_same_origin()
    bool ap_only = false;
    app_state_lock();
    ap_only = g_sys.ap_active && !g_sys.wifi_connected;
    app_state_unlock();
    char host[64] = {};
    if (ap_only && httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && !host_is_device(host)) {
        return handle_captive_redirect(req);
    }

    // The last 8 bytes of a gzip stream start with the CRC32 of the page
    const uint8_t *crc = WEB_UI_GZ + WEB_UI_GZ_LEN - 8;
    char etag[48];
    snprintf(etag, sizeof(etag), "\"%s-%u-%02x%02x%02x%02x\"", APP_VERSION, (unsigned)WEB_UI_GZ_LEN,
             crc[3], crc[2], crc[1], crc[0]);
    set_sec_hdrs(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", etag);

    char inm[128] = {};
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK && strstr(inm, etag)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)WEB_UI_GZ, (ssize_t)WEB_UI_GZ_LEN);
}

static esp_err_t handle_manifest(httpd_req_t *req) {
    static const char kManifest[] =
        "{\"id\":\"/\",\"name\":\"JSDSolar-Bridge\",\"short_name\":\"JSDSolar\","
        "\"description\":\"JSDSolar Hybrid Inverter & JK BMS Monitor\","
        "\"start_url\":\"/\",\"scope\":\"/\",\"display\":\"standalone\",\"orientation\":\"any\","
        "\"background_color\":\"#090d16\",\"theme_color\":\"#0f172a\","
        "\"icons\":[{\"src\":\"/icon-192.png\",\"sizes\":\"192x192\",\"type\":\"image/png\",\"purpose\":\"any maskable\"},"
        "{\"src\":\"/icon-512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\",\"purpose\":\"any maskable\"}]}";
    httpd_resp_set_type(req, "application/manifest+json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=3600");
    return httpd_resp_send(req, kManifest, sizeof(kManifest) - 1);
}

static esp_err_t handle_sw(httpd_req_t *req) {
    static const char kSw[] =
        "const C='jsd-assets-v" APP_VERSION "';"
        "self.addEventListener('install',e=>{self.skipWaiting();e.waitUntil(caches.open(C).then(c=>c.addAll(['/img/solar.webp','/img/grid.webp','/img/inverter.webp','/img/house.webp','/img/battery.webp','/icon-192.png','/favicon.svg']).catch(()=>{})));});"
        "self.addEventListener('activate',e=>e.waitUntil(caches.keys().then(ks=>Promise.all(ks.filter(k=>k!==C).map(k=>caches.delete(k)))).then(()=>self.clients.claim())));"
        "self.addEventListener('fetch',e=>{const u=new URL(e.request.url);if(e.request.method==='GET'&&u.origin===location.origin&&(u.pathname.startsWith('/img/')||u.pathname.startsWith('/icon-')||u.pathname==='/favicon.svg')){e.respondWith(caches.match(e.request).then(r=>r||fetch(e.request).then(res=>{if(res.ok){const cl=res.clone();caches.open(C).then(c=>c.put(e.request,cl));}return res;})));}});";
    httpd_resp_set_type(req, "application/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Service-Worker-Allowed", "/");
    return httpd_resp_send(req, kSw, sizeof(kSw) - 1);
}

static esp_err_t send_webp(httpd_req_t *req, const uint8_t *data, size_t len) {
    httpd_resp_set_type(req, "image/webp");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=604800");
    return httpd_resp_send(req, (const char *)data, (ssize_t)len);
}

static esp_err_t handle_img_solar(httpd_req_t *req) { return send_webp(req, WEB_IMG_SOLAR, WEB_IMG_SOLAR_LEN); }
static esp_err_t handle_img_grid(httpd_req_t *req) { return send_webp(req, WEB_IMG_GRID, WEB_IMG_GRID_LEN); }
static esp_err_t handle_img_inverter(httpd_req_t *req) { return send_webp(req, WEB_IMG_INVERTER, WEB_IMG_INVERTER_LEN); }
static esp_err_t handle_img_house(httpd_req_t *req) { return send_webp(req, WEB_IMG_HOUSE, WEB_IMG_HOUSE_LEN); }
static esp_err_t handle_img_battery(httpd_req_t *req) { return send_webp(req, WEB_IMG_BATTERY, WEB_IMG_BATTERY_LEN); }

static esp_err_t handle_icon_192(httpd_req_t *req) {
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, (const char *)WEB_ICON_192, (ssize_t)WEB_ICON_192_LEN);
}

static esp_err_t handle_icon_512(httpd_req_t *req) {
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, (const char *)WEB_ICON_512, (ssize_t)WEB_ICON_512_LEN);
}

static esp_err_t handle_favicon_svg(httpd_req_t *req) {
    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, (const char *)WEB_FAVICON_SVG, (ssize_t)WEB_FAVICON_SVG_LEN);
}

static esp_err_t handle_login(httpd_req_t *req) {
    if (!check_same_origin(req) || !require_json_ct(req)) {
        return send_json(req, "{\"ok\":false,\"err\":\"forbidden\"}", "403 Forbidden");
    }
    if (login_locked()) {
        return send_json(req, "{\"ok\":false,\"err\":\"rate_limited\"}", "429 Too Many Requests");
    }

    char body[256] = {};
    if (read_body(req, body, sizeof(body)) < 0) {
        return send_json(req, "{\"ok\":false,\"err\":\"bad body\"}", "400 Bad Request");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"invalid json\"}", "400 Bad Request");
    }

    char in_user[33] = {};
    char in_pass[65] = {};
    const cJSON *ju = cJSON_GetObjectItemCaseSensitive(root, "user");
    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(root, "pass");
    if (cJSON_IsString(ju) && ju->valuestring) {
        strncpy(in_user, ju->valuestring, sizeof(in_user) - 1);
    }
    if (cJSON_IsString(jp) && jp->valuestring) {
        strncpy(in_pass, jp->valuestring, sizeof(in_pass) - 1);
    }
    cJSON_Delete(root);

    char cfg_user[33] = {};
    char cfg_pass[65] = {};
    app_state_lock();
    strncpy(cfg_user, g_cfg.web_user, sizeof(cfg_user) - 1);
    strncpy(cfg_pass, g_cfg.web_pass, sizeof(cfg_pass) - 1);
    app_state_unlock();

    bool ok = (cfg_pass[0] == '\0') || (ct_streq(in_user, cfg_user) && ct_streq(in_pass, cfg_pass));
    if (!ok) {
        login_failed();
        return send_json(req, "{\"ok\":false,\"err\":\"invalid credentials\"}", "401 Unauthorized");
    }

    s_login_fails = 0;
    s_login_lock_until_ms = 0;
    char tok[33] = {};
    char ck_hdr[112] = {};
    create_session(tok);
    set_session_cookie_hdr(req, ck_hdr, tok);
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_logout(httpd_req_t *req) {
    if (!check_same_origin(req)) {
        return send_json(req, "{\"ok\":false}", "403 Forbidden");
    }
    revoke_current_session(req);
    char ck_hdr[112] = {};
    set_session_cookie_hdr(req, ck_hdr, "");
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_captive_redirect(httpd_req_t *req) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t handle_favicon(httpd_req_t *req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t handle_http_404(httpd_req_t *req, httpd_err_code_t err) {
    (void)err;
    bool ap_on = false;
    app_state_lock();
    ap_on = g_sys.ap_active;
    app_state_unlock();
    if (ap_on) return handle_captive_redirect(req);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_OK;
}

static esp_err_t handle_metrics(httpd_req_t *req) {
    size_t len = metrics_render_prometheus(s_http_buf, sizeof(s_http_buf));
    httpd_resp_set_type(req, "text/plain; version=0.0.4; charset=utf-8");
    set_api_hdrs(req);
    return httpd_resp_send(req, s_http_buf, (ssize_t)len);
}

static bool history_chunk_emit(const char *data, size_t len, void *ctx) {
    httpd_req_t *req = (httpd_req_t *)ctx;
    return httpd_resp_send_chunk(req, data, (ssize_t)len) == ESP_OK;
}

static esp_err_t handle_history(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    char q[48] = {};
    char range[12] = "24h";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "range", range, sizeof(range));
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    set_api_hdrs(req);
    if (!metrics_stream_history_json(range, history_chunk_emit, req)) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t handle_events(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    set_api_hdrs(req);
    if (!metrics_stream_events_json(history_chunk_emit, req)) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t handle_schedule_get(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    ScheduleConfig sc;
    bool can_wr = false, ntp_ok = false;
    uint8_t active = 0;
    app_state_lock();
    sc = g_sched;
    can_wr = g_cfg.inv_write_enabled && (g_cfg.web_pass[0] != '\0');
    ntp_ok = g_sys.ntp_synced;
    active = g_sys.sched_active_rule;
    app_state_unlock();

    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                "{\"enabled\":%s,\"active_rule\":%u,\"can_write\":%s,\"ntp_ok\":%s,\"rules\":[",
                sc.enabled ? "true" : "false", (unsigned)active,
                can_wr ? "true" : "false", ntp_ok ? "true" : "false");
    for (size_t i = 0; i < MAX_SCHED_RULES; ++i) {
        const SchedRule &r = sc.rules[i];
        if (i > 0) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",");
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                    "{\"en\":%s,\"sh\":%u,\"sm\":%u,\"eh\":%u,\"em\":%u,\"act\":%u,\"val\":%u,\"soc\":%u}",
                    r.enabled ? "true" : "false", (unsigned)r.start_h, (unsigned)r.start_m,
                    (unsigned)r.end_h, (unsigned)r.end_m, (unsigned)r.action,
                    (unsigned)r.value, (unsigned)r.max_soc);
    }
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "]}");
    return send_json(req, s_http_buf);
}

static esp_err_t handle_schedule_post(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req) || !require_json_ct(req)) {
        return send_json(req, "{\"ok\":false,\"err\":\"forbidden or bad content-type\"}", "403 Forbidden");
    }
    char body[1024];
    if (read_body(req, body, sizeof(body)) < 0) {
        return send_json(req, "{\"ok\":false,\"err\":\"bad body\"}", "400 Bad Request");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"invalid json\"}", "400 Bad Request");
    }

    ScheduleConfig sc;
    app_state_lock();
    sc = g_sched;
    app_state_unlock();

    const cJSON *jen = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    if (cJSON_IsBool(jen)) sc.enabled = cJSON_IsTrue(jen);

    const cJSON *jrules = cJSON_GetObjectItemCaseSensitive(root, "rules");
    if (!cJSON_IsArray(jrules) || cJSON_GetArraySize(jrules) > MAX_SCHED_RULES) {
        cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"invalid rules array\"}", "400 Bad Request");
    }

    int cnt = cJSON_GetArraySize(jrules);
    for (int i = 0; i < cnt; ++i) {
        const cJSON *jr = cJSON_GetArrayItem(jrules, i);
        if (!cJSON_IsObject(jr)) {
            cJSON_Delete(root);
            return send_json(req, "{\"ok\":false,\"err\":\"invalid rule item\"}", "400 Bad Request");
        }
        auto num_in = [&](const char *k, int mn, int mx, uint8_t *dst) -> bool {
            const cJSON *it = cJSON_GetObjectItemCaseSensitive(jr, k);
            if (!cJSON_IsNumber(it)) return false;
            long v = (long)it->valuedouble;
            if (v < mn || v > mx) return false;
            *dst = (uint8_t)v;
            return true;
        };
        SchedRule r = {};
        const cJSON *ren = cJSON_GetObjectItemCaseSensitive(jr, "en");
        r.enabled = (cJSON_IsBool(ren) && cJSON_IsTrue(ren)) ? 1 : 0;
        if (!num_in("sh", 0, 23, &r.start_h) || !num_in("sm", 0, 59, &r.start_m) ||
            !num_in("eh", 0, 23, &r.end_h) || !num_in("em", 0, 59, &r.end_m) ||
            !num_in("act", 0, 2, &r.action) || !num_in("soc", 0, 100, &r.max_soc)) {
            cJSON_Delete(root);
            return send_json(req, "{\"ok\":false,\"err\":\"rule field out of range\"}", "400 Bad Request");
        }
        if (r.max_soc != 0 && r.max_soc < 20) {
            cJSON_Delete(root);
            return send_json(req, "{\"ok\":false,\"err\":\"max_soc must be 0 or 20..100\"}", "400 Bad Request");
        }
        int vmin = (r.action == 1) ? 10 : 0;
        int vmax = (r.action == 1) ? 100 : 3;
        if (!num_in("val", vmin, vmax, &r.value)) {
            cJSON_Delete(root);
            return send_json(req, "{\"ok\":false,\"err\":\"action value out of range\"}", "400 Bad Request");
        }
        if (r.enabled && (r.start_h == r.end_h && r.start_m == r.end_m)) {
            cJSON_Delete(root);
            return send_json(req, "{\"ok\":false,\"err\":\"start and end time cannot match\"}", "400 Bad Request");
        }
        sc.rules[i] = r;
    }
    cJSON_Delete(root);

    if (!config_store_save_schedule(&sc)) {
        return send_json(req, "{\"ok\":false,\"err\":\"nvs save failed\"}", "500 Internal Server Error");
    }
    app_state_lock();
    g_sched = sc;
    app_state_unlock();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_status(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    size_t len = metrics_render_status_json(s_http_buf, sizeof(s_http_buf));
    httpd_resp_set_type(req, "application/json");
    set_api_hdrs(req);
    return httpd_resp_send(req, s_http_buf, (ssize_t)len);
}

static esp_err_t handle_get_config(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    AppConfig c;
    app_state_lock();
    c = g_cfg;
    app_state_unlock();

    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "{\"wifi_ssid\":");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.wifi_ssid);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"has_wifi_pass\":%s,\"hostname\":",
                c.wifi_pass[0] ? "true" : "false");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.hostname);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"has_ap_pass\":%s", c.ap_pass[0] ? "true" : "false");

    buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                ",\"modbus_slave_id\":%u,\"modbus_baud\":%lu,\"modbus_poll_ms\":%lu,"
                "\"modbus_wifi_icon\":%s,\"modbus_time_sync\":%s",
                (unsigned)c.modbus_slave_id, (unsigned long)c.modbus_baud, (unsigned long)c.modbus_poll_ms,
                c.modbus_wifi_icon ? "true" : "false", c.modbus_time_sync ? "true" : "false");

    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"bms_enabled\":%s,\"bms_mac\":",
                c.bms_enabled ? "true" : "false");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.bms_mac);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"bms_addr_type\":%u,\"bms_proto\":%u,\"bms_mode\":%u,\"bms_poll_s\":%u",
                (unsigned)c.bms_addr_type, (unsigned)c.bms_proto, (unsigned)c.bms_mode, (unsigned)c.bms_poll_s);

    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"push_enabled\":%s,\"push_url\":",
                c.push_enabled ? "true" : "false");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.push_url);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"push_method\":%u,\"push_auth_type\":%u,\"push_user\":",
                (unsigned)c.push_method, (unsigned)c.push_auth_type);
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.push_user);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"has_push_secret\":%s,\"push_interval_s\":%u,\"push_insecure_tls\":%s",
                c.push_secret[0] ? "true" : "false", (unsigned)c.push_interval_s,
                c.push_insecure_tls ? "true" : "false");

    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"web_user\":");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.web_user);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"has_web_pass\":%s,\"inv_write_enabled\":%s,\"tz_posix\":",
                c.web_pass[0] ? "true" : "false", c.inv_write_enabled ? "true" : "false");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, c.tz_posix);
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "}");

    return send_json(req, s_http_buf);
}

static esp_err_t handle_post_config(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req) || !require_json_ct(req)) {
        return send_json(req, "{\"ok\":false,\"err\":\"forbidden or bad content-type\"}", "403 Forbidden");
    }

    char body[1536];
    if (read_body(req, body, sizeof(body)) < 0) {
        return send_json(req, "{\"ok\":false,\"err\":\"bad body\"}", "400 Bad Request");
    }

    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"invalid json\"}", "400 Bad Request");
    }

    AppConfig old_cfg, new_cfg;
    app_state_lock();
    old_cfg = g_cfg;
    new_cfg = g_cfg;
    app_state_unlock();

    auto get_str = [&](const char *k, char *dst, size_t max_len, bool keep_token) {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, k);
        if (cJSON_IsString(it) && it->valuestring) {
            if (keep_token && strcmp(it->valuestring, "__KEEP__") == 0) return;
            strncpy(dst, it->valuestring, max_len - 1);
            dst[max_len - 1] = '\0';
        }
    };
    auto get_bool = [&](const char *k, bool *dst) {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, k);
        if (cJSON_IsBool(it)) *dst = cJSON_IsTrue(it);
    };
    auto get_num = [&](const char *k, double min_v, double max_v, long *out) -> bool {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, k);
        if (cJSON_IsNumber(it) && it->valuedouble >= min_v && it->valuedouble <= max_v) {
            *out = (long)it->valuedouble;
            return true;
        }
        return false;
    };

    get_str("wifi_ssid", new_cfg.wifi_ssid, sizeof(new_cfg.wifi_ssid), false);
    get_str("wifi_pass", new_cfg.wifi_pass, sizeof(new_cfg.wifi_pass), true);
    get_str("hostname", new_cfg.hostname, sizeof(new_cfg.hostname), false);
    get_str("ap_pass", new_cfg.ap_pass, sizeof(new_cfg.ap_pass), true);

    long v = 0;
    if (get_num("modbus_slave_id", 1, 247, &v)) new_cfg.modbus_slave_id = (uint8_t)v;
    if (get_num("modbus_baud", 9600, 115200, &v) && (v == 9600 || v == 19200 || v == 38400 || v == 115200)) {
        new_cfg.modbus_baud = (uint32_t)v;
    }
    if (get_num("modbus_poll_ms", 1000, 60000, &v)) new_cfg.modbus_poll_ms = (uint32_t)v;
    get_bool("modbus_wifi_icon", &new_cfg.modbus_wifi_icon);
    get_bool("modbus_time_sync", &new_cfg.modbus_time_sync);

    get_bool("bms_enabled", &new_cfg.bms_enabled);
    get_str("bms_mac", new_cfg.bms_mac, sizeof(new_cfg.bms_mac), false);
    for (size_t i = 0; new_cfg.bms_mac[i]; ++i) {
        new_cfg.bms_mac[i] = (char)toupper((unsigned char)new_cfg.bms_mac[i]);
    }
    if (get_num("bms_addr_type", 0, 1, &v)) new_cfg.bms_addr_type = (uint8_t)v;
    if (get_num("bms_proto", 0, 2, &v)) new_cfg.bms_proto = (uint8_t)v;
    if (get_num("bms_mode", 0, 1, &v)) new_cfg.bms_mode = (uint8_t)v;
    if (get_num("bms_poll_s", 5, 3600, &v)) new_cfg.bms_poll_s = (uint16_t)v;

    get_bool("push_enabled", &new_cfg.push_enabled);
    get_str("push_url", new_cfg.push_url, sizeof(new_cfg.push_url), false);
    if (get_num("push_method", 0, 1, &v)) new_cfg.push_method = (uint8_t)v;
    if (get_num("push_auth_type", 0, 2, &v)) new_cfg.push_auth_type = (uint8_t)v;
    get_str("push_user", new_cfg.push_user, sizeof(new_cfg.push_user), false);
    get_str("push_secret", new_cfg.push_secret, sizeof(new_cfg.push_secret), true);
    if (get_num("push_interval_s", 5, 3600, &v)) new_cfg.push_interval_s = (uint16_t)v;
    get_bool("push_insecure_tls", &new_cfg.push_insecure_tls);

    get_str("web_user", new_cfg.web_user, sizeof(new_cfg.web_user), false);
    get_str("web_pass", new_cfg.web_pass, sizeof(new_cfg.web_pass), true);
    get_bool("inv_write_enabled", &new_cfg.inv_write_enabled);
    get_str("tz_posix", new_cfg.tz_posix, sizeof(new_cfg.tz_posix), false);

    // get_str() truncates silently, so over-long passwords are detected on the raw JSON
    auto too_long = [&](const char *k, size_t max_chars) -> bool {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, k);
        return cJSON_IsString(it) && it->valuestring && strlen(it->valuestring) > max_chars;
    };
    bool wifi_pass_long = too_long("wifi_pass", sizeof(new_cfg.wifi_pass) - 1);
    bool ap_pass_long = too_long("ap_pass", sizeof(new_cfg.ap_pass) - 1);
    const cJSON *jsec = cJSON_GetObjectItemCaseSensitive(root, "push_secret");
    bool secret_given = cJSON_IsString(jsec) && jsec->valuestring && strcmp(jsec->valuestring, "__KEEP__") != 0;
    cJSON_Delete(root);

    // Input validation
    if (!valid_hostname(new_cfg.hostname)) {
        return send_json(req, "{\"ok\":false,\"err\":\"invalid hostname\"}", "400 Bad Request");
    }
    if (ap_pass_long || (new_cfg.ap_pass[0] != '\0' && strlen(new_cfg.ap_pass) < 8)) {
        return send_json(req, "{\"ok\":false,\"err\":\"AP password must be empty or 8..32 chars\"}", "400 Bad Request");
    }
    if (wifi_pass_long || (strcmp(old_cfg.wifi_pass, new_cfg.wifi_pass) != 0 && !valid_wifi_pass(new_cfg.wifi_pass))) {
        return send_json(req, "{\"ok\":false,\"err\":\"Wi-Fi password must be empty, 8..63 ASCII chars or 64 hex digits\"}", "400 Bad Request");
    }
    if (!valid_mac(new_cfg.bms_mac)) {
        return send_json(req, "{\"ok\":false,\"err\":\"invalid BMS MAC format\"}", "400 Bad Request");
    }
    if (!valid_http_url(new_cfg.push_url)) {
        return send_json(req, "{\"ok\":false,\"err\":\"push_url must start with http:// or https://\"}", "400 Bad Request");
    }
    // Never forward a stored secret to a different server
    if (!secret_given && old_cfg.push_secret[0] != '\0' && new_cfg.push_url[0] != '\0' &&
        !same_url_origin(old_cfg.push_url, new_cfg.push_url)) {
        return send_json(req, "{\"ok\":false,\"err\":\"push_url host changed: re-enter push_secret or clear it\"}", "400 Bad Request");
    }
    if (new_cfg.web_user[0] == '\0') {
        strncpy(new_cfg.web_user, "admin", sizeof(new_cfg.web_user) - 1);
    }
    for (size_t i = 0; new_cfg.tz_posix[i]; ++i) {
        unsigned char c = (unsigned char)new_cfg.tz_posix[i];
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') {
            return send_json(req, "{\"ok\":false,\"err\":\"invalid tz_posix\"}", "400 Bad Request");
        }
    }

    if (!config_store_save(&new_cfg)) {
        return send_json(req, "{\"ok\":false,\"err\":\"nvs save failed\"}", "500 Internal Server Error");
    }

    app_state_lock();
    g_cfg = new_cfg;
    app_state_unlock();
    config_store_apply_tz(new_cfg.tz_posix);

    bool auth_changed = (strcmp(old_cfg.web_pass, new_cfg.web_pass) != 0) ||
                        (strcmp(old_cfg.web_user, new_cfg.web_user) != 0);
    bool wifi_changed = (strcmp(old_cfg.wifi_ssid, new_cfg.wifi_ssid) != 0) ||
                        (strcmp(old_cfg.wifi_pass, new_cfg.wifi_pass) != 0) ||
                        (strcmp(old_cfg.hostname, new_cfg.hostname) != 0);
    bool ap_changed = (strcmp(old_cfg.ap_pass, new_cfg.ap_pass) != 0);
    bool mac_changed = (strcmp(old_cfg.bms_mac, new_cfg.bms_mac) != 0);
    bool bms_changed = mac_changed ||
                       (old_cfg.bms_enabled != new_cfg.bms_enabled) ||
                       (old_cfg.bms_addr_type != new_cfg.bms_addr_type) ||
                       (old_cfg.bms_mode != new_cfg.bms_mode);

    if (bms_changed) jkbms_ble_apply_config(mac_changed);
    modbus_jsd_apply_config();

    char ck_hdr[112] = {};
    if (auth_changed) {
        clear_all_sessions();
        if (new_cfg.web_pass[0] != '\0') {
            char tok[33] = {};
            create_session(tok);
            set_session_cookie_hdr(req, ck_hdr, tok);
        } else {
            set_session_cookie_hdr(req, ck_hdr, "");
        }
    }

    if (wifi_changed) {
        send_json(req, "{\"ok\":true,\"wifi_reconnecting\":true}");
        vTaskDelay(pdMS_TO_TICKS(200));
        wifi_manager_reconfigure();
        if (ap_changed) wifi_manager_apply_ap_config();
        return ESP_OK;
    }
    esp_err_t sent = send_json(req, "{\"ok\":true,\"wifi_reconnecting\":false}");
    if (ap_changed) {
        vTaskDelay(pdMS_TO_TICKS(200)); // let the reply reach a client connected through the AP
        wifi_manager_apply_ap_config();
    }
    return sent;
}

static esp_err_t handle_wifi_scan(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    WifiScanItem items[MAX_WIFI_SCAN_ITEMS] = {};
    size_t n = wifi_manager_scan(items, MAX_WIFI_SCAN_ITEMS);

    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "[");
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",");
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "{\"ssid\":");
        json_esc_append(s_http_buf, sizeof(s_http_buf), &p, items[i].ssid);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"rssi\":%d,\"auth\":%u}",
                    (int)items[i].rssi, (unsigned)items[i].authmode);
    }
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "]");
    return send_json(req, s_http_buf);
}

static esp_err_t handle_ble_scan_post(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    bool ok = jkbms_ble_start_scan();
    return send_json(req, ok ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"ble busy\"}");
}

static esp_err_t handle_ble_scan_get(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    BleScanItem items[MAX_BLE_SCAN_ITEMS] = {};
    size_t n = 0;
    bool scanning = false;
    app_state_lock();
    scanning = g_ble_scanning;
    n = g_ble_scan_count;
    if (n > MAX_BLE_SCAN_ITEMS) n = MAX_BLE_SCAN_ITEMS;
    memcpy(items, g_ble_scan, n * sizeof(BleScanItem));
    app_state_unlock();

    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "{\"scanning\":%s,\"devices\":[",
                scanning ? "true" : "false");
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",");
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "{\"mac\":\"%s\",\"atype\":%u,\"rssi\":%d,\"jk\":%s,\"name\":",
                    items[i].mac, (unsigned)items[i].addr_type, (int)items[i].rssi,
                    items[i].is_jk ? "true" : "false");
        json_esc_append(s_http_buf, sizeof(s_http_buf), &p, items[i].name);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "}");
    }
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "]}");
    return send_json(req, s_http_buf);
}

static esp_err_t handle_ble_pause(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req) || !require_json_ct(req)) {
        return send_json(req, "{\"ok\":false}", "403 Forbidden");
    }
    char body[128] = {};
    long sec = 300;
    if (read_body(req, body, sizeof(body)) > 0) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "seconds");
            if (cJSON_IsNumber(it)) sec = (long)it->valuedouble;
            cJSON_Delete(root);
        }
    }
    if (sec < 0) sec = 0;
    if (sec > 86400) sec = 86400;
    jkbms_ble_pause((uint32_t)sec);
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_push_test(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    int st = metrics_push_trigger_test();
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"status\":%d}", (st >= 200 && st < 300) ? "true" : "false", st);
    return send_json(req, resp);
}

static esp_err_t handle_inv_settings_get(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    InverterSettings cfg;
    InverterState inv;
    JkBmsState bms;
    bool has_pass = false;
    bool wr_opt = false;
    app_state_lock();
    cfg = g_inv_cfg;
    inv = g_inv;
    bms = g_bms;
    has_pass = (g_cfg.web_pass[0] != '\0');
    wr_opt = g_cfg.inv_write_enabled;
    app_state_unlock();

    bool inv_on = inv.online;
    bool wr_eff = has_pass && wr_opt;
    uint32_t age_s = cfg.valid ? ((app_millis() - cfg.last_read_ms) / 1000U) : 0;
    uint32_t now = app_millis();
    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                "{\"online\":%s,\"valid\":%s,\"supported\":%s,"
                "\"write_enabled\":%s,\"has_web_pass\":%s,\"inv_write_opt\":%s,\"age_s\":%lu,\"regs\":{",
                inv_on ? "true" : "false", cfg.valid ? "true" : "false",
                cfg.supported ? "true" : "false",
                wr_eff ? "true" : "false", has_pass ? "true" : "false", wr_opt ? "true" : "false",
                (unsigned long)age_s);

    if (cfg.valid) {
        const uint16_t *a = cfg.raw_4100; // base 0x4100
        const uint16_t *b = cfg.raw_411a; // base 0x411A
        char rtc_s[40] = "--";
        if (cfg.ext_exc[0] == 0 && cfg.ext_exc[5] == 0) {
            snprintf(rtc_s, sizeof(rtc_s), "20%02u-%02u-%02u %02u:%02u:%02u",
                     (unsigned)(cfg.ext_val[5] % 100U), (unsigned)(cfg.ext_val[4] % 100U),
                     (unsigned)(cfg.ext_val[3] % 100U), (unsigned)(cfg.ext_val[2] % 100U),
                     (unsigned)(cfg.ext_val[1] % 100U), (unsigned)(cfg.ext_val[0] % 100U));
        }
        uint16_t fan100 = (cfg.ext_exc[0x4148 - 0x4134] == 0) ? cfg.ext_val[0x4148 - 0x4134] : 0;
        uint16_t dual_soc = (cfg.ext_exc[0x414B - 0x4134] == 0) ? cfg.ext_val[0x414B - 0x4134] : 65521;

        buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                    "\"out_v_idx\":%u,\"out_hz_idx\":%u,\"out_prio\":%u,\"op_mode\":%u,"
                    "\"chg_prio\":%u,\"ac_chg_a\":%u,\"max_chg_idx\":%u,\"bat_type\":%u,"
                    "\"bat_low_v\":%.1f,\"bat_shut_v\":%.1f,\"bat_bulk_v\":%.1f,\"bat_float_v\":%.1f,"
                    "\"bat_to_ac_v\":%.1f,\"bat_to_dc_v\":%.1f,\"grid_low_v\":%u,\"grid_high_v\":%u,"
                    "\"dual_cut_v\":%.1f,\"dual_dur\":%u,"
                    "\"bms_proto\":%u,\"bms_id\":%u,\"bms_shut_soc\":%u,\"bms_off_soc\":%u,\"bms_ac_soc\":%u,"
                    "\"rem_pwr\":%u,\"chg_off\":%u,\"backlight_auto\":%u,\"ovht_rst\":%u,\"ovld_rst\":%u,"
                    "\"ovld_byp\":%u,\"eco_mode\":%u,\"auto_freq\":%u,\"soft_start\":%u,\"bat_open_warn\":%u,"
                    "\"feeder_en\":%u,\"feeder_kw\":%.1f,\"buzzer_mute\":%u,\"menu_def\":%u,\"warn_in_chg\":%u,"
                    "\"has_4142\":%s,\"max_disch_raw\":%u,\"fan_100_shut\":%u,\"dual_soc\":%u,\"rtc\":",
                    (unsigned)a[0x00], (unsigned)a[0x01], (unsigned)a[0x02], (unsigned)a[0x03],
                    (unsigned)a[0x04], (unsigned)a[0x05], (unsigned)a[0x06], (unsigned)a[0x07],
                    a[0x08] * 0.1f, a[0x09] * 0.1f, a[0x0A] * 0.1f, a[0x0B] * 0.1f,
                    a[0x0C] * 0.1f, a[0x0D] * 0.1f, (unsigned)a[0x0E], (unsigned)a[0x0F],
                    a[0x18] * 0.1f, (unsigned)a[0x19],
                    (unsigned)b[0x411E - 0x411A], (unsigned)b[0x411F - 0x411A],
                    (unsigned)b[0x4120 - 0x411A], (unsigned)b[0x4121 - 0x411A], (unsigned)b[0x4122 - 0x411A],
                    (unsigned)b[0x4123 - 0x411A], (unsigned)b[0x4124 - 0x411A], (unsigned)b[0x4125 - 0x411A],
                    (unsigned)b[0x4127 - 0x411A], (unsigned)b[0x4128 - 0x411A],
                    (unsigned)b[0x4129 - 0x411A], (unsigned)b[0x412A - 0x411A],
                    (unsigned)b[0x412B - 0x411A], (unsigned)b[0x412C - 0x411A], (unsigned)b[0x412D - 0x411A],
                    (unsigned)b[0x412E - 0x411A], b[0x412F - 0x411A] * 0.1f,
                    (unsigned)b[0x4130 - 0x411A], (unsigned)b[0x4131 - 0x411A], (unsigned)b[0x4132 - 0x411A],
                    cfg.has_4142 ? "true" : "false", (unsigned)cfg.max_disch_curr,
                    (unsigned)fan100, (unsigned)dual_soc);
        json_esc_append(s_http_buf, sizeof(s_http_buf), &p, rtc_s);

        buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                    "},\"last_write\":{\"req_id\":%lu,\"state\":%u,\"addr\":%u,\"old_raw\":%u,"
                    "\"req_raw\":%u,\"readback_raw\":%u,\"side_effects\":%u,\"key\":",
                    (unsigned long)cfg.last_write.req_id, (unsigned)cfg.last_write.state,
                    (unsigned)cfg.last_write.addr, (unsigned)cfg.last_write.old_raw,
                    (unsigned)cfg.last_write.req_raw, (unsigned)cfg.last_write.readback_raw,
                    (unsigned)cfg.last_write.side_effects);
        json_esc_append(s_http_buf, sizeof(s_http_buf), &p, cfg.last_write.key);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"err\":");
        json_esc_append(s_http_buf, sizeof(s_http_buf), &p, cfg.last_write.err);

        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "},\"audit\":[");
        for (uint8_t k = 0; k < cfg.audit_count; ++k) {
            uint8_t idx = (uint8_t)((cfg.audit_head + 8 - 1 - k) % 8);
            const InvAuditEntry &ae = cfg.audit[idx];
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                        "%s{\"uptime_s\":%lu,\"addr\":%u,\"old\":%u,\"new\":%u,\"rb\":%u,\"state\":%u,\"key\":",
                        k ? "," : "", (unsigned long)ae.uptime_s, (unsigned)ae.addr,
                        (unsigned)ae.old_raw, (unsigned)ae.new_raw, (unsigned)ae.readback_raw, (unsigned)ae.state);
            json_esc_append(s_http_buf, sizeof(s_http_buf), &p, ae.key);
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "}");
        }

        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "],\"raw\":{\"r4100\":[");
        for (int i = 0; i < 26; ++i) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%s%u", i ? "," : "", (unsigned)a[i]);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "],\"r411a\":[");
        for (int i = 0; i < 25; ++i) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%s%u", i ? "," : "", (unsigned)b[i]);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "],\"ext\":[");
        for (int i = 0; i < 25; ++i) {
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%s{\"a\":\"0x%04X\",\"v\":%u,\"e\":%u}",
                        i ? "," : "", (unsigned)(0x4134 + i), (unsigned)cfg.ext_val[i], (unsigned)cfg.ext_exc[i]);
        }
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "],\"r0350\":[");
        for (int i = 0; i < 8; ++i) {
            if (cfg.has_func_sw) buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%s%u", i ? "," : "", (unsigned)cfg.raw_0350[i]);
            else buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%snull", i ? "," : "");
        }

        InvAuditIssue issues[24];
        uint8_t n_err = 0, n_warn = 0;
        size_t n_iss = modbus_jsd_compute_audit(&cfg, &inv, &bms, issues, 24, &n_err, &n_warn);
        bool b_stale = !bms.online || ((uint32_t)(now - bms.cfg.last_rx_ms) > 1800000U);
        uint32_t b_age = bms.cfg.valid ? ((now - bms.cfg.last_rx_ms) / 1000U) : 0;
        float n_c = (float)(bms.cfg.valid ? bms.cfg.cfg_cells : 0);
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p,
                    "]},\"bms_limits\":{\"valid\":%s,\"stale\":%s,\"age_s\":%lu,\"cells\":%u,"
                    "\"uvp\":%.3f,\"uvpr\":%.3f,\"ovp\":%.3f,\"ovpr\":%.3f,\"poff\":%.3f,"
                    "\"bal_start\":%.3f,\"max_chg_a\":%.1f,\"max_disch_a\":%.1f,\"nom_ah\":%.1f,"
                    "\"pack_ovp\":%.1f,\"pack_uvp\":%.1f},"
                    "\"audit_err\":%u,\"audit_warn\":%u,\"issues\":[",
                    bms.cfg.valid ? "true" : "false", b_stale ? "true" : "false",
                    (unsigned long)b_age, (unsigned)bms.cfg.cfg_cells,
                    bms.cfg.cell_uvp_mv * 0.001f, bms.cfg.cell_uvpr_mv * 0.001f,
                    bms.cfg.cell_ovp_mv * 0.001f, bms.cfg.cell_ovpr_mv * 0.001f,
                    bms.cfg.power_off_mv * 0.001f, bms.cfg.bal_start_mv * 0.001f,
                    bms.cfg.max_chg_ma * 0.001f, bms.cfg.max_disch_ma * 0.001f,
                    bms.cfg.nom_mah * 0.001f,
                    n_c * bms.cfg.cell_ovp_mv * 0.001f, n_c * bms.cfg.cell_uvp_mv * 0.001f,
                    (unsigned)n_err, (unsigned)n_warn);
        for (size_t i = 0; i < n_iss; ++i) {
            const InvAuditIssue &it = issues[i];
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "%s{\"k\":", i ? "," : "");
            json_esc_append(s_http_buf, sizeof(s_http_buf), &p, it.key);
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"c\":");
            json_esc_append(s_http_buf, sizeof(s_http_buf), &p, it.code);
            buf_appendf(s_http_buf, sizeof(s_http_buf), &p, ",\"s\":%u,\"v\":%ld,\"l\":%ld}",
                        (unsigned)it.sev, (long)it.val, (long)it.lim);
        }
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "]}");
    } else {
        buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "}}");
    }
    return send_json(req, s_http_buf);
}

static esp_err_t handle_inv_settings_post(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_strict_origin(req) || !require_json_ct(req)) {
        return send_json(req, "{\"ok\":false,\"err\":\"forbidden origin or content-type\"}", "403 Forbidden");
    }

    bool has_pass = false;
    bool wr_opt = false;
    app_state_lock();
    has_pass = (g_cfg.web_pass[0] != '\0');
    wr_opt = g_cfg.inv_write_enabled;
    app_state_unlock();

    if (!has_pass) {
        return send_json(req, "{\"ok\":false,\"err\":\"set web_pass in Settings first\"}", "403 Forbidden");
    }
    if (!wr_opt) {
        return send_json(req, "{\"ok\":false,\"err\":\"enable inverter editing in Settings\"}", "403 Forbidden");
    }

    char body[256] = {};
    if (read_body(req, body, sizeof(body)) <= 0) {
        return send_json(req, "{\"ok\":false,\"err\":\"bad body\"}", "400 Bad Request");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"invalid json\"}", "400 Bad Request");
    }

    const cJSON *it_k = cJSON_GetObjectItemCaseSensitive(root, "key");
    const cJSON *it_v = cJSON_GetObjectItemCaseSensitive(root, "raw");
    if (!cJSON_IsString(it_k) || !it_k->valuestring || !cJSON_IsNumber(it_v) ||
        it_v->valuedouble < 0.0 || it_v->valuedouble > 65535.0 ||
        it_v->valuedouble != (double)(uint16_t)it_v->valuedouble) {
        cJSON_Delete(root);
        return send_json(req, "{\"ok\":false,\"err\":\"expected string key and uint16 integer raw\"}", "400 Bad Request");
    }

    char key[20] = {};
    strncpy(key, it_k->valuestring, sizeof(key) - 1);
    uint16_t raw = (uint16_t)it_v->valuedouble;
    cJSON_Delete(root);

    uint32_t req_id = 0;
    char err_buf[96] = {};
    int code = modbus_jsd_enqueue_write(key, raw, &req_id, err_buf, sizeof(err_buf));
    if (code == 202) {
        snprintf(s_http_buf, sizeof(s_http_buf),
                 "{\"ok\":true,\"req_id\":%lu,\"status\":\"pending\"}", (unsigned long)req_id);
        return send_json(req, s_http_buf, "202 Accepted");
    }

    const char *http_st = (code == 429) ? "429 Too Many Requests" :
                          ((code == 409) ? "409 Conflict" : "400 Bad Request");
    size_t p = 0;
    s_http_buf[0] = '\0';
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "{\"ok\":false,\"err\":");
    json_esc_append(s_http_buf, sizeof(s_http_buf), &p, err_buf[0] ? err_buf : "write rejected");
    buf_appendf(s_http_buf, sizeof(s_http_buf), &p, "}");
    return send_json(req, s_http_buf, http_st);
}

static esp_err_t handle_inv_settings_refresh(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    modbus_jsd_refresh_settings();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_logs(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    log_buffer_read(s_http_buf, sizeof(s_http_buf));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    set_api_hdrs(req);
    return httpd_resp_send(req, s_http_buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_coredump(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (esp_core_dump_image_check() != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No coredump present");
        return ESP_OK;
    }
    size_t cd_addr = 0, cd_size = 0;
    if (esp_core_dump_image_get(&cd_addr, &cd_size) != ESP_OK || cd_size == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No coredump present");
        return ESP_OK;
    }
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    if (!part) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Coredump partition missing");
        return ESP_OK;
    }
    size_t rel_off = (cd_addr >= part->address) ? (cd_addr - part->address) : 0;
    if (rel_off + cd_size > part->size) cd_size = part->size - rel_off;

    httpd_resp_set_type(req, "application/octet-stream");
    set_api_hdrs(req);
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.elf\"");
    uint8_t chunk[1024];
    for (size_t off = 0; off < cd_size; off += sizeof(chunk)) {
        size_t len = cd_size - off;
        if (len > sizeof(chunk)) len = sizeof(chunk);
        if (esp_partition_read(part, rel_off + off, chunk, len) != ESP_OK) break;
        if (httpd_resp_send_chunk(req, (const char *)chunk, (ssize_t)len) != ESP_OK) break;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t handle_ota_upload(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false,\"err\":\"forbidden\"}", "403 Forbidden");

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(nullptr);
    if (!update_part || req->content_len <= 0 || (size_t)req->content_len > update_part->size) {
        return send_json(req, "{\"ok\":false,\"err\":\"invalid image size\"}", "400 Bad Request");
    }

    g_ota_in_progress = true;
    jkbms_ble_pause(120);

    auto fail = [&](const char *json, const char *status) -> esp_err_t {
        g_ota_in_progress = false;
        jkbms_ble_pause(0);
        return send_json(req, json, status);
    };

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err == ESP_ERR_OTA_ROLLBACK_INVALID_STATE) {
        return fail("{\"ok\":false,\"err\":\"current slot pending verify; confirm slot first\"}", "409 Conflict");
    }
    if (err != ESP_OK) {
        return fail("{\"ok\":false,\"err\":\"ota_begin failed\"}", "500 Internal Server Error");
    }

    // esp_app_desc_t sits right after the image header and the first segment header
    const size_t desc_off = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    uint8_t buf[2048];
    size_t have = 0;
    int remaining = req->content_len;
    int timeouts = 0;
    uint32_t chunks = 0;
    bool hdr_checked = false;
    while (remaining > 0) {
        int space = (int)(sizeof(buf) - have);
        int r = httpd_req_recv(req, (char *)buf + have, remaining > space ? space : remaining);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) continue;
            esp_ota_abort(ota_handle);
            return fail("{\"ok\":false,\"err\":\"recv timeout or aborted\"}", "400 Bad Request");
        }
        timeouts = 0;
        have += (size_t)r;
        remaining -= r;
        if (!hdr_checked) {
            esp_app_desc_t desc = {};
            bool complete = (have >= desc_off + sizeof(desc));
            if (buf[0] == 0xE9 && !complete && remaining > 0) continue; // accumulate the full header first
            if (complete) memcpy(&desc, buf + desc_off, sizeof(desc));
            if (buf[0] != 0xE9 || desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
                esp_ota_abort(ota_handle);
                return fail("{\"ok\":false,\"err\":\"not a valid ESP32 firmware image\"}", "400 Bad Request");
            }
            if (strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) != 0) {
                esp_ota_abort(ota_handle);
                return fail("{\"ok\":false,\"err\":\"firmware belongs to a different project\"}", "400 Bad Request");
            }
            hdr_checked = true;
        }
        err = esp_ota_write(ota_handle, buf, have);
        if (err != ESP_OK) {
            esp_ota_abort(ota_handle);
            return fail("{\"ok\":false,\"err\":\"ota_write failed\"}", "500 Internal Server Error");
        }
        have = 0;
        if ((++chunks & 7U) == 0U) vTaskDelay(pdMS_TO_TICKS(10));
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        return fail("{\"ok\":false,\"err\":\"image validation failed\"}", "400 Bad Request");
    }
    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        return fail("{\"ok\":false,\"err\":\"set_boot_partition failed\"}", "500 Internal Server Error");
    }

    ESP_LOGW(TAG, "OTA update written to %s, rebooting...", update_part->label);
    send_json(req, "{\"ok\":true,\"rebooting\":true}");
    schedule_reboot();
    return ESP_OK;
}

static esp_err_t handle_ota_confirm(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        app_state_lock();
        g_sys.ota_pending_verify = false;
        app_state_unlock();
        return send_json(req, "{\"ok\":true}");
    }
    return send_json(req, "{\"ok\":false}", "500 Internal Server Error");
}

static esp_err_t handle_ota_rollback(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    if (esp_ota_check_rollback_is_possible()) {
        send_json(req, "{\"ok\":true,\"rebooting\":true}");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_ota_mark_app_invalid_rollback_and_reboot();
        return ESP_OK;
    }
    return send_json(req, "{\"ok\":false,\"err\":\"no rollback partition\"}", "400 Bad Request");
}

static esp_err_t handle_reboot(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    send_json(req, "{\"ok\":true}");
    schedule_reboot();
    return ESP_OK;
}

static esp_err_t handle_factory_reset(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    if (!check_same_origin(req)) return send_json(req, "{\"ok\":false}", "403 Forbidden");
    if (!config_store_factory_reset()) {
        return send_json(req, "{\"ok\":false,\"err\":\"nvs erase failed\"}", "500 Internal Server Error");
    }
    config_store_mark_boot_healthy();
    send_json(req, "{\"ok\":true}");
    schedule_reboot();
    return ESP_OK;
}

void web_server_init(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 48;
    cfg.max_open_sockets = 6;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    cfg.lru_purge_enable = true;

    if (httpd_start(&s_srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    const httpd_uri_t uris[] = {
        {"/", HTTP_GET, handle_root, nullptr},
        {"/manifest.json", HTTP_GET, handle_manifest, nullptr},
        {"/sw.js", HTTP_GET, handle_sw, nullptr},
        {"/icon-192.png", HTTP_GET, handle_icon_192, nullptr},
        {"/icon-512.png", HTTP_GET, handle_icon_512, nullptr},
        {"/favicon.svg", HTTP_GET, handle_favicon_svg, nullptr},
        {"/favicon.ico", HTTP_GET, handle_favicon, nullptr},
        {"/img/solar.webp", HTTP_GET, handle_img_solar, nullptr},
        {"/img/grid.webp", HTTP_GET, handle_img_grid, nullptr},
        {"/img/inverter.webp", HTTP_GET, handle_img_inverter, nullptr},
        {"/img/house.webp", HTTP_GET, handle_img_house, nullptr},
        {"/img/battery.webp", HTTP_GET, handle_img_battery, nullptr},
        {"/generate_204", HTTP_GET, handle_captive_redirect, nullptr},
        {"/hotspot-detect.html", HTTP_GET, handle_captive_redirect, nullptr},
        {"/ncsi.txt", HTTP_GET, handle_captive_redirect, nullptr},
        {"/fwlink", HTTP_GET, handle_captive_redirect, nullptr},
        {"/metrics", HTTP_GET, handle_metrics, nullptr},
        {"/api/status", HTTP_GET, handle_status, nullptr},
        {"/api/history", HTTP_GET, handle_history, nullptr},
        {"/api/events", HTTP_GET, handle_events, nullptr},
        {"/api/schedule", HTTP_GET, handle_schedule_get, nullptr},
        {"/api/schedule", HTTP_POST, handle_schedule_post, nullptr},
        {"/api/login", HTTP_POST, handle_login, nullptr},
        {"/api/logout", HTTP_POST, handle_logout, nullptr},
        {"/api/inverter/settings", HTTP_GET, handle_inv_settings_get, nullptr},
        {"/api/inverter/settings", HTTP_POST, handle_inv_settings_post, nullptr},
        {"/api/inverter/settings/refresh", HTTP_POST, handle_inv_settings_refresh, nullptr},
        {"/api/config", HTTP_GET, handle_get_config, nullptr},
        {"/api/config", HTTP_POST, handle_post_config, nullptr},
        {"/api/wifi/scan", HTTP_GET, handle_wifi_scan, nullptr},
        {"/api/ble/scan", HTTP_POST, handle_ble_scan_post, nullptr},
        {"/api/ble/scan", HTTP_GET, handle_ble_scan_get, nullptr},
        {"/api/ble/pause", HTTP_POST, handle_ble_pause, nullptr},
        {"/api/push/test", HTTP_POST, handle_push_test, nullptr},
        {"/api/logs", HTTP_GET, handle_logs, nullptr},
        {"/api/coredump", HTTP_GET, handle_coredump, nullptr},
        {"/api/ota", HTTP_POST, handle_ota_upload, nullptr},
        {"/api/ota/confirm", HTTP_POST, handle_ota_confirm, nullptr},
        {"/api/ota/rollback", HTTP_POST, handle_ota_rollback, nullptr},
        {"/api/reboot", HTTP_POST, handle_reboot, nullptr},
        {"/api/factory_reset", HTTP_POST, handle_factory_reset, nullptr},
    };
    for (const auto &u : uris) {
        httpd_register_uri_handler(s_srv, &u);
    }
    httpd_register_err_handler(s_srv, HTTPD_404_NOT_FOUND, handle_http_404);

    app_state_lock();
    g_sys.web_server_up = true;
    app_state_unlock();
    ESP_LOGI(TAG, "HTTP server listening on port 80");
}
