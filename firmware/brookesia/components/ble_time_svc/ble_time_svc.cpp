/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ble_time_svc.hpp"

#include <cstdint>
#include <cstring>
#include <ctime>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_random.h"
#include "sdkconfig.h"
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "navwatch_link.h"
#include "remote_input.h"
#include "system_status.hpp"
#include "wifi_provision.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nimble/nimble_npl.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "time_service.hpp"

namespace {

constexpr char TAG[] = "ble_time_svc";
constexpr char DEVICE_NAME[] = "Brookesia-175";
/* DIAGNOSTIC SWITCH. Must be 0 in any build that ships.
 *
 * With BLE never initialised, the controller's
 * CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP path never runs, so
 * ESP_PD_DOMAIN_XTAL stays AUTO and the 40 MHz crystal powers down during
 * light sleep. Measuring that against the BLE-on run priced the whole
 * difference at ~1-3 mA, and it also unpinned sleep residency (84% -> 92%),
 * which is why dark-time advertising is now slowed instead of switched off:
 * the phone stays reachable and most of the longer-sleep-episode gain is
 * kept. Only turn this back on to re-run the measurement. */
#define BLE_OFF_TEST 0
constexpr uint16_t SERVICE_UUID = 0xFEED;
// NavWatch owns FE01/FE02 (its phone/PC tools are unchanged); time is FE03;
// FE04 carries the next-turn street name (see navwatch_link.h).
constexpr uint16_t ROUTE_CHAR_UUID = 0xFE01;
constexpr uint16_t STATE_CHAR_UUID = 0xFE02;
constexpr uint16_t TIME_CHAR_UUID = 0xFE03;
constexpr uint16_t TURN_CHAR_UUID = 0xFE04;
constexpr uint16_t ETA_CHAR_UUID = 0xFE05;
constexpr uint16_t LANES_CHAR_UUID = 0xFE06;
constexpr uint16_t WIFI_CHAR_UUID = 0xFE07;
constexpr uint16_t WIFI_STATUS_CHAR_UUID = 0xFE08;
constexpr uint16_t REMOTE_INPUT_CHAR_UUID = 0xFE09;
/* Separate characteristic: two characteristics cannot share a UUID, and the
 * phone needs to subscribe to the target description. */
constexpr uint16_t INPUT_TARGET_CHAR_UUID = 0xFE0A;
/* Network picker: the phone asks the watch to scan and reads the results back,
 * so every row offered is a network this radio can actually join. */
constexpr uint16_t WIFI_SCAN_CHAR_UUID = 0xFE0B;
/* Which network the watch is actually on. Read-only: the phone asks once per
 * connection so it can name the network instead of guessing from what it sent. */
constexpr uint16_t WIFI_SSID_CHAR_UUID = 0xFE0C;
/* Open an app by name. Write-only and encrypted: the phone starts NavWatch
 * when navigation begins, so the driver does not have to tap the launcher. */
constexpr uint16_t APP_OPEN_CHAR_UUID = 0xFE0D;
/* Watch -> phone control events. Notify-only: byte 1 = "stop navigation", so a
 * long press on the watch ends the trip on the phone instead of leaving it
 * running in a pocket. */
constexpr uint16_t NAV_CONTROL_CHAR_UUID = 0xFE0E;
/* Phone -> watch navigation command. Write-only, encrypted; byte 1 means "end
 * navigation and go back to the watch face". */
constexpr uint16_t NAV_COMMAND_CHAR_UUID = 0xFE0F;
/* Phone notification mirror. Encrypted write, because notification text is as
 * private as the Wi-Fi password carried on FE07. */
constexpr uint16_t NOTIFY_CHAR_UUID = 0xFE10;
/* Notification icon, written immediately before the FE10 it belongs to. 72 bytes
 * of 1-bit mask, which fits one ATT write at the negotiated MTU. */
constexpr uint16_t NOTIFY_ICON_CHAR_UUID = 0xFE11;
/* Audio upload to the phone: the watch notifies WAV bytes on FE12 and the phone
 * acknowledges/aborts on FE13. Live streaming is deliberately not attempted —
 * 24 kHz stereo is 96 KB/s and this link is tuned for battery. See
 * ble_time_svc_audio_* below. */
constexpr uint16_t AUDIO_UPLOAD_CHAR_UUID = 0xFE12;
constexpr uint16_t AUDIO_CTL_CHAR_UUID = 0xFE13;
/* Card dismissal: watch tells the phone a notification was swiped away, so the
 * shade loses it too. Notify-only, watch -> phone. */
constexpr uint16_t NOTIFY_DISMISS_CHAR_UUID = 0xFE14;
constexpr int64_t MIN_EPOCH = 1700000000LL;  // 2023-11-14

ble_uuid16_t s_service_uuid = {{BLE_UUID_TYPE_16}, SERVICE_UUID};
ble_uuid16_t s_route_char_uuid = {{BLE_UUID_TYPE_16}, ROUTE_CHAR_UUID};
ble_uuid16_t s_state_char_uuid = {{BLE_UUID_TYPE_16}, STATE_CHAR_UUID};
ble_uuid16_t s_time_char_uuid = {{BLE_UUID_TYPE_16}, TIME_CHAR_UUID};
ble_uuid16_t s_turn_char_uuid = {{BLE_UUID_TYPE_16}, TURN_CHAR_UUID};
ble_uuid16_t s_eta_char_uuid = {{BLE_UUID_TYPE_16}, ETA_CHAR_UUID};
ble_uuid16_t s_lanes_char_uuid = {{BLE_UUID_TYPE_16}, LANES_CHAR_UUID};
ble_uuid16_t s_wifi_char_uuid = {{BLE_UUID_TYPE_16}, WIFI_CHAR_UUID};
ble_uuid16_t s_wifi_status_char_uuid = {{BLE_UUID_TYPE_16}, WIFI_STATUS_CHAR_UUID};
ble_uuid16_t s_remote_input_char_uuid = {{BLE_UUID_TYPE_16}, REMOTE_INPUT_CHAR_UUID};
ble_uuid16_t s_input_target_char_uuid = {{BLE_UUID_TYPE_16}, INPUT_TARGET_CHAR_UUID};
ble_uuid16_t s_wifi_scan_char_uuid = {{BLE_UUID_TYPE_16}, WIFI_SCAN_CHAR_UUID};
ble_uuid16_t s_wifi_ssid_char_uuid = {{BLE_UUID_TYPE_16}, WIFI_SSID_CHAR_UUID};
ble_uuid16_t s_app_open_char_uuid = {{BLE_UUID_TYPE_16}, APP_OPEN_CHAR_UUID};
ble_uuid16_t s_nav_control_char_uuid = {{BLE_UUID_TYPE_16}, NAV_CONTROL_CHAR_UUID};
ble_uuid16_t s_nav_command_char_uuid = {{BLE_UUID_TYPE_16}, NAV_COMMAND_CHAR_UUID};
ble_uuid16_t s_notify_char_uuid = {{BLE_UUID_TYPE_16}, NOTIFY_CHAR_UUID};
ble_uuid16_t s_notify_icon_char_uuid = {{BLE_UUID_TYPE_16}, NOTIFY_ICON_CHAR_UUID};
ble_uuid16_t s_audio_upload_char_uuid = {{BLE_UUID_TYPE_16}, AUDIO_UPLOAD_CHAR_UUID};
ble_uuid16_t s_audio_ctl_char_uuid = {{BLE_UUID_TYPE_16}, AUDIO_CTL_CHAR_UUID};
ble_uuid16_t s_notify_dismiss_char_uuid = {{BLE_UUID_TYPE_16}, NOTIFY_DISMISS_CHAR_UUID};
/* 20 characteristics (indices 0..19) plus the all-zero NULL terminator NimBLE
 * walks until: 21 slots. Getting this off by one makes NimBLE read a garbage
 * uuid pointer at ble_gatts_start, which is a boot-time crash, not a warning. */
ble_gatt_chr_def s_time_chars[21] = {};
ble_gatt_svc_def s_services[2] = {};
uint8_t s_own_addr_type = 0;
uint16_t s_route_val_handle = 0;
uint16_t s_wifi_status_val_handle = 0;
uint16_t s_input_target_val_handle = 0;
uint16_t s_wifi_scan_val_handle = 0;
uint16_t s_wifi_ssid_val_handle = 0;
uint16_t s_nav_control_val_handle = 0;
uint16_t s_audio_upload_val_handle = 0;
uint16_t s_notify_dismiss_val_handle = 0;
/* Audio transfer state. Owned by the LVGL task, which is the only producer of
 * AUDIO_UPLOAD frames; the BLE task only sets the control flag. */
portMUX_TYPE s_audio_mux = portMUX_INITIALIZER_UNLOCKED;
bool s_audio_running = false;
/* One frame buffer, reused for every chunk. 256 bytes covers an ATT payload at
 * the 256-byte MTU this project negotiates (CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU),
 * and static storage avoids a heap alloc per 240 bytes of audio. */
uint8_t s_audio_frame[256];
/* Set on the BLE task, consumed by the LVGL poll in main.cpp. */
portMUX_TYPE s_nav_cmd_mux = portMUX_INITIALIZER_UNLOCKED;
uint8_t s_nav_cmd_pending = 0;

/* Mirrored notifications. Parsed on the BLE host task into bounded fields so the
 * UI task never has to walk an ATT buffer.
 *
 * A ring buffer, not a single slot: the face shows a scrollable list, so a burst
 * of notifications must survive until it is read. The UI poll drains it ~4 Hz,
 * but two writes inside one poll interval would otherwise overwrite each other.
 * Kept in internal RAM because it is written under a spinlock; PSRAM must not be
 * touched inside a critical section while flash is being written. */
constexpr size_t NOTIFY_QUEUE_LEN = 16;
constexpr size_t NOTIFY_ICON_BYTES = 72;  // 24 x 24, 1 bit per pixel
struct NotifyEntry {
    uint32_t key;      // stable id from the phone; identifies a card
    uint8_t op;        // NOTIFY_OP_* (upsert / remove / clear)
    char app[BLE_TIME_SVC_NOTIFY_APP_MAX + 1];
    char title[BLE_TIME_SVC_NOTIFY_TITLE_MAX + 1];
    char text[BLE_TIME_SVC_NOTIFY_TEXT_MAX + 1];
    uint8_t has_icon;
    uint8_t icon[NOTIFY_ICON_BYTES];
};
portMUX_TYPE s_notify_msg_mux = portMUX_INITIALIZER_UNLOCKED;
NotifyEntry s_notify_queue[NOTIFY_QUEUE_LEN];
size_t s_notify_head = 0;   // next slot to write
size_t s_notify_tail = 0;   // next slot to read
size_t s_notify_count = 0;

/* Icon written on FE11, waiting for the FE10 that follows it. Kept under the same
 * lock as the queue. Cleared on use and on disconnect, so a failed text write can
 * never attach a stale icon to a later notification. */
uint8_t s_pending_icon[NOTIFY_ICON_BYTES];
bool s_pending_icon_valid = false;

/* Last value notified on FE08/FE0A, served back on read. NimBLE requires an
 * access callback on every characteristic, even a notify-only one, so these
 * exist for the framework as much as for the client. */
uint8_t s_wifi_status_value = 0;
uint8_t s_input_target_value[3 + 64];
uint16_t s_input_target_len = 0;
portMUX_TYPE s_notify_mux = portMUX_INITIALIZER_UNLOCKED;
uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
bool s_adv_enabled = true;

/* Advertising interval, in 0.625 ms units. Lit: 500 ms, which a phone finds in
 * about a second. Dark: 2 s, because every advertising event is a radio wake
 * that cuts a light-sleep episode short -- measured on this board as sleep
 * residency 84% -> 92% when the radio went quiet entirely. Slowing the
 * interval keeps the phone able to reach the watch (no notifications lost)
 * for most of that gain. A live connection has its own lit and dark profiles,
 * see apply_link_params(). */
constexpr uint16_t ADV_ITVL_LIT = 800;
constexpr uint16_t ADV_ITVL_DARK = 3200;
bool s_screen_on = true;

/* A live connection while the screen is dark: nothing on the watch is waiting
 * on the phone, so the link can be slower than the lit 120-200 ms profile. A
 * notification still arrives within about a second and a half. 0 in Kconfig
 * keeps the lit profile all the time. */
#ifndef CONFIG_WATCH_BLE_DARK_INTERVAL_MS
#define CONFIG_WATCH_BLE_DARK_INTERVAL_MS 450
#endif
constexpr uint32_t BLE_DARK_INTERVAL_MS = CONFIG_WATCH_BLE_DARK_INTERVAL_MS;

/* Passkey for pairing. Written on the BLE host task, read by the UI timer in
 * main.cpp; 0 means "nothing to show". */
portMUX_TYPE s_passkey_mux = portMUX_INITIALIZER_UNLOCKED;
uint32_t s_passkey;

/* Cached "a phone is bonded" flag for the Settings page. Refreshed on the host
 * task (at sync, connect, and after pairing) so the UI never touches the bond
 * store from the LVGL task. */
bool s_has_bond = false;

/* Radio control requested by the UI. ble_gap_* and the bond store are only safe
 * on the NimBLE host task, so the Settings page posts work here instead of
 * calling them from LVGL. */
enum RadioRequest : uint8_t {
    RADIO_NONE = 0,
    RADIO_ENABLE,
    RADIO_DISABLE,
    RADIO_FORGET_BONDS,
    RADIO_ADV_INTERVAL,
    /* Audio transfer wants a fast link; everything else wants the slow one. */
    RADIO_LINK_FAST,
    RADIO_LINK_SLOW,
};
RadioRequest s_radio_request = RADIO_NONE;
portMUX_TYPE s_radio_mux = portMUX_INITIALIZER_UNLOCKED;
struct ble_npl_event s_radio_event;
bool s_radio_event_ready = false;

int time_char_access(uint16_t conn_handle, uint16_t attr_handle,
                     struct ble_gatt_access_ctxt *ctxt, void *arg);

void notify_route_status(uint8_t status)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&status, 1);
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_route_val_handle, om);
    }
}

