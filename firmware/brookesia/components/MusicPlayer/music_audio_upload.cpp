/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Recorded-audio upload: watch -> phone over BLE.
 *
 * Live streaming is not attempted. The recorder produces 24 kHz stereo PCM,
 * which is 96 KB/s. This link is tuned for battery (120-200 ms interval,
 * slave latency 4) and would still be well short of the stream rate at
 * aggressive settings. So the file is converted, sent, and played on the phone.
 *
 * Conversion to mono 16 kHz is deliberate: 960 KB per 10 s becomes 320 KB, which
 * keeps a transfer inside the time a user will tolerate while remaining a plain
 * PCM WAV that Android decodes natively — no codec on either side. This is a
 * voice recorder; the resampler below is linear interpolation, not hi-fi, and
 * that is a deliberate trade rather than an oversight.
 */

#include "music_audio_upload.h"

#include <cstdio>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>

#include "ble_time_svc.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace {

constexpr char TAG[] = "BS:AudioUpload";

constexpr uint32_t OUTPUT_RATE = BLE_TIME_SVC_AUDIO_RATE;
/* Bytes of PCM per frame batch. Large enough that the resampler has context
 * across chunk boundaries, small enough to stay off the heap. */
constexpr size_t READ_FRAMES = 1024;

struct SourceFormat {
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t data_offset = 0;
    uint32_t data_bytes = 0;
};

/* Reads the RIFF header. Only uncompressed PCM is accepted: that is what the
 * recorder writes, and refusing anything else keeps this from silently
 * mis-converting a compressed file. */
bool parse_wav(FILE *file, SourceFormat &format)
{
    uint8_t header[12];
    if (fread(header, 1, sizeof(header), file) != sizeof(header)) {
        return false;
    }
    if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) {
        return false;
    }

    bool have_fmt = false;
    uint32_t offset = 12;
    for (int guard = 0; guard < 16; ++guard) {
        uint8_t chunk[8];
        if (fseek(file, static_cast<long>(offset), SEEK_SET) != 0 ||
                fread(chunk, 1, sizeof(chunk), file) != sizeof(chunk)) {
            return false;
        }
        uint32_t size = 0;
        memcpy(&size, chunk + 4, 4);
        const uint32_t body = offset + 8;

        if (memcmp(chunk, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < sizeof(fmt) || fread(fmt, 1, sizeof(fmt), file) != sizeof(fmt)) {
                return false;
            }
            uint16_t audio_format = 0;
            memcpy(&audio_format, fmt + 0, 2);
            memcpy(&format.channels, fmt + 2, 2);
            memcpy(&format.sample_rate, fmt + 4, 4);
            memcpy(&format.bits, fmt + 14, 2);
            if (audio_format != 1 || format.channels == 0 || format.sample_rate == 0 ||
                    (format.bits != 16 && format.bits != 8)) {
                return false;
            }
            have_fmt = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            format.data_offset = body;
            format.data_bytes = size;
            /* A recorder interrupted mid-write leaves the size as zero or as
             * the last checkpoint value; clamp to the real file length. */
            if (fseek(file, 0, SEEK_END) != 0) {
                return false;
            }
            const long end = ftell(file);
            if (end < 0) {
                return false;
            }
            const uint32_t available =
                (static_cast<long>(body) < end) ? static_cast<uint32_t>(end - body) : 0;
            if (format.data_bytes == 0 || format.data_bytes > available) {
                format.data_bytes = available;
            }
            if (have_fmt) {
                return true;
            }
        }
        /* Chunks are word aligned. */
        offset = body + size + (size & 1u);
    }
    return false;
}

uint16_t read_sample(const uint8_t *pcm, uint16_t bits, size_t index)
{
    if (bits == 16) {
        int16_t value = 0;
        memcpy(&value, pcm + index * 2, 2);
        return static_cast<uint16_t>(value);
    }
    /* 8-bit PCM is unsigned with a 128 bias. */
    const int16_t value = static_cast<int16_t>((static_cast<int>(pcm[index]) - 128) * 256);
    return static_cast<uint16_t>(value);
}

}  // namespace

