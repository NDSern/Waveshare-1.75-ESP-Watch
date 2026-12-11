/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Wi-Fi file transfer for the SD card — see file_server_start().
 *
 * The watch's USB port is the ESP32-S3 native USB-Serial-JTAG, which cannot be
 * a mass-storage device at the same time as it is the console/flasher. Wi-Fi is
 * already on the board and already has credentials, so moving map tiles (136 MB
 * for Vietnam) over the LAN is far less invasive than reworking USB.
 *
 * The server only exists while the station is associated *and* the screen is
 * on: closing the panel closes the listener, so it is not a permanent open port
 * on the network. A running upload holds the panel awake, so it cannot be cut
 * off by the idle timer mid-transfer.
 *
 * No authentication: this is a LAN development tool. Do not enable Wi-Fi on an
 * untrusted network while the screen is on.
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the supervising task. The listener itself comes and goes with Wi-Fi
 * and screen state. Safe to call once during boot. */
esp_err_t file_server_start(void);

#ifdef __cplusplus
}
#endif