int route_char_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (attr_handle != s_route_val_handle) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        uint8_t buf[256];
        const int n = navwatch_link_route_read(ctxt->offset, buf, sizeof(buf));
        if (n < 0) {
            return BLE_ATT_ERR_INVALID_OFFSET;
        }
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    // 512 covers the longest single ATT value NimBLE delivers.
    static uint8_t chunk[512];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, chunk, sizeof(chunk), &len) != 0 || len == 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    const int status = navwatch_link_route_chunk(chunk, len);
    if (status >= 0) {
        notify_route_status(static_cast<uint8_t>(status));
    }
    return 0;
}

int state_char_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[NAVWATCH_STATE_LEN];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0 || len != NAVWATCH_STATE_LEN) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    navwatch_link_push_state(buf, len, esp_timer_get_time());
    return 0;
}

int turn_char_access(uint16_t conn_handle, uint16_t attr_handle,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[NAVWATCH_TURN_LEN];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!navwatch_link_push_turn(buf, len)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return 0;
}

int eta_char_access(uint16_t conn_handle, uint16_t attr_handle,
                    struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[NAVWATCH_ETA_LEN];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!navwatch_link_push_eta(buf, len)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return 0;
}

int lanes_char_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[NAVWATCH_LANES_LEN];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!navwatch_link_push_lanes(buf, len)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return 0;
}

