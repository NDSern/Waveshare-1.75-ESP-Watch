/* Wi-Fi provisioning from the phone — see wifi_provision.h. */
#include "wifi_provision.h"

#include <cstring>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "system_status.hpp"

namespace {

constexpr char TAG[] = "wifi_prov";

/* Guarded slot. A newer request replaces an unstarted older one; the worker
 * copies it out and clears `pending` before touching Wi-Fi, so a slow connect
 * never blocks the BLE host task. */
SemaphoreHandle_t s_lock = nullptr;
uint8_t s_slot[WIFI_PROV_MAX_LEN];
size_t s_slot_len = 0;
bool s_pending = false;
TaskHandle_t s_task = nullptr;

/* Result of the most recent attempt, for the status notify. */
SemaphoreHandle_t s_result_lock = nullptr;
int s_last_status = WIFI_PROV_ACCEPTED;
bool s_have_status = false;

/* Last completed scan, for the picker. Guarded by its own mutex because the
 * GATT read runs on the BLE host task while the worker writes here.
 *
 * All three buffers live in PSRAM: internal RAM has no room to spare (AIChats
 * already sits on the edge), and a 12-record scan would otherwise cost ~1.4 KB
 * of stack in the worker plus a static payload. */
SemaphoreHandle_t s_scan_lock = nullptr;
uint8_t *s_scan_payload = nullptr;   // published copy, read by the GATT callback
uint8_t *s_scan_scratch = nullptr;   // built by the worker, then swapped in
wifi_ap_record_t *s_scan_records = nullptr;
size_t s_scan_len = 0;
uint8_t s_scan_generation = 0;
bool s_scan_valid = false;
bool s_scan_wanted = false;
/* One-shot outcome for the notify, same consume-once rule as the Wi-Fi status. */
int s_scan_status = -1;

/* WPA2-PSK: empty for an open network, 8-63 printable ASCII, or 64 hex digits
 * for a raw PSK. Anything else the driver would silently mangle. */
bool password_is_valid(const char *pass, size_t len)
{
    if (len == 0) {
        return true;
    }
    if (len == 64) {
        for (size_t i = 0; i < len; i++) {
            const char c = pass[i];
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                             (c >= 'A' && c <= 'F');
            if (!hex) {
                return false;
            }
        }
        return true;
    }
    if (len < 8 || len > 63) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)pass[i];
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

/* [u8 ssid_len][ssid][u8 pass_len][pass] */
bool payload_is_valid(const uint8_t *data, size_t len)
{
    if (data == nullptr || len < 3) {
        return false;
    }
    const size_t ssid_len = data[0];
    if (ssid_len < 1 || ssid_len > WIFI_PROV_MAX_SSID) {
        return false;
    }
    if (len < 1 + ssid_len + 1) {
        return false;
    }
    const size_t pass_len = data[1 + ssid_len];
    if (pass_len > WIFI_PROV_MAX_PASS) {
        return false;
    }
    if (len != 1 + ssid_len + 1 + pass_len) {
        return false;
    }
    char pass[WIFI_PROV_MAX_PASS + 1] = {};
    memcpy(pass, data + 1 + ssid_len + 1, pass_len);
    return password_is_valid(pass, pass_len);
}

void publish_status(int status)
{
    if (s_result_lock == nullptr) {
        return;
    }
    xSemaphoreTake(s_result_lock, portMAX_DELAY);
    s_last_status = status;
    s_have_status = true;
    xSemaphoreGive(s_result_lock);
}

/* Builds the scan payload. Records are [u8 ssid_len][ssid][i8 rssi][u8 secured].
 * Hidden APs (empty SSID) are skipped: the picker cannot show an unnamed row,
 * and its SSID would have to be typed anyway. */
void perform_scan(void)
{
    if (s_scan_lock == nullptr || s_scan_payload == nullptr || s_scan_scratch == nullptr ||
            s_scan_records == nullptr) {
        return;
    }

    /* Scanning needs a started driver. Turning Wi-Fi on here matches what
     * provisioning already does, and leaves it on afterwards. */
    brookesia::system_status::Snapshot snap;
    const bool enabled = brookesia::system_status::get_snapshot(snap) && snap.wifi_enabled;
    if (!enabled) {
        const esp_err_t on = brookesia::system_status::set_wifi_enabled(true);
        if (on != ESP_OK && on != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Enable Wi-Fi for scan failed: %s", esp_err_to_name(on));
        }
        /* esp_wifi_start() is asynchronous; give the driver a moment or the
         * scan is refused with ESP_ERR_WIFI_NOT_STARTED. */
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    /* Retry briefly: the driver also refuses while an association is in
     * flight. Reporting "busy" is better than blocking the worker forever. */
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 5; attempt++) {
        err = esp_wifi_scan_start(nullptr, true);
        if (err == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(400));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Scan failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_scan_lock, portMAX_DELAY);
        s_scan_status = (err == ESP_ERR_WIFI_STATE || err == ESP_ERR_WIFI_NOT_STARTED)
                        ? WIFI_PROV_SCAN_BUSY : WIFI_PROV_SCAN_FAILED;
        xSemaphoreGive(s_scan_lock);
        return;
    }

