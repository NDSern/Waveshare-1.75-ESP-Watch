/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Wi-Fi file transfer for the SD card — see file_server.h.
 *
 * Endpoints, all on port 8080:
 *   GET  /                     human-readable instructions
 *   GET  /status               tile count, bytes, free space (text)
 *   PUT  /upload?name=<file>   raw body becomes /sdcard/maps/<file>
 *
 * The uploader script (tools/upload_tiles.ps1) is the intended client: one
 * connection, one PUT per tile. Raw bodies keep the firmware side to a length
 * field and a recv loop instead of a multipart parser.
 */

#include "file_server.h"

#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "screen_wake.hpp"
#include "storage_service.h"
#include "system_status.hpp"

namespace {

constexpr char TAG[] = "file_server";
constexpr uint16_t SERVER_PORT = 8080;
constexpr char MAPS_DIR[] = "/sdcard/maps";

SemaphoreHandle_t s_upload_lock = nullptr;
int s_uploads_active = 0;

httpd_handle_t s_server = nullptr;
bool s_lease_held = false;
storage_service_lease_t s_lease = {};

/* ---------------------------------------------------------------- helpers */

bool name_is_safe(const char *name)
{
    const size_t len = strlen(name);
    if (len == 0 || len > 64) {
        return false;
    }
    if (strstr(name, "..") != nullptr) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const char c = name[i];
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
                c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

void upload_begin()
{
    xSemaphoreTake(s_upload_lock, portMAX_DELAY);
    s_uploads_active++;
    xSemaphoreGive(s_upload_lock);
    // A transfer takes tens of seconds; do not let the idle timer close the
    // panel (and with it the listener) in the middle of it.
    brookesia::screen_wake::set_keep_awake(true);
}

void upload_end()
{
    xSemaphoreTake(s_upload_lock, portMAX_DELAY);
    if (s_uploads_active > 0) {
        s_uploads_active--;
    }
    const bool idle = s_uploads_active == 0;
    xSemaphoreGive(s_upload_lock);
    if (idle) {
        brookesia::screen_wake::set_keep_awake(false);
    }
}

void log_ip()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return;
    }
    esp_netif_ip_info_t ip = {};
    if (esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        ESP_LOGI(TAG, "Map upload: http://%u.%u.%u.%u:%u/  (PUT /upload?name=<file>)",
                 (unsigned)(ip.ip.addr & 0xFF), (unsigned)((ip.ip.addr >> 8) & 0xFF),
                 (unsigned)((ip.ip.addr >> 16) & 0xFF), (unsigned)((ip.ip.addr >> 24) & 0xFF),
                 (unsigned)SERVER_PORT);
    }
}

/* --------------------------------------------------------------- handlers */

esp_err_t root_get(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><meta charset=utf-8>"
        "<title>WatchNav file transfer</title>"
        "<style>body{font:15px/1.5 system-ui;background:#111;color:#ddd;padding:24px}"
        "code{background:#222;padding:2px 5px;border-radius:4px}</style>"
        "<h2>WatchNav file transfer</h2>"
        "<p>Running. Uploads go to <code>/sdcard/maps</code>.</p>"
        "<p>From the PC that holds the tiles:<br>"
        "<code>powershell -File tools\\upload_tiles.ps1 -WatchIp &lt;this address&gt;</code></p>"
        "<p>Status: <a href=/status style=color:#6cf>/status</a></p>"
        "<p>The server shuts down when the screen turns off.</p>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

esp_err_t status_get(httpd_req_t *req)
{
    unsigned files = 0;
    unsigned long long bytes = 0;
    DIR *dir = opendir(MAPS_DIR);
    if (dir != nullptr) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr) {
            const size_t len = strlen(entry->d_name);
            if (len < 5 || strcmp(entry->d_name + len - 4, ".bin") != 0) {
                continue;
            }
            files++;
            char path[128];
            struct stat st;
            snprintf(path, sizeof(path), "%s/%s", MAPS_DIR, entry->d_name);
            if (stat(path, &st) == 0) {
                bytes += static_cast<unsigned long long>(st.st_size);
            }
        }
        closedir(dir);
    }

    unsigned long long free_bytes = 0;
    storage_service_info_t info = {};
    if (storage_service_get_info(&info) == ESP_OK) {
        free_bytes = info.free_bytes;
    }

    char body[192];
    const int n = snprintf(body, sizeof(body),
                           "files=%u\nbytes=%llu\nfree_bytes=%llu\n",
                           files, bytes, free_bytes);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, body, n);
}