int wifi_char_access(uint16_t conn_handle, uint16_t attr_handle,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[WIFI_PROV_MAX_LEN + 1];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    /* Validation happens here, on the host task, so a malformed write is
     * rejected in the ATT response rather than silently dropped later. */
    if (wifi_prov_submit(buf, len) != WIFI_PROV_ACCEPTED) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return 0;
}

int wifi_status_char_access(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    /* A read answers "is it connected right now", not "what did the last
     * provisioning attempt do". The cached byte is per boot, so a phone that
     * reconnects after a reboot would otherwise show the stale 0 (accepted)
     * forever. Notifications keep their richer meaning. */
    uint8_t value = 0;
    brookesia::system_status::Snapshot snap;
    if (brookesia::system_status::get_snapshot(snap) && snap.wifi_connected) {
        value = WIFI_PROV_CONNECTED;
    }
    return os_mbuf_append(ctxt->om, &value, 1) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

int input_target_char_access(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t copy[sizeof(s_input_target_value)];
    portENTER_CRITICAL(&s_notify_mux);
    const uint16_t len = s_input_target_len;
    memcpy(copy, s_input_target_value, len);
    portEXIT_CRITICAL(&s_notify_mux);
    if (len == 0) {
        return 0;
    }
    return os_mbuf_append(ctxt->om, copy, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void notify_wifi_status()
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    const int status = wifi_prov_take_status();
    if (status < 0) {
        return;
    }
    const uint8_t value = static_cast<uint8_t>(status);
    portENTER_CRITICAL(&s_notify_mux);
    s_wifi_status_value = value;
    portEXIT_CRITICAL(&s_notify_mux);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&value, 1);
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_wifi_status_val_handle, om);
    }
}

/* Announces a finished scan with its 3-byte header. The phone then reads the
 * full payload; the header fits a default MTU, so it arrives even before an
 * MTU exchange. */
void notify_wifi_scan()
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    const int status = wifi_prov_take_scan_status();
    if (status < 0) {
        return;
    }
    uint8_t header[WIFI_PROV_SCAN_HEADER_LEN] = { static_cast<uint8_t>(status), 0, 0 };
    /* Only a successful scan has a stored header. On busy/failed the cached one
     * describes the previous scan, so it must not be reused or the phone would
     * treat a failure as a fresh list. */
    if (status == WIFI_PROV_SCAN_READY) {
        (void)wifi_prov_scan_header(header);
        header[0] = WIFI_PROV_SCAN_READY;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(header, sizeof(header));
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_wifi_scan_val_handle, om);
    }
}

int remote_input_char_access(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[REMOTE_INPUT_MAX_TEXT + 2];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!remote_input_push(buf, len)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return 0;
}

/* Pushes the current target description to the phone whenever a field opens or
 * closes, so the companion can show (or hide) its text box. Runs on the BLE
 * task; copies data only. */
void notify_input_target(bool active, const char *hint)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_input_target_val_handle == 0) {
        return;
    }
    bool masked = false;
    bool ignored = false;
    char hint_copy[REMOTE_INPUT_MAX_HINT + 1] = {};
    remote_input_get_target(&ignored, &masked, hint_copy, sizeof(hint_copy));

    const size_t hint_len = strnlen(hint_copy, REMOTE_INPUT_MAX_HINT);
    uint8_t payload[3 + REMOTE_INPUT_MAX_HINT];
    payload[0] = active ? 1 : 0;
    payload[1] = masked ? 1 : 0;
    payload[2] = (uint8_t)hint_len;
    memcpy(payload + 3, hint_copy, hint_len);

    portENTER_CRITICAL(&s_notify_mux);
    memcpy(s_input_target_value, payload, 3 + hint_len);
    s_input_target_len = (uint16_t)(3 + hint_len);
    portEXIT_CRITICAL(&s_notify_mux);

    struct os_mbuf *om = ble_hs_mbuf_from_flat(payload, 3 + hint_len);
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_input_target_val_handle, om);
    }
}

/* Network picker. A 1-byte write asks for a scan; reads return the payload
 * built by the provisioning worker, and a notify announces completion so the
 * phone knows when to fetch it. */
int wifi_scan_char_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        /* One buffer big enough for the whole payload. A short response tells
         * the client the value ended there, so capping this below the payload
         * silently truncates the network list. NimBLE splits the rest into
         * blob reads when the ATT MTU is smaller. */
        static uint8_t buf[WIFI_PROV_SCAN_PAYLOAD_MAX];
        const int n = wifi_prov_scan_read(ctxt->offset, buf, sizeof(buf));
        if (n < 0) {
            return BLE_ATT_ERR_INVALID_OFFSET;
        }
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t request = 0;
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, &request, sizeof(request), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (wifi_prov_request_scan() != WIFI_PROV_ACCEPTED) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

/* Associated SSID as [u8 length][SSID], so the phone can name the network the
 * watch is on. Empty when not associated. */
int wifi_ssid_char_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t payload[1 + 32] = {};
    uint8_t len = 0;
    brookesia::system_status::Snapshot snap;
    if (brookesia::system_status::get_snapshot(snap) && snap.wifi_connected) {
        len = static_cast<uint8_t>(strnlen(snap.wifi_ssid, sizeof(snap.wifi_ssid) - 1));
        memcpy(payload + 1, snap.wifi_ssid, len);
    }
    payload[0] = len;
    return os_mbuf_append(ctxt->om, payload, 1 + len) == 0
           ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* A pending "open this app" request, set on the BLE host task and consumed by
 * the LVGL task through ble_time_svc_take_app_open(). The host task must not
 * touch the UI: app_router_open re-enters the app manager. */