    uint16_t count = WIFI_PROV_SCAN_MAX;
    memset(s_scan_records, 0, sizeof(wifi_ap_record_t) * WIFI_PROV_SCAN_MAX);
    err = esp_wifi_scan_get_ap_records(&count, s_scan_records);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan_get_ap_records failed: %s", esp_err_to_name(err));
        count = 0;
    }

    uint8_t *payload = s_scan_scratch;
    memset(payload, 0, WIFI_PROV_SCAN_PAYLOAD_MAX);
    size_t used = WIFI_PROV_SCAN_HEADER_LEN;
    uint8_t written = 0;
    for (uint16_t i = 0; i < count && written < WIFI_PROV_SCAN_MAX; i++) {
        const size_t ssid_len = strnlen(reinterpret_cast<const char *>(s_scan_records[i].ssid),
                                        WIFI_PROV_MAX_SSID);
        if (ssid_len == 0) {
            continue;
        }
        const size_t need = 1 + ssid_len + 2;
        if (used + need > WIFI_PROV_SCAN_PAYLOAD_MAX) {
            break;
        }
        payload[used++] = static_cast<uint8_t>(ssid_len);
        memcpy(payload + used, s_scan_records[i].ssid, ssid_len);
        used += ssid_len;
        /* Clamp to int8: RSSI below -128 is meaningless anyway. */
        int rssi = s_scan_records[i].rssi;
        if (rssi < -128) rssi = -128;
        if (rssi > 127) rssi = 127;
        payload[used++] = static_cast<uint8_t>(static_cast<int8_t>(rssi));
        payload[used++] = s_scan_records[i].authmode == WIFI_AUTH_OPEN ? 0 : 1;
        written++;
    }

    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    payload[0] = WIFI_PROV_SCAN_READY;
    s_scan_generation = static_cast<uint8_t>(s_scan_generation + 1);
    payload[1] = s_scan_generation;
    payload[2] = written;
    memcpy(s_scan_payload, payload, used);
    s_scan_len = used;
    s_scan_valid = true;
    s_scan_status = WIFI_PROV_SCAN_READY;
    xSemaphoreGive(s_scan_lock);

    ESP_LOGI(TAG, "Scan complete: %u networks, generation %u",
             static_cast<unsigned>(written), static_cast<unsigned>(s_scan_generation));
}

void apply_wifi(bool ssid_enabled, const wifi_config_t &config)
{
    /* Wi-Fi may be off: turn it on first, or connect_wifi refuses the config. */
    if (!ssid_enabled) {
        const esp_err_t on = brookesia::system_status::set_wifi_enabled(true);
        if (on != ESP_OK && on != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Enable Wi-Fi failed: %s", esp_err_to_name(on));
        }
    }
    const esp_err_t err = brookesia::system_status::connect_wifi(config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Apply credentials failed: %s", esp_err_to_name(err));
        publish_status(WIFI_PROV_FAILED);
        return;
    }
    ESP_LOGI(TAG, "Credentials applied; waiting for association");

    /* Poll the resident monitor for the outcome. 20 s is long enough for a
     * DHCP lease on a slow AP. */
    const TickType_t step = pdMS_TO_TICKS(500);
    for (int i = 0; i < 40; i++) {
        vTaskDelay(step);
        brookesia::system_status::Snapshot snap;
        if (!brookesia::system_status::get_snapshot(snap)) {
            continue;
        }
        if (snap.wifi_connected) {
            publish_status(WIFI_PROV_CONNECTED);
            ESP_LOGI(TAG, "Connected over provisioned credentials");
            return;
        }
    }
    publish_status(WIFI_PROV_FAILED);
    ESP_LOGW(TAG, "Association timed out");
}

void worker_task(void *)
{
    uint8_t buf[WIFI_PROV_MAX_LEN];
    bool mine = false;

    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_pending) {
            memcpy(buf, s_slot, s_slot_len);
            s_pending = false;
            mine = true;
        }
        const bool scan = s_scan_wanted;
        s_scan_wanted = false;
        xSemaphoreGive(s_lock);

        if (!mine && !scan) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        /* A pending scan runs first: it is interactive, and the phone is
         * waiting on the result to draw its picker. */
        if (scan) {
            perform_scan();
        }
        if (!mine) {
            continue;
        }
        mine = false;

        const size_t ssid_len = buf[0];
        char ssid[WIFI_PROV_MAX_SSID + 1] = {};
        char pass[WIFI_PROV_MAX_PASS + 1] = {};
        memcpy(ssid, buf + 1, ssid_len);
        const size_t pass_len = buf[1 + ssid_len];
        memcpy(pass, buf + 1 + ssid_len + 1, pass_len);

        /* Only ever log the SSID and the password length, as Settings does. */
        ESP_LOGI(TAG, "Provisioning ssid=%s pass_len=%u", ssid, (unsigned)pass_len);

        wifi_config_t config = {};
        memcpy(config.sta.ssid, ssid, ssid_len);
        memcpy(config.sta.password, pass, pass_len);
        /* Floor the auth mode so a spoofed open AP with the same SSID cannot
         * capture the watch. WPA3 APs still connect: this is a minimum. */
        config.sta.threshold.authmode = (pass_len > 0) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

        brookesia::system_status::Snapshot snap;
        const bool enabled = brookesia::system_status::get_snapshot(snap) && snap.wifi_enabled;
        apply_wifi(enabled, config);

        memset(buf, 0, sizeof(buf));
    }
}

}  // namespace

