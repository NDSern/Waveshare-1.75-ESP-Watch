/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * BLE clock setter: a phone/PC connects and writes the current UTC epoch.
 *
 * Service 0xFEED, characteristic 0xFE01 (write):
 *   8 bytes  : int64 little-endian UTC epoch seconds
 *  10 bytes  : the above + int16 little-endian timezone offset in minutes
 *
 * The write updates the system clock, persists the timezone when supplied,
 * and refreshes the PCF85063 RTC through time_service.
 */

#pragma once

#include <esp_err.h>

#include <stddef.h>

/* Longest app name accepted on APP_OPEN (0xFE0D). */
#define BLE_TIME_SVC_APP_NAME_MAX 31

/* Notification mirror limits; must match WatchProtocol.NOTIFY_*_MAX. */
#define BLE_TIME_SVC_NOTIFY_APP_MAX 24
#define BLE_TIME_SVC_NOTIFY_TITLE_MAX 48
#define BLE_TIME_SVC_NOTIFY_TEXT_MAX 120
/* 24 x 24 pixels, 1 bit each, as a row-major mask with the MSB leftmost. */
#define BLE_TIME_SVC_NOTIFY_ICON_MAX 72

// Starts NimBLE, registers the GATT service, and begins advertising as
// "Brookesia-175". Call once, after nvs_flash_init().
esp_err_t ble_time_svc_start(void);

// Radio-level BLE on/off: stops advertising and drops a connected central,
// or resumes advertising. The NimBLE stack itself stays initialised.
esp_err_t ble_time_svc_set_advertising(bool enabled);
bool ble_time_svc_is_advertising(void);
bool ble_time_svc_is_connected(void);

// Screen state for advertising cadence: 500 ms while lit, 2 s while dark, so
// the radio stops cutting light-sleep episodes short. Only advertising is
// affected; a connected link keeps its own parameters. Safe from any task.
void ble_time_svc_set_screen_on(bool on);

// Whether a phone is currently bonded. Cached by the BLE host task, so the
// Settings page can read it without touching the bond store.
bool ble_time_svc_has_bond(void);

// Drops any link and deletes every bond, so the next connect pairs again and
// shows a fresh passkey. Advertising resumes if it was on.
void ble_time_svc_forget_bonds(void);

// Pairing passkey to show on screen. False when no pairing is in progress
// (nothing to display). Safe to call from any task.
bool ble_time_svc_pairing_passkey(uint32_t *passkey);

// Pushes a pending Wi-Fi provisioning result to the central via WIFI_STATUS
// (0xFE08) and consumes it. Safe from any task; does nothing when idle.
void ble_time_svc_poll_wifi_status(void);

// Copies the app name a phone asked to open via APP_OPEN (0xFE0D) and clears
// the request. False when nothing is pending. Call from the LVGL task only:
// opening an app re-enters the app manager, which is not thread safe.
bool ble_time_svc_take_app_open(char *name, size_t cap);

// Forwards a watch-side "stop navigation" long press to the phone as
// NAV_CONTROL (0xFE0E). Safe from any task, like the Wi-Fi poll above.
void ble_time_svc_poll_nav_control(void);

// Pops a pending phone -> watch command from NAV_COMMAND (0xFE0F). 1 = end
// navigation and show the watch face. 0 when nothing is pending. LVGL task only.
uint8_t ble_time_svc_take_nav_command(void);

// Pops the next mirrored notification (NOTIFY, 0xFE10) from the ring buffer.
// False when the queue is empty. icon receives BLE_TIME_SVC_NOTIFY_ICON_MAX bytes
// when it is non-null; has_icon says whether that mask is meaningful.
//
// The payload is op-prefixed, so one channel carries a post, an update and a
// dismissal. `op` is one of:
//   0 BLE_TIME_SVC_NOTIFY_UPSERT  post or replace the card for `key`
//   1 BLE_TIME_SVC_NOTIFY_REMOVE  drop the card for `key`
//   2 BLE_TIME_SVC_NOTIFY_CLEAR   drop every card
// `key` identifies the notification across updates; it is the phone's hash of
// the StatusBarNotification key.
constexpr uint8_t BLE_TIME_SVC_NOTIFY_UPSERT = 0;
constexpr uint8_t BLE_TIME_SVC_NOTIFY_REMOVE = 1;
constexpr uint8_t BLE_TIME_SVC_NOTIFY_CLEAR = 2;

bool ble_time_svc_take_notification(char *app, size_t app_cap,
                                    char *title, size_t title_cap,
                                    char *text, size_t text_cap,
                                    uint8_t *icon = nullptr,
                                    size_t icon_cap = 0,
                                    bool *has_icon = nullptr,
                                    uint8_t *op = nullptr,
                                    uint32_t *key = nullptr);

// Tells the phone a notification card was swiped away, so it leaves the shade
// too (NOTIFY_DISMISS, 0xFE14). Passing the key the phone originally sent.
void ble_time_svc_notify_dismiss(uint32_t key);

/* ---- AUDIO_UPLOAD (0xFE12) / AUDIO_CTL (0xFE13) ------------------------- */

/* WAV samples per second after the watch has resampled to mono. */
#define BLE_TIME_SVC_AUDIO_RATE 16000
/* Largest file the phone will accept. 16 kHz mono 16-bit is 32 KB/s, so this
 * is about 90 s of audio: longer than any recording this device can play back
 * comfortably, and small enough that the phone can hold it in RAM. */
#define BLE_TIME_SVC_AUDIO_MAX_BYTES (3 * 1024 * 1024)
/* Transfer frame header, always the first bytes of every AUDIO_UPLOAD frame. */
#define BLE_TIME_SVC_AUDIO_MAGIC0 'W'
#define BLE_TIME_SVC_AUDIO_MAGIC1 'A'
#define BLE_TIME_SVC_AUDIO_MAGIC2 'U'
#define BLE_TIME_SVC_AUDIO_MAGIC3 '1'
#define BLE_TIME_SVC_AUDIO_HEADER_LEN 8

// Consumes one AUDIO_CTL (0xFE13) write: 1 = start, 0 = abort. Starts or cancels
// a transfer. Safe from any task.
void ble_time_svc_audio_control(uint8_t command);

// True while a transfer is in flight. The caller uses it to keep the panel
// awake and to report progress.
bool ble_time_svc_audio_active(void);

// Claim the right to send one chunk. False when not connected, no transfer is
// running, or the radio has no buffer free. On success the caller fills `buf`
// with at most `cap` bytes and passes the actual count to
// ble_time_svc_audio_push(), or calls ble_time_svc_audio_done().
bool ble_time_svc_audio_reserve(uint8_t **buf, size_t *cap);

// Sends the reserved chunk. Returns false when the notify failed, in which case
// the caller should stop and call ble_time_svc_audio_abort().
bool ble_time_svc_audio_push(size_t len);

// Finishes the transfer. `sent` is the total number of bytes written; the
// phone compares it with the length in the header and discards a short file.
void ble_time_svc_audio_done(size_t sent);

// Drops an in-flight transfer (disconnect, error, user abort).
void ble_time_svc_audio_abort(void);