char s_app_open_name[BLE_TIME_SVC_APP_NAME_MAX + 1];
bool s_app_open_pending = false;
portMUX_TYPE s_app_open_mux = portMUX_INITIALIZER_UNLOCKED;

/* Last control byte notified on FE0E, served back on read. */
uint8_t s_nav_control_value = 0;

int nav_control_char_access(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t value = 0;
    portENTER_CRITICAL(&s_notify_mux);
    value = s_nav_control_value;
    portEXIT_CRITICAL(&s_notify_mux);
    return os_mbuf_append(ctxt->om, &value, 1) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* Phone -> watch: end navigation and go home. Recorded here and applied by the
 * LVGL poll, because leaving an app must not run on the BLE host task. */
int nav_command_char_access(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t cmd = 0;
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, &cmd, sizeof(cmd), &len) != 0 || len != 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    portENTER_CRITICAL(&s_nav_cmd_mux);
    s_nav_cmd_pending = cmd;
    portEXIT_CRITICAL(&s_nav_cmd_mux);
    ESP_LOGI(TAG, "Nav command from phone: %u", cmd);
    return 0;
}

/* Consumed by the LVGL poll in main.cpp. Returns 0 when nothing is pending.
 * Defined outside the anonymous namespace below, because main.cpp links to it. */
}  // namespace

/* Defined next to the radio event handler at the bottom of this file. Declared
 * here because the audio link-parameter helpers above need it, and it takes the
 * file-local RadioRequest enum. */
void post_radio_request(RadioRequest request);

uint8_t ble_time_svc_take_nav_command(void)
{
    uint8_t cmd = 0;
    portENTER_CRITICAL(&s_nav_cmd_mux);
    cmd = s_nav_cmd_pending;
    s_nav_cmd_pending = 0;
    portEXIT_CRITICAL(&s_nav_cmd_mux);
    return cmd;
}

bool ble_time_svc_take_notification(char *app, size_t app_cap,
                                    char *title, size_t title_cap,
                                    char *text, size_t text_cap,
                                    uint8_t *icon, size_t icon_cap,
                                    bool *has_icon,
                                    uint8_t *op, uint32_t *key)
{
    if (icon != nullptr && icon_cap < BLE_TIME_SVC_NOTIFY_ICON_MAX) {
        return false;
    }
    if (app == nullptr || title == nullptr || text == nullptr || app_cap == 0 ||
            title_cap == 0 || text_cap == 0) {
        return false;
    }
    bool have = false;
    portENTER_CRITICAL(&s_notify_msg_mux);
    if (s_notify_count > 0) {
        const NotifyEntry &slot = s_notify_queue[s_notify_tail];
        // Bounded copy; the stored strings are already NUL-terminated.
        strncpy(app, slot.app, app_cap - 1);
        app[app_cap - 1] = '\0';
        strncpy(title, slot.title, title_cap - 1);
        title[title_cap - 1] = '\0';
        strncpy(text, slot.text, text_cap - 1);
        text[text_cap - 1] = '\0';
        if (icon != nullptr) {
            memcpy(icon, slot.icon, BLE_TIME_SVC_NOTIFY_ICON_MAX);
        }
        if (has_icon != nullptr) {
            *has_icon = slot.has_icon != 0;
        }
        if (op != nullptr) {
            *op = slot.op;
        }
        if (key != nullptr) {
            *key = slot.key;
        }
        s_notify_tail = (s_notify_tail + 1) % NOTIFY_QUEUE_LEN;
        --s_notify_count;
        have = true;
    }
    portEXIT_CRITICAL(&s_notify_msg_mux);
    return have;
}

int audio_ctl_char_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t command = 0;
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, &command, sizeof(command), &len) != 0 || len != 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    ble_time_svc_audio_control(command);
    return 0;
}