bool wifi_prov_start(void)
{
    if (s_task != nullptr) {
        return true;
    }
    s_lock = xSemaphoreCreateMutex();
    s_result_lock = xSemaphoreCreateMutex();
    s_scan_lock = xSemaphoreCreateMutex();
    if (s_lock == nullptr || s_result_lock == nullptr || s_scan_lock == nullptr) {
        ESP_LOGE(TAG, "Mutex alloc failed");
        return false;
    }
    /* PSRAM keeps the scan buffers out of the already-tight internal heap. */
    s_scan_payload = static_cast<uint8_t *>(
        heap_caps_malloc(WIFI_PROV_SCAN_PAYLOAD_MAX, MALLOC_CAP_SPIRAM));
    s_scan_scratch = static_cast<uint8_t *>(
        heap_caps_malloc(WIFI_PROV_SCAN_PAYLOAD_MAX, MALLOC_CAP_SPIRAM));
    s_scan_records = static_cast<wifi_ap_record_t *>(
        heap_caps_malloc(sizeof(wifi_ap_record_t) * WIFI_PROV_SCAN_MAX, MALLOC_CAP_SPIRAM));
    if (s_scan_payload == nullptr || s_scan_scratch == nullptr || s_scan_records == nullptr) {
        /* Provisioning by hand still works; only the picker is unavailable. */
        ESP_LOGW(TAG, "Scan buffers unavailable; network picker disabled");
        heap_caps_free(s_scan_payload);
        heap_caps_free(s_scan_scratch);
        heap_caps_free(s_scan_records);
        s_scan_payload = nullptr;
        s_scan_scratch = nullptr;
        s_scan_records = nullptr;
    }
    /* 3 KB: system_status calls and the Wi-Fi config copy happen on this task.
     * Internal RAM is tight (AIChats needs a 12 KB stack), so keep this small. */
    if (xTaskCreate(worker_task, "wifi_prov", 3072, nullptr, 4, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "Worker task create failed");
        s_task = nullptr;
        return false;
    }
    return true;
}

int wifi_prov_submit(const uint8_t *data, size_t len)
{
    if (!payload_is_valid(data, len) || s_lock == nullptr) {
        return WIFI_PROV_REJECTED;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_slot, data, len);
    s_slot_len = len;
    s_pending = true;
    xSemaphoreGive(s_lock);

    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
    publish_status(WIFI_PROV_ACCEPTED);
    return WIFI_PROV_ACCEPTED;
}

int wifi_prov_take_status(void)
{
    if (s_result_lock == nullptr) {
        return -1;
    }
    int status = -1;
    xSemaphoreTake(s_result_lock, portMAX_DELAY);
    if (s_have_status) {
        status = s_last_status;
        s_have_status = false;
    }
    xSemaphoreGive(s_result_lock);
    return status;
}

int wifi_prov_request_scan(void)
{
    if (s_lock == nullptr || s_scan_lock == nullptr || s_task == nullptr ||
            s_scan_payload == nullptr) {
        return WIFI_PROV_REJECTED;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* Collapse bursts: the phone may tap Refresh repeatedly. */
    const bool already = s_scan_wanted;
    s_scan_wanted = true;
    xSemaphoreGive(s_lock);
    if (!already) {
        xTaskNotifyGive(s_task);
    }
    return WIFI_PROV_ACCEPTED;
}

int wifi_prov_take_scan_status(void)
{
    if (s_scan_lock == nullptr) {
        return -1;
    }
    int status = -1;
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    status = s_scan_status;
    s_scan_status = -1;
    xSemaphoreGive(s_scan_lock);
    return status;
}

bool wifi_prov_scan_header(uint8_t out[WIFI_PROV_SCAN_HEADER_LEN])
{
    if (s_scan_lock == nullptr || s_scan_payload == nullptr || out == nullptr) {
        return false;
    }
    bool valid = false;
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    if (s_scan_valid) {
        out[0] = s_scan_payload[0];
        out[1] = s_scan_generation;
        out[2] = s_scan_payload[2];
        valid = true;
    }
    xSemaphoreGive(s_scan_lock);
    return valid;
}

int wifi_prov_scan_read(uint16_t offset, uint8_t *dst, size_t max)
{
    if (s_scan_lock == nullptr || s_scan_payload == nullptr || dst == nullptr) {
        return -1;
    }
    int written = 0;
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    if (s_scan_valid && offset < s_scan_len) {
        const size_t available = s_scan_len - offset;
        const size_t take = available < max ? available : max;
        memcpy(dst, s_scan_payload + offset, take);
        written = static_cast<int>(take);
    } else if (!s_scan_valid) {
        written = -1;
    }
    xSemaphoreGive(s_scan_lock);
    return written;
}