/* C linkage so the LVGL demo (a C file) can call this. */
extern "C" bool music_audio_upload_send(const char *path)
{
    if (path == nullptr || path[0] == '\0') {
        return false;
    }
    if (!ble_time_svc_is_connected()) {
        ESP_LOGW(TAG, "No phone connected");
        return false;
    }

    FILE *file = fopen(path, "rb");
    if (file == nullptr) {
        ESP_LOGE(TAG, "Cannot open %s", path);
        return false;
    }

    SourceFormat src;
    if (!parse_wav(file, src)) {
        ESP_LOGE(TAG, "%s is not a PCM WAV this uploader supports", path);
        fclose(file);
        return false;
    }

    const uint16_t out_channels = 1;
    const uint16_t out_bits = 16;
    /* Exact 3:2 for the recorder's 24 kHz; the generic ratio keeps any other
     * rate correct, and a same-rate file passes through untouched. */
    const uint32_t out_frames =
        static_cast<uint32_t>((static_cast<uint64_t>(src.data_bytes) * OUTPUT_RATE) /
                             (static_cast<uint64_t>(src.sample_rate) *
                              src.channels * (src.bits / 8)));
    const uint32_t out_bytes = out_frames * out_channels * (out_bits / 8);

    if (out_bytes == 0) {
        ESP_LOGW(TAG, "Nothing to send: %s is empty", path);
        fclose(file);
        return false;
    }
    if (out_bytes > BLE_TIME_SVC_AUDIO_MAX_BYTES) {
        ESP_LOGE(TAG, "Recording too long to send (%u bytes, limit %u)",
                 static_cast<unsigned>(out_bytes),
                 static_cast<unsigned>(BLE_TIME_SVC_AUDIO_MAX_BYTES));
        fclose(file);
        return false;
    }

    ESP_LOGI(TAG, "Sending %s: %lu Hz/%u ch -> %lu Hz mono, %u bytes",
             path, static_cast<unsigned long>(src.sample_rate), src.channels,
             static_cast<unsigned long>(OUTPUT_RATE), static_cast<unsigned>(out_bytes));

    ble_time_svc_audio_control(1);
    if (!ble_time_svc_audio_active()) {
        ESP_LOGW(TAG, "Phone refused the transfer");
        fclose(file);
        return false;
    }

    /* Frame buffer for one ATT notify, with the 8-byte transfer header in front
     * of the payload. */
    uint8_t *frame = nullptr;
    size_t frame_cap = 0;
    if (!ble_time_svc_audio_reserve(&frame, &frame_cap) || frame == nullptr ||
            frame_cap <= BLE_TIME_SVC_AUDIO_HEADER_LEN) {
        ESP_LOGE(TAG, "No transmit buffer available");
        ble_time_svc_audio_abort();
        fclose(file);
        return false;
    }

    /* The first frame carries the magic and the total length so the phone can
     * size its buffer and reject a short transfer. */
    uint8_t pending[BLE_TIME_SVC_AUDIO_HEADER_LEN];
    memcpy(pending, "WAU1", 4);
    uint32_t total_le = out_bytes;
    memcpy(pending + 4, &total_le, 4);

    size_t payload_cap = frame_cap - BLE_TIME_SVC_AUDIO_HEADER_LEN;
    if (payload_cap > READ_FRAMES * 2) {
        payload_cap = READ_FRAMES * 2;
    }

    uint8_t *pcm = static_cast<uint8_t *>(malloc(READ_FRAMES * (src.bits / 8) * src.channels));
    uint8_t *out = static_cast<uint8_t *>(malloc(payload_cap));
    if (pcm == nullptr || out == nullptr) {
        ESP_LOGE(TAG, "Out of memory for the transfer buffers");
        free(pcm);
        free(out);
        ble_time_svc_audio_abort();
        fclose(file);
        return false;
    }

    bool ok = true;
    /* Streaming resampler state.
     *
     * Output frame `o` reads source frame `o * in_rate / out_rate`, so the
     * inverse mapping is: for each input frame `s`, emit every output frame
     * whose source position rounds down to `s`. Carrying `next_out` and
     * `consumed` across batches makes the resample continuous — it does not
     * restart at each buffer boundary, which is what would otherwise put a
     * click every 120 frames into the file.
     */
    uint64_t consumed = 0;   /* input frames already mixed */
    uint64_t next_out = 0;   /* next output frame index to emit */
    size_t out_fill = 0;     /* bytes valid in `out` for the current batch */
    uint32_t written = 0;
    bool first_frame = true;

    /* Batch size that cannot overflow the frame buffer: at 24k -> 16k there are
     * fewer output than input bytes, and the ratio is bounded for any rate. */
    size_t batch_frames = (payload_cap / 2) * src.sample_rate / OUTPUT_RATE;
    if (batch_frames == 0) {
        batch_frames = 1;
    }
    if (batch_frames > READ_FRAMES) {
        batch_frames = READ_FRAMES;
    }
    const size_t frame_bytes = (src.bits / 8) * src.channels;

    if (fseek(file, static_cast<long>(src.data_offset), SEEK_SET) != 0) {
        ok = false;
    }

    while (ok) {
        const size_t bytes_read = fread(pcm, 1, batch_frames * frame_bytes, file);
        const size_t frames_read = bytes_read / frame_bytes;
        if (frames_read == 0) {
            break;
        }

        out_fill = 0;
        for (size_t i = 0; i < frames_read; ++i) {
            const uint64_t src_index = consumed + i;
            /* Emit every output frame that samples this input frame. */
            while ((next_out * src.sample_rate) / OUTPUT_RATE == src_index) {
                int32_t mixed = 0;
                for (uint16_t ch = 0; ch < src.channels; ++ch) {
                    mixed += static_cast<int16_t>(read_sample(pcm, src.bits, i * src.channels + ch));
                }
                mixed /= src.channels;
                const int16_t sample = static_cast<int16_t>(mixed);
                if (out_fill + 2 > payload_cap) {
                    ok = false;
                    break;
                }
                memcpy(out + out_fill, &sample, 2);
                out_fill += 2;
                ++next_out;
            }
            if (!ok) {
                break;
            }
        }
        consumed += frames_read;
        if (!ok) {
            break;
        }

        /* Send the whole batch. */
        const size_t header_len = first_frame ? BLE_TIME_SVC_AUDIO_HEADER_LEN : 0;
        size_t offset = 0;
        while (offset < out_fill) {
            const size_t max_payload = frame_cap - header_len;
            size_t chunk = out_fill - offset;
            if (chunk > max_payload) {
                chunk = max_payload;
            }
            if (header_len > 0) {
                memcpy(frame, pending, header_len);
            }
            memcpy(frame + header_len, out + offset, chunk);

            /* The radio can refuse an mbuf when the phone is slow to drain.
             * Retry instead of dropping bytes: a gap corrupts the WAV silently. */
            bool sent = false;
            for (int attempt = 0; attempt < 24 && !sent; ++attempt) {
                sent = ble_time_svc_audio_push(header_len + chunk);
                if (!sent) {
                    vTaskDelay(pdMS_TO_TICKS(4));
                }
            }
            if (!sent) {
                ESP_LOGE(TAG, "Link stalled at %u bytes", static_cast<unsigned>(written));
                ok = false;
                break;
            }
            first_frame = false;
            written += static_cast<uint32_t>(chunk);
            offset += chunk;
        }
    }

    free(pcm);
    free(out);
    fclose(file);

    if (ok) {
        ble_time_svc_audio_done(written);
    } else {
        ble_time_svc_audio_abort();
    }
    return ok;
}