int audio_upload_char_access(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    /* Notify-only: reading the characteristic would let a client poll for bytes
     * the transfer loop has not produced. */
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

int notify_dismiss_char_access(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    /* Notify-only: this is the watch telling the phone a card was swiped. */
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

/* Request the connection parameters the link normally uses. The 120-200 ms /
 * latency-4 profile is what keeps the radio from ruining idle battery, so every
 * return path from a transfer goes back through this. Posted to the host task:
 * ble_gap_* is not safe from another task's context. */
static void request_slow_link_params(uint16_t conn_handle)
{
    (void)conn_handle;
    post_radio_request(RADIO_LINK_SLOW);
}

/* A file transfer wants the opposite: short intervals and no slave latency.
 * 12 = 15 ms, the smallest interval the spec allows for this profile. */
static void request_fast_link_params(uint16_t conn_handle)
{
    (void)conn_handle;
    post_radio_request(RADIO_LINK_FAST);
}

/* Host task: actually apply the link parameters. */
static void apply_link_params(bool fast)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    struct ble_gap_upd_params params = {};
    const bool dark = !fast && !s_screen_on && BLE_DARK_INTERVAL_MS > 200;
    if (fast) {
        params.itvl_min = 12;   // 15 ms
        params.itvl_max = 24;   // 30 ms
        params.latency = 0;
        params.supervision_timeout = 400;  // 4 s
    } else if (dark) {
        /* Units of 1.25 ms. Latency 2 keeps (1 + latency) * interval under the
         * 2 s that iOS accepts, and the 6 s supervision timeout stays above
         * three times that. */
        uint32_t itvl_max = (BLE_DARK_INTERVAL_MS * 4U) / 5U;
        if (itvl_max > 533U) {
            itvl_max = 533U;  // 666 ms, the most that fits the limits above
        }
        params.itvl_max = static_cast<uint16_t>(itvl_max);
        params.itvl_min = static_cast<uint16_t>((itvl_max * 3U) / 4U);
        params.latency = 2;
        params.supervision_timeout = 600;  // 6 s
    } else {
        params.itvl_min = 96;   // 120 ms
        params.itvl_max = 160;  // 200 ms
        params.latency = 4;
        params.supervision_timeout = 400;  // 4 s
    }
    const int rc = ble_gap_update_params(s_conn_handle, &params);
    if (rc != 0) {
        ESP_LOGW(TAG, "Link parameter update (%s) failed: %d",
                 fast ? "fast" : "slow", rc);
    } else {
        ESP_LOGI(TAG, "Link set to %s (%u-%u ms, latency %u)",
                 fast ? "fast, for audio transfer" :
                 (dark ? "dark, screen off" : "slow, battery profile"),
                 static_cast<unsigned>(params.itvl_min * 5 / 4),
                 static_cast<unsigned>(params.itvl_max * 5 / 4),
                 static_cast<unsigned>(params.latency));
    }
}

void ble_time_svc_audio_control(uint8_t command)
{
    portENTER_CRITICAL(&s_audio_mux);
    const bool was_running = s_audio_running;
    if (command == 1) {
        s_audio_running = true;
    } else {
        s_audio_running = false;
    }
    portEXIT_CRITICAL(&s_audio_mux);

    if (command == 1 && !was_running) {
        request_fast_link_params(s_conn_handle);
    } else if (command != 1 && was_running) {
        /* The phone ended or aborted the transfer: hand the radio back. */
        request_slow_link_params(s_conn_handle);
    }
}

bool ble_time_svc_audio_active(void)
{
    portENTER_CRITICAL(&s_audio_mux);
    const bool running = s_audio_running;
    portEXIT_CRITICAL(&s_audio_mux);
    return running && s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

bool ble_time_svc_audio_reserve(uint8_t **buf, size_t *cap)
{
    if (buf == nullptr || cap == nullptr) {
        return false;
    }
    if (!ble_time_svc_audio_active()) {
        return false;
    }
    /* One buffer per frame, sized to the negotiated MTU minus the ATT header.
     * NimBLE refuses an oversized mbuf, so guessing high just drops frames. */
    const uint16_t mtu = ble_att_mtu(s_conn_handle);
    const size_t payload = (mtu > 3) ? static_cast<size_t>(mtu - 3) : 20;
    *buf = s_audio_frame;
    *cap = payload < sizeof(s_audio_frame) ? payload : sizeof(s_audio_frame);
    return true;
}

bool ble_time_svc_audio_push(size_t len)
{
    if (len == 0 || len > sizeof(s_audio_frame)) {
        return false;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(s_audio_frame, static_cast<uint16_t>(len));
    if (om == nullptr) {
        /* No mbuf: the phone is not draining fast enough. The caller retries
         * after a short delay rather than dropping the chunk. */
        return false;
    }
    const int rc = ble_gatts_notify_custom(s_conn_handle, s_audio_upload_val_handle, om);
    return rc == 0;
}

void ble_time_svc_audio_done(size_t sent)
{
    portENTER_CRITICAL(&s_audio_mux);
    s_audio_running = false;
    portEXIT_CRITICAL(&s_audio_mux);
    ESP_LOGI(TAG, "Audio upload finished: %u bytes", static_cast<unsigned>(sent));
    request_slow_link_params(s_conn_handle);
}

void ble_time_svc_audio_abort(void)
{
    portENTER_CRITICAL(&s_audio_mux);
    const bool was_running = s_audio_running;
    s_audio_running = false;
    portEXIT_CRITICAL(&s_audio_mux);
    if (was_running) {
        ESP_LOGW(TAG, "Audio upload aborted");
        request_slow_link_params(s_conn_handle);
    }
}

/* The watch telling the phone a notification was dismissed on the wrist.
 * Keyed by the u32 the phone sent, so the phone can map it back to the
 * StatusBarNotification key cancelNotification() needs. */
void ble_time_svc_notify_dismiss(uint32_t key)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    uint8_t buf[4] = {
        static_cast<uint8_t>(key & 0xFF),
        static_cast<uint8_t>((key >> 8) & 0xFF),
        static_cast<uint8_t>((key >> 16) & 0xFF),
        static_cast<uint8_t>((key >> 24) & 0xFF),
    };
    struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, sizeof(buf));
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_notify_dismiss_val_handle, om);
    }
}

namespace {

/* Forwards a watch-side stop gesture to the phone. Called from the LVGL poll,
 * because a notify must not run on the UI task. */
void notify_nav_control(uint8_t event)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    portENTER_CRITICAL(&s_notify_mux);
    s_nav_control_value = event;
    portEXIT_CRITICAL(&s_notify_mux);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&event, 1);
    if (om != nullptr) {
        (void)ble_gatts_notify_custom(s_conn_handle, s_nav_control_val_handle, om);
    }
}

int app_open_char_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[1 + BLE_TIME_SVC_APP_NAME_MAX];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0 || len < 2) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    /* [u8 length][name]: the length byte must agree with the write, so a
     * truncated name is rejected instead of opening a prefix. */
    const uint8_t name_len = buf[0];
    if (name_len == 0 || len != 1u + name_len) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    portENTER_CRITICAL(&s_app_open_mux);
    memcpy(s_app_open_name, buf + 1, name_len);
    s_app_open_name[name_len] = '\0';
    s_app_open_pending = true;
    portEXIT_CRITICAL(&s_app_open_mux);
    ESP_LOGI(TAG, "App open requested: %s", s_app_open_name);
    return 0;
}

/* Phone -> watch notification icon, written immediately before its FE10 text.
 * 72 bytes of 1-bit mask (24 x 24), so it arrives in a single write. */
int notify_icon_char_access(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[NOTIFY_ICON_BYTES];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0 ||
            len != NOTIFY_ICON_BYTES) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    portENTER_CRITICAL(&s_notify_msg_mux);
    memcpy(s_pending_icon, buf, sizeof(s_pending_icon));
    s_pending_icon_valid = true;
    portEXIT_CRITICAL(&s_notify_msg_mux);
    return 0;
}

/* Phone -> watch notification mirror: [appLen][app][titleLen][title][textLen][text].
 * Parsed here on the BLE host task into fixed buffers, so the LVGL task only
 * copies strings. Malformed input is rejected rather than half-rendered. */
