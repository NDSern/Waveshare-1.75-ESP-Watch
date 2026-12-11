/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Sends a recorded WAV to the paired phone over BLE (AUDIO_UPLOAD, 0xFE12).
 * The file is converted to mono 16 kHz on the way out; see music_audio_upload.cpp
 * for why streaming is not attempted and what the conversion costs.
 *
 * C linkage: the LVGL demo that calls it is a C file. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Uploads the WAV at `path` to the phone. Blocks until the transfer finishes,
 * fails, or the link stalls, so it must only be called from a task that can
 * afford that — not the LVGL task. Returns true when every byte went out. */
bool music_audio_upload_send(const char *path);

#ifdef __cplusplus
}
#endif
