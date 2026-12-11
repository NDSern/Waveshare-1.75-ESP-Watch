/* Wi-Fi provisioning from the phone.
 *
 * A BLE write must not block on Wi-Fi mutexes or NVS, so the GATT callback only
 * validates the payload and hands it to a small worker task, which applies it
 * through system_status.
 *
 * This module is also the natural place for the remote-input queue later; it
 * owns no UI.
 *
 * Credentials are only accepted over an authenticated, encrypted link (the
 * characteristics declare that flag); this module trusts its caller.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes reported to the phone as a single notify byte. */
#define WIFI_PROV_ACCEPTED 0
#define WIFI_PROV_CONNECTED 1
#define WIFI_PROV_FAILED 2
#define WIFI_PROV_REJECTED 3

/* Largest payload: 2 length bytes + a 32-byte SSID + a 64-byte password. */
#define WIFI_PROV_MAX_SSID 32
#define WIFI_PROV_MAX_PASS 64
#define WIFI_PROV_MAX_LEN (2 + WIFI_PROV_MAX_SSID + WIFI_PROV_MAX_PASS)

/* Scan results for the phone's network picker. The watch scans with its own
 * radio, so every network offered is one the ESP32-S3 can actually join (the
 * phone would also see 5 GHz APs it cannot). */
#define WIFI_PROV_SCAN_MAX 12
#define WIFI_PROV_SCAN_HEADER_LEN 3
/* [u8 ssid_len][ssid][i8 rssi][u8 secured] */
#define WIFI_PROV_SCAN_RECORD_MAX (1 + WIFI_PROV_MAX_SSID + 2)
#define WIFI_PROV_SCAN_PAYLOAD_MAX \
    (WIFI_PROV_SCAN_HEADER_LEN + WIFI_PROV_SCAN_MAX * WIFI_PROV_SCAN_RECORD_MAX)

/* Header status byte. */
#define WIFI_PROV_SCAN_READY 0
#define WIFI_PROV_SCAN_BUSY 1
#define WIFI_PROV_SCAN_FAILED 2

/* Starts the worker task. Safe to call once, after nvs_flash_init(). */
bool wifi_prov_start(void);

/* Validates and queues a payload: [u8 ssid_len][ssid][u8 pass_len][pass].
 * Returns WIFI_PROV_ACCEPTED when queued, WIFI_PROV_REJECTED when malformed.
 * Never blocks. */
int wifi_prov_submit(const uint8_t *data, size_t len);

/* Pops the most recent attempt's outcome (one of WIFI_PROV_*), or -1 when
 * nothing new. Consumed once, so each result is notified a single time. */
int wifi_prov_take_status(void);

/* Queues a Wi-Fi scan for the phone's picker. Runs on the provisioning worker,
 * never on the BLE host task, and never blocks. Returns WIFI_PROV_ACCEPTED when
 * queued, WIFI_PROV_REJECTED when one is already outstanding. */
int wifi_prov_request_scan(void);

/* Pops a scan outcome for the notify, or -1 when nothing new. Consumed once. */
int wifi_prov_take_scan_status(void);

/* Fills [u8 status][u8 generation][u8 count] for the notify. False when no scan
 * has completed since boot, so the phone can tell "none yet" from "empty". */
bool wifi_prov_scan_header(uint8_t out[WIFI_PROV_SCAN_HEADER_LEN]);

/* Copies the last completed scan payload from offset: the 3-byte header
 * followed by count records. Returns bytes written, or -1 for a bad offset or
 * when nothing has been scanned yet. */
int wifi_prov_scan_read(uint16_t offset, uint8_t *dst, size_t max);

#ifdef __cplusplus
}
#endif