int notify_char_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    static uint8_t buf[1 + 4 + 3 + BLE_TIME_SVC_NOTIFY_APP_MAX +
                        BLE_TIME_SVC_NOTIFY_TITLE_MAX + BLE_TIME_SVC_NOTIFY_TEXT_MAX];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len) != 0 || len < 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    /* Payload is op-prefixed, so one characteristic carries a post, an update
     * and a dismissal. See WatchProtocol.encodeNotification(). */
    const uint8_t op = buf[0];
    char app[BLE_TIME_SVC_NOTIFY_APP_MAX + 1] = {};
    char title[BLE_TIME_SVC_NOTIFY_TITLE_MAX + 1] = {};
    char text[BLE_TIME_SVC_NOTIFY_TEXT_MAX + 1] = {};
    uint32_t key = 0;

    if (op == 2) {
        /* clear: the whole card list is being replaced. */
        if (len != 1) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
    } else {
        if (len < 5) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        key = static_cast<uint32_t>(buf[1]) |
              (static_cast<uint32_t>(buf[2]) << 8) |
              (static_cast<uint32_t>(buf[3]) << 16) |
              (static_cast<uint32_t>(buf[4]) << 24);
        if (op == 0) {
            /* upsert: app, title, text follow the key. */
            size_t at = 5;
            struct Field {
                char *dst;
                size_t cap;
            };
            const Field fields[3] = {
                {app, BLE_TIME_SVC_NOTIFY_APP_MAX},
                {title, BLE_TIME_SVC_NOTIFY_TITLE_MAX},
                {text, BLE_TIME_SVC_NOTIFY_TEXT_MAX},
            };
            for (const Field &field : fields) {
                if (at >= len) {
                    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
                }
                const size_t field_len = buf[at++];
                if (field_len > field.cap || at + field_len > len) {
                    return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
                }
                memcpy(field.dst, buf + at, field_len);
                field.dst[field_len] = '\0';
                at += field_len;
            }
            if (at != len) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
        } else if (op == 1) {
            /* remove: key only. */
            if (len != 5) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
        } else {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
    }

    portENTER_CRITICAL(&s_notify_msg_mux);
    /* Oldest is dropped when the ring is full: the newest message is the one
     * worth keeping. */
    NotifyEntry &slot = s_notify_queue[s_notify_head];
    memset(&slot, 0, sizeof(slot));
    slot.op = op;
    slot.key = key;
    memcpy(slot.app, app, sizeof(slot.app));
    memcpy(slot.title, title, sizeof(slot.title));
    memcpy(slot.text, text, sizeof(slot.text));
    /* The icon write precedes its text, so it is attached here and consumed: a
     * later notification cannot inherit it. Only an upsert can carry one. */
    slot.has_icon = (op == 0 && s_pending_icon_valid) ? 1 : 0;
    if (op == 0 && s_pending_icon_valid) {
        memcpy(slot.icon, s_pending_icon, sizeof(slot.icon));
    }
    s_pending_icon_valid = false;
    s_notify_head = (s_notify_head + 1) % NOTIFY_QUEUE_LEN;
    if (s_notify_count == NOTIFY_QUEUE_LEN) {
        s_notify_tail = (s_notify_tail + 1) % NOTIFY_QUEUE_LEN;
    } else {
        ++s_notify_count;
    }
    portEXIT_CRITICAL(&s_notify_msg_mux);
    /* Logged after the copy so the icon state is the one actually attached, and
     * text length distinguishes a real body from one the phone sent empty. */
    ESP_LOGI(TAG, "Notification op=%u key=%08lx from %s: %s (icon=%d, text=%u)",
             static_cast<unsigned>(op), static_cast<unsigned long>(key), app, title,
             static_cast<int>(slot.has_icon), static_cast<unsigned>(strlen(text)));
    return 0;
}