esp_err_t upload_put(httpd_req_t *req)
{
    char query[96] = {};
    char name[72] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
            httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK ||
            !name_is_safe(name)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, "need ?name=<file.bin>\n", HTTPD_RESP_USE_STRLEN);
    }
    if (req->content_len <= 0) {
        httpd_resp_set_status(req, "411 Length Required");
        return httpd_resp_send(req, "Content-Length required\n", HTTPD_RESP_USE_STRLEN);
    }

    (void)mkdir(MAPS_DIR, 0777);
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", MAPS_DIR, name);

    upload_begin();
    FILE *fh = fopen(path, "wb");
    if (fh == nullptr) {
        upload_end();
        ESP_LOGE(TAG, "cannot create %s", path);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "cannot open file\n", HTTPD_RESP_USE_STRLEN);
    }

    static char buf[4096];  // httpd runs handlers on one task; no reentrancy
    int remaining = req->content_len;
    size_t written = 0;
    esp_err_t err = ESP_OK;
    while (remaining > 0) {
        const int want = remaining < static_cast<int>(sizeof(buf))
                             ? remaining : static_cast<int>(sizeof(buf));
        const int got = httpd_req_recv(req, buf, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;  // keep-alive/partial read; the socket layer retries
        }
        if (got <= 0) {
            err = ESP_FAIL;
            break;
        }
        if (fwrite(buf, 1, static_cast<size_t>(got), fh) != static_cast<size_t>(got)) {
            err = ESP_FAIL;
            break;
        }
        written += static_cast<size_t>(got);
        remaining -= got;
    }
    fclose(fh);
    upload_end();

    if (err != ESP_OK || written != static_cast<size_t>(req->content_len)) {
        ESP_LOGE(TAG, "upload %s failed after %u/%d bytes", name,
                 static_cast<unsigned>(written), req->content_len);
        remove(path);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "short write\n", HTTPD_RESP_USE_STRLEN);
    }

    ESP_LOGI(TAG, "stored %s (%u bytes)", name, static_cast<unsigned>(written));
    httpd_resp_set_status(req, "201 Created");
    char reply[48];
    const int n = snprintf(reply, sizeof(reply), "ok %u\n", static_cast<unsigned>(written));
    return httpd_resp_send(req, reply, n);
}

/* ---------------------------------------------------------- server control */

/* The card lease follows the Wi-Fi association, not the screen. Taking it per
 * screen transition unmounted and remounted the SD card every time the panel
 * slept, which the log showed as a start/stop loop (storage_service_release()
 * unmounts when the last lease goes). */
void ensure_lease()
{
    if (s_lease_held) {
        return;
    }
    if (storage_service_acquire(&s_lease) != ESP_OK) {
        ESP_LOGW(TAG, "SD card unavailable; upload server stays down");
        return;
    }
    s_lease_held = true;
}

void drop_lease()
{
    if (!s_lease_held) {
        return;
    }
    storage_service_release(&s_lease);
    s_lease = {};
    s_lease_held = false;
}

bool start_httpd()
{
    if (s_server != nullptr) {
        return true;
    }
    if (!s_lease_held) {
        return false;  // card not mounted; nothing to write to
    }
    (void)mkdir(MAPS_DIR, 0777);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = SERVER_PORT;
    cfg.max_open_sockets = 2;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;

    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        s_server = nullptr;
        return false;
    }

    static const httpd_uri_t root = {
        .uri = "/", .method = HTTP_GET, .handler = root_get, .user_ctx = nullptr};
    static const httpd_uri_t status = {
        .uri = "/status", .method = HTTP_GET, .handler = status_get, .user_ctx = nullptr};
    static const httpd_uri_t upload = {
        .uri = "/upload", .method = HTTP_PUT, .handler = upload_put, .user_ctx = nullptr};
    httpd_register_uri_handler(s_server, &root);
    httpd_register_uri_handler(s_server, &status);
    httpd_register_uri_handler(s_server, &upload);

    ESP_LOGI(TAG, "Upload server listening on %u", (unsigned)SERVER_PORT);
    log_ip();
    return true;
}

void stop_httpd()
{
    if (s_server == nullptr) {
        return;
    }
    httpd_stop(s_server);
    s_server = nullptr;
    ESP_LOGI(TAG, "Upload server stopped");
}

void supervisor_task(void *)
{
    for (;;) {
        brookesia::system_status::Snapshot snap;
        const bool wifi_ready = brookesia::system_status::get_snapshot(snap) &&
                                snap.wifi_connected;
        xSemaphoreTake(s_upload_lock, portMAX_DELAY);
        const bool busy = s_uploads_active > 0;
        xSemaphoreGive(s_upload_lock);

        if (wifi_ready) {
            ensure_lease();
        }

        // Screen-on is the gate: the listener is not left open while the watch
        // sits in a pocket, and an upload holds the panel awake so this cannot
        // fire mid-transfer anyway.
        const bool wanted = wifi_ready &&
                            (brookesia::screen_wake::is_screen_on() || busy);
        if (wanted) {
            (void)start_httpd();
        } else {
            stop_httpd();
        }

        // Drop the card only when the link is gone and nothing is writing.
        if (!wifi_ready && !busy) {
            drop_lease();
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

}  // namespace

esp_err_t file_server_start(void)
{
    if (s_upload_lock == nullptr) {
        s_upload_lock = xSemaphoreCreateMutex();
        if (s_upload_lock == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (xTaskCreate(supervisor_task, "file_server", 4096, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}