void build_gatt_table()
{
    memset(s_time_chars, 0, sizeof(s_time_chars));
    s_time_chars[0].uuid = &s_route_char_uuid.u;
    s_time_chars[0].access_cb = route_char_access;
    s_time_chars[0].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY;
    s_time_chars[0].val_handle = &s_route_val_handle;
    s_time_chars[1].uuid = &s_state_char_uuid.u;
    s_time_chars[1].access_cb = state_char_access;
    s_time_chars[1].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;
    s_time_chars[2].uuid = &s_time_char_uuid.u;
    s_time_chars[2].access_cb = time_char_access;
    s_time_chars[2].flags = BLE_GATT_CHR_F_WRITE;
    s_time_chars[3].uuid = &s_turn_char_uuid.u;
    s_time_chars[3].access_cb = turn_char_access;
    s_time_chars[3].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;
    s_time_chars[4].uuid = &s_eta_char_uuid.u;
    s_time_chars[4].access_cb = eta_char_access;
    s_time_chars[4].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;
    s_time_chars[5].uuid = &s_lanes_char_uuid.u;
    s_time_chars[5].access_cb = lanes_char_access;
    s_time_chars[5].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;
    /* Wi-Fi credentials need an authenticated, encrypted link: an unpaired
     * write fails, which is what makes Android start pairing. */
    s_time_chars[6].uuid = &s_wifi_char_uuid.u;
    s_time_chars[6].access_cb = wifi_char_access;
    s_time_chars[6].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                            BLE_GATT_CHR_F_WRITE_AUTHEN;
    s_time_chars[7].uuid = &s_wifi_status_char_uuid.u;
    s_time_chars[7].access_cb = wifi_status_char_access;
    /* READ_ENC alone is only a security requirement; NimBLE sets the READ
     * property from BLE_GATT_CHR_F_READ, so both are needed or clients see a
     * characteristic that cannot be read. */
    s_time_chars[7].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY |
                            BLE_GATT_CHR_F_READ_ENC;
    s_time_chars[7].val_handle = &s_wifi_status_val_handle;
    s_time_chars[8].uuid = &s_remote_input_char_uuid.u;
    s_time_chars[8].access_cb = remote_input_char_access;
    s_time_chars[8].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                            BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Target description (which field is open) is its own notify. */
    s_time_chars[9].uuid = &s_input_target_char_uuid.u;
    s_time_chars[9].access_cb = input_target_char_access;
    s_time_chars[9].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY |
                            BLE_GATT_CHR_F_READ_ENC;
    s_time_chars[9].val_handle = &s_input_target_val_handle;
    /* Scan results are network names, so reading them needs the same
     * encrypted link as the credentials themselves. */
    s_time_chars[10].uuid = &s_wifi_scan_char_uuid.u;
    s_time_chars[10].access_cb = wifi_scan_char_access;
    s_time_chars[10].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN | BLE_GATT_CHR_F_READ |
                             BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY;
    s_time_chars[10].val_handle = &s_wifi_scan_val_handle;
    s_time_chars[11].uuid = &s_wifi_ssid_char_uuid.u;
    s_time_chars[11].access_cb = wifi_ssid_char_access;
    s_time_chars[11].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC;
    s_time_chars[11].val_handle = &s_wifi_ssid_val_handle;
    /* Opening an app is a remote action, so it needs the authenticated link
     * the credentials use rather than a plain write. */
    s_time_chars[12].uuid = &s_app_open_char_uuid.u;
    s_time_chars[12].access_cb = app_open_char_access;
    s_time_chars[12].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Watch-side stop: notify only, and readable so the phone sees the last
     * value after subscribing. */
    s_time_chars[13].uuid = &s_nav_control_char_uuid.u;
    s_time_chars[13].access_cb = nav_control_char_access;
    s_time_chars[13].flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY |
                             BLE_GATT_CHR_F_READ_ENC;
    s_time_chars[13].val_handle = &s_nav_control_val_handle;
    s_time_chars[14].uuid = &s_nav_command_char_uuid.u;
    s_time_chars[14].access_cb = nav_command_char_access;
    s_time_chars[14].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Notifications carry private text, so they need the same authenticated
     * link as the Wi-Fi password. */
    s_time_chars[15].uuid = &s_notify_char_uuid.u;
    s_time_chars[15].access_cb = notify_char_access;
    s_time_chars[15].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Icon mask for the notification that follows. Same privacy as the text,
     * since an icon identifies the app that sent it. */
    s_time_chars[16].uuid = &s_notify_icon_char_uuid.u;
    s_time_chars[16].access_cb = notify_icon_char_access;
    s_time_chars[16].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Recorded audio is as private as a notification, so the same link
     * requirement applies to both directions. */
    s_time_chars[17].uuid = &s_audio_upload_char_uuid.u;
    s_time_chars[17].access_cb = audio_upload_char_access;
    /* NimBLE has no "notify if encrypted" property. Privacy rests on the pair:
     * AAC-encrypted links are the only ones the central keeps, and the phone
     * only subscribes after pairing. */
    s_time_chars[17].flags = BLE_GATT_CHR_F_NOTIFY;
    s_time_chars[17].val_handle = &s_audio_upload_val_handle;
    s_time_chars[18].uuid = &s_audio_ctl_char_uuid.u;
    s_time_chars[18].access_cb = audio_ctl_char_access;
    s_time_chars[18].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                             BLE_GATT_CHR_F_WRITE_AUTHEN;
    /* Card dismissal, watch -> phone. Notify-only, like the audio channel. */
    s_time_chars[19].uuid = &s_notify_dismiss_char_uuid.u;
    s_time_chars[19].access_cb = notify_dismiss_char_access;
    s_time_chars[19].flags = BLE_GATT_CHR_F_NOTIFY;
    s_time_chars[19].val_handle = &s_notify_dismiss_val_handle;

    memset(s_services, 0, sizeof(s_services));
    s_services[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    s_services[0].uuid = &s_service_uuid.u;
    s_services[0].characteristics = s_time_chars;
}

void start_advertising();

/* New 6-digit passkey for this pairing attempt. Display-only IO capability
 * means the phone shows a field and the user types this in, which blocks a
 * silently pairing attacker nearby (Just Works gives no MITM protection). */
void set_new_passkey()
{
    uint32_t key = esp_random() % 1000000u;
    portENTER_CRITICAL(&s_passkey_mux);
    s_passkey = key;
    portEXIT_CRITICAL(&s_passkey_mux);
}

void clear_passkey()
{
    portENTER_CRITICAL(&s_passkey_mux);
    s_passkey = 0;
    portEXIT_CRITICAL(&s_passkey_mux);
}

/* Reads the bond count. Host task only: the store is not reentrant with the
 * pairing code that writes it. */
void refresh_bond_state()
{
    ble_addr_t peers[4];
    int count = 0;
    const int rc = ble_store_util_bonded_peers(peers, &count, 4);
    /* ENOMEM means more peers than the buffer, i.e. definitely bonded. */
    s_has_bond = (rc == 0) ? (count > 0) : (rc == BLE_HS_ENOMEM);
}

int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            start_advertising();
        } else {
            s_conn_handle = event->connect.conn_handle;
            refresh_bond_state();
            /* A watch link is a status channel, not a stream: 120-200 ms with
             * slave latency 4 is plenty for STATE at 1 Hz and lets the radio
             * (and the CPU behind it) sleep between packets. Defaults are
             * usually 30-50 ms, which is pure heat here. */
            /* Same profile as every other return path; the dark variant if
             * the phone connects while the screen is off. */
            apply_link_params(false);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        clear_passkey();
        navwatch_link_reset_upload();
        /* An interrupted audio transfer must not leave the flag set, or the
         * next connect would start in the fast-link state. */
        portENTER_CRITICAL(&s_audio_mux);
        s_audio_running = false;
        portEXIT_CRITICAL(&s_audio_mux);
        /* A half-finished icon must not be attached to a notification arriving
         * after the reconnect. */
        portENTER_CRITICAL(&s_notify_msg_mux);
        s_pending_icon_valid = false;
        portEXIT_CRITICAL(&s_notify_msg_mux);
        ESP_LOGI(TAG, "Central disconnected (reason 0x%02x); re-advertising",
                 event->disconnect.reason);
        refresh_bond_state();
        start_advertising();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        // 0 means pairing/encryption succeeded.
        clear_passkey();
        ESP_LOGI(TAG, "Link encrypted (status %d)", event->enc_change.status);
        refresh_bond_state();
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = {};
            io.action = BLE_SM_IOACT_DISP;
            set_new_passkey();
            portENTER_CRITICAL(&s_passkey_mux);
            io.passkey = s_passkey;
            portEXIT_CRITICAL(&s_passkey_mux);
            const int rc = ble_sm_inject_io(event->passkey.conn_handle, &io);
            /* Also on the serial log: the overlay can time out before the user
             * reads it, and the same code is what support needs to unstick a
             * pairing attempt. */
            ESP_LOGI(TAG, "Pairing passkey %06lu (inject %d)",
                     static_cast<unsigned long>(io.passkey), rc);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone forgot the bond but we still hold it: drop ours and let it
         * pair again, otherwise pairing fails until NVS is wiped. */
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        ESP_LOGI(TAG, "Repeat pairing: stale bond deleted");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

void start_advertising()
{
    if (!s_adv_enabled) {
        return;
    }
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &s_service_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "Adv fields failed: %d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp = {};
    rsp.name = reinterpret_cast<const uint8_t *>(DEVICE_NAME);
    rsp.name_len = strlen(DEVICE_NAME);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGW(TAG, "Scan response failed: %d", rc);
    }

    struct ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    /* 500 ms lit / 2 s dark instead of the stack default (~30 ms). A phone
     * takes under a second longer to find the watch; the radio stops
     * broadcasting ~16-64x less often, which matters on a small pack and
     * keeps light-sleep episodes from being cut short. Units: 0.625 ms. */
    const uint16_t itvl = s_screen_on ? ADV_ITVL_LIT : ADV_ITVL_DARK;
    params.itvl_min = itvl;
    params.itvl_max = itvl;

    rc = ble_gap_adv_start(s_own_addr_type, nullptr, BLE_HS_FOREVER, &params, gap_event, nullptr);
    if (rc != 0) {
        ESP_LOGW(TAG, "Advertising start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "Advertising as %s every %u ms", DEVICE_NAME,
                 static_cast<unsigned>(itvl * 5 / 8));
    }
}

void on_sync()
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "No usable BLE address: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "Address type inference failed: %d", rc);
        return;
    }
    /* Bonds restored from NVS are live before advertising, so the Settings page
     * shows the right state on the first open. */
    refresh_bond_state();
    start_advertising();
}

void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

int time_char_access(uint16_t conn_handle, uint16_t attr_handle,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len != 8 && len != 10) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    uint8_t buf[10] = {};
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), nullptr) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    int64_t epoch = 0;
    memcpy(&epoch, buf, sizeof(epoch));
    if (epoch < MIN_EPOCH) {
        ESP_LOGW(TAG, "Rejected implausible epoch %lld", static_cast<long long>(epoch));
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    struct timeval tv = {};
    tv.tv_sec = static_cast<time_t>(epoch);
    tv.tv_usec = 0;
    if (settimeofday(&tv, nullptr) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (len == 10) {
        int16_t tz_minutes = 0;
        memcpy(&tz_minutes, buf + 8, sizeof(tz_minutes));
        // Round to the nearest whole hour; the Settings page only offers
        // whole-hour offsets.
        const int hours = (tz_minutes >= 0) ? ((tz_minutes + 30) / 60)
                                            : ((tz_minutes - 30) / 60);
        const esp_err_t err = brookesia::time_service::set_timezone_offset_hours(hours);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "TZ %d min out of range; kept UTC%+d", tz_minutes,
                     brookesia::time_service::get_timezone_offset_hours());
        }
    }

    brookesia::time_service::on_time_synced("ble");
    ESP_LOGI(TAG, "Clock set over BLE (len=%u)", len);
    return 0;
}

}  // namespace

/* Host task: applies a radio request posted by the UI. Declared before
 * ble_time_svc_start so the event can be initialised there. */
void radio_event_handler(struct ble_npl_event *event);

esp_err_t ble_time_svc_start(void)
{
#if BLE_OFF_TEST
    ESP_LOGW(TAG, "BLE disabled by BLE_OFF_TEST; light sleep keeps the XTAL off");
    return ESP_OK;
#endif
    navwatch_link_init();
    if (!wifi_prov_start()) {
        ESP_LOGW(TAG, "Wi-Fi provisioning worker unavailable");
    }
    /* Tell the phone when a field opens or closes, so it can show or hide its
     * text box. Runs on the BLE task and only copies data. */
    remote_input_set_target_cb(notify_input_target);
    build_gatt_table();

    int rc = nimble_port_init();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %d", rc);
        return ESP_FAIL;
    }

    ble_svc_gap_init();
    ble_svc_gatt_init();

    rc = ble_gatts_count_cfg(s_services);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_count_cfg failed: %d", rc);
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_services);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_add_svcs failed: %d", rc);
        return ESP_FAIL;
    }

    ble_svc_gap_device_name_set(DEVICE_NAME);

    /* LE Secure Connections, MITM-protected, bonded. The passkey is shown on
     * the watch and typed on the phone (display-only IO). */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_hs_cfg.sync_cb = on_sync;
    /* Restores bonds from NVS so the phone pairs once, not every boot. The
     * store itself is wired up by the port; only the status handler is set. */
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    /* UI radio requests hop to the host task through its default event queue.
     * Registered before the host task starts so nothing can be posted to an
     * uninitialised event. */
    ble_npl_event_init(&s_radio_event, radio_event_handler, nullptr);
    s_radio_event_ready = true;

    nimble_port_freertos_init(host_task);

    return ESP_OK;
}

bool ble_time_svc_pairing_passkey(uint32_t *passkey)
{
    if (passkey == nullptr) {
        return false;
    }
    bool have = false;
    portENTER_CRITICAL(&s_passkey_mux);
    *passkey = s_passkey;
    have = s_passkey != 0;
    portEXIT_CRITICAL(&s_passkey_mux);
    return have;
}

bool ble_time_svc_take_app_open(char *name, size_t cap)
{
    if (name == nullptr || cap == 0) {
        return false;
    }
    bool pending = false;
    portENTER_CRITICAL(&s_app_open_mux);
    pending = s_app_open_pending;
    if (pending) {
        size_t i = 0;
        for (; i + 1 < cap && s_app_open_name[i] != '\0'; ++i) {
            name[i] = s_app_open_name[i];
        }
        name[i] = '\0';
        s_app_open_pending = false;
    }
    portEXIT_CRITICAL(&s_app_open_mux);
    return pending;
}

void ble_time_svc_poll_wifi_status(void)
{
    notify_wifi_status();
    notify_wifi_scan();
}

/* A long press on NavWatch asks to end the trip. The flag is set on the LVGL
 * task, so it is forwarded here rather than from the UI. */
void ble_time_svc_poll_nav_control(void)
{
    if (navwatch_link_take_stop()) {
        ESP_LOGI(TAG, "Forwarding stop-navigation to the phone");
        notify_nav_control(1);
    }
}

bool ble_time_svc_is_advertising(void)
{
    return s_adv_enabled;
}

bool ble_time_svc_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

bool ble_time_svc_has_bond(void)
{
    return s_has_bond;
}

/* Posts a radio request to the NimBLE host task. Nothing in ble_gap_* or the
 * bond store is safe to call from another task's context. */
void post_radio_request(RadioRequest request)
{
    portENTER_CRITICAL(&s_radio_mux);
    s_radio_request = request;
    portEXIT_CRITICAL(&s_radio_mux);
    if (s_radio_event_ready) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_radio_event);
    }
}

/* Host task: applies whatever the UI asked for. */
void radio_event_handler(struct ble_npl_event *event)
{
    (void)event;
    RadioRequest request;
    portENTER_CRITICAL(&s_radio_mux);
    request = s_radio_request;
    s_radio_request = RADIO_NONE;
    portEXIT_CRITICAL(&s_radio_mux);

    switch (request) {
    case RADIO_ENABLE:
        s_adv_enabled = true;
        start_advertising();
        break;
    case RADIO_DISABLE:
        s_adv_enabled = false;
        (void)ble_gap_adv_stop();
        if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    case RADIO_FORGET_BONDS: {
        /* Drop the link first so no ATT traffic races the store being emptied,
         * then clear every bond so the next connect shows a fresh passkey. */
        if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        const int rc = ble_store_clear();
        if (rc != 0) {
            ESP_LOGW(TAG, "Clearing the bond store failed: %d", rc);
        }
        s_has_bond = false;
        ESP_LOGI(TAG, "Bonds cleared; re-advertising for a fresh pair");
        s_adv_enabled = true;
        start_advertising();
        break;
    }
    case RADIO_ADV_INTERVAL:
        /* Screen lit or dark: re-advertise at the matching cadence. Nothing to
         * do while a phone is connected -- advertising is already stopped, and
         * the next DISCONNECT restarts it with the current interval. */
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE && s_adv_enabled) {
            (void)ble_gap_adv_stop();
            start_advertising();
        } else if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && !ble_time_svc_audio_active() &&
                   BLE_DARK_INTERVAL_MS > 200) {
            /* Connected: move the link between the lit and dark profiles. A
             * transfer keeps its fast link until it ends. */
            apply_link_params(false);
        }
        break;
    case RADIO_LINK_FAST:
        apply_link_params(true);
        break;
    case RADIO_LINK_SLOW:
        apply_link_params(false);
        break;
    case RADIO_NONE:
    default:
        break;
    }
}

esp_err_t ble_time_svc_set_advertising(bool enabled)
{
    if (s_adv_enabled == enabled) {
        return ESP_OK;
    }
    s_adv_enabled = enabled;
    post_radio_request(enabled ? RADIO_ENABLE : RADIO_DISABLE);
    return ESP_OK;
}

void ble_time_svc_forget_bonds(void)
{
    post_radio_request(RADIO_FORGET_BONDS);
}

void ble_time_svc_set_screen_on(bool on)
{
    if (s_screen_on == on) {
        return;
    }
    s_screen_on = on;
    /* Cheap and idempotent: the host task restarts advertising when
     * disconnected, or moves a live link between its lit and dark profiles. */
    post_radio_request(RADIO_ADV_INTERVAL);
}
