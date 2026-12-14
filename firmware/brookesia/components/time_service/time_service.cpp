/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "time_service.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sys/time.h"

namespace brookesia::time_service {

namespace {

constexpr char TAG[] = "time_service";

constexpr uint16_t PCF85063_ADDRESS = 0x51;
constexpr uint8_t PCF85063_REG_CONTROL_1 = 0x00;
constexpr uint8_t PCF85063_REG_SECONDS = 0x04;  // .. 0x0A: sec..year (BCD)
constexpr uint8_t PCF85063_CTRL1_STOP = 1U << 5;
constexpr uint8_t PCF85063_SEC_OS = 1U << 7;  // oscillator stopped / integrity flag
constexpr uint32_t PCF85063_I2C_SPEED_HZ = 400000;
constexpr int I2C_TIMEOUT_MS = 100;

constexpr char NVS_NAMESPACE[] = "storage";
constexpr char NVS_TZ_KEY[] = "tz_off";

/* The system clock is only as good as the timer behind it. This build selects
 * CONFIG_RTC_CLK_SRC_INT_RC (no 32 kHz crystal) and NEWLIB_TIME_SYSCALL_
 * USE_RTC_HRT, so the fraction of each second spent in light sleep is measured
 * with the internal RC oscillator - and the watch is asleep 95%+ of the time.
 * The PCF85063 has its own 32.768 kHz crystal and is the better clock, so it is
 * the reference: read it periodically and step the system clock back onto it.
 * Corrections are absolute, so the second-resolution sampling error does not
 * accumulate. */
constexpr int64_t RTC_RESYNC_PERIOD_US = 60LL * 1000000;  // 1 minute
constexpr int RTC_RESYNC_THRESHOLD_S = 2;

constexpr int MIN_VALID_YEAR = 2025;

i2c_master_dev_handle_t s_rtc_dev = nullptr;
esp_timer_handle_t s_writeback_timer = nullptr;
std::atomic<int> s_tz_offset_hours{DEFAULT_TZ_OFFSET_HOURS};
std::atomic<bool> s_rtc_kept_time{false};
const char *s_last_source = "";

uint8_t to_bcd(int value)
{
    return static_cast<uint8_t>(((value / 10) << 4) | (value % 10));
}

int from_bcd(uint8_t value)
{
    return ((value >> 4) * 10) + (value & 0x0F);
}

// Seconds since 1970-01-01 for a broken-down UTC time. ESP-IDF v5.x builds
// against newlib, which has no timegm(), so convert with the civil-calendar
// day count instead (valid for any Gregorian date).
time_t utc_to_epoch(const struct tm &utc)
{
    int64_t year = static_cast<int64_t>(utc.tm_year) + 1900;
    const int64_t month = utc.tm_mon + 1;
    year -= month <= 2 ? 1 : 0;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const int64_t year_of_era = year - era * 400;
    const int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + utc.tm_mday - 1;
    const int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    const int64_t days = era * 146097 + day_of_era - 719468;
    return static_cast<time_t>(days * 86400 + utc.tm_hour * 3600 + utc.tm_min * 60 + utc.tm_sec);
}

esp_err_t read_regs(uint8_t reg, uint8_t *buf, size_t len)
{
    if (s_rtc_dev == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_rtc_dev, &reg, 1, buf, len, I2C_TIMEOUT_MS);
}

esp_err_t write_regs(uint8_t reg, const uint8_t *buf, size_t len)
{
    if (s_rtc_dev == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t frame[8] = {};
    if (len + 1 > sizeof(frame)) {
        return ESP_ERR_INVALID_SIZE;
    }
    frame[0] = reg;
    memcpy(&frame[1], buf, len);
    return i2c_master_transmit(s_rtc_dev, frame, len + 1, I2C_TIMEOUT_MS);
}

esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    return write_regs(reg, &value, 1);
}

void apply_tz_environment(int offset_hours)
{
    char tz[32] = {};
    if (offset_hours > 0) {
        // POSIX inverts the sign: UTC+7 is "<+07>-7".
        snprintf(tz, sizeof(tz), "<+%02d>-%d", offset_hours, offset_hours);
    } else if (offset_hours < 0) {
        snprintf(tz, sizeof(tz), "<-%02d>+%d", -offset_hours, -offset_hours);
    } else {
        snprintf(tz, sizeof(tz), "UTC0");
    }
    setenv("TZ", tz, 1);
    tzset();
}

void load_tz_from_nvs(void)
{
    nvs_handle_t handle = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    int8_t stored = 0;
    if (nvs_get_i8(handle, NVS_TZ_KEY, &stored) == ESP_OK &&
        stored >= MIN_TZ_OFFSET_HOURS && stored <= MAX_TZ_OFFSET_HOURS) {
        s_tz_offset_hours.store(stored);
    }
    nvs_close(handle);
}

esp_err_t create_rtc_device(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = PCF85063_ADDRESS;
    config.scl_speed_hz = PCF85063_I2C_SPEED_HZ;
    return i2c_master_bus_add_device(bus, &config, &s_rtc_dev);
}

void resync_timer_callback(void *arg)
{
    (void)arg;
    correct_from_rtc();
}

/* Reads the RTC as a UTC epoch. Fails when the I2C transaction fails, the
 * oscillator has stopped, or the fields are out of range. */
esp_err_t read_rtc_time(time_t *epoch, bool *oscillator_running)
{
    uint8_t raw[7] = {};
    const esp_err_t err = read_regs(PCF85063_REG_SECONDS, raw, sizeof(raw));
    if (err != ESP_OK) {
        return err;
    }
    const bool running = (raw[0] & PCF85063_SEC_OS) == 0;
    if (oscillator_running != nullptr) {
        *oscillator_running = running;
    }
    if (!running) {
        return ESP_ERR_INVALID_STATE;
    }

    struct tm utc = {};
    utc.tm_sec = from_bcd(raw[0] & 0x7F);
    utc.tm_min = from_bcd(raw[1] & 0x7F);
    utc.tm_hour = from_bcd(raw[2] & 0x3F);
    utc.tm_mday = from_bcd(raw[3] & 0x3F);
    utc.tm_wday = raw[4] & 0x07;
    utc.tm_mon = from_bcd(raw[5] & 0x1F) - 1;
    utc.tm_year = from_bcd(raw[6]) + 100;  // 2000-based
    utc.tm_isdst = 0;

    if (utc.tm_mon < 0 || utc.tm_mon > 11 || utc.tm_mday < 1 || utc.tm_mday > 31 ||
        utc.tm_hour > 23 || utc.tm_min > 59 || utc.tm_sec > 59 ||
        (utc.tm_year + 1900) < MIN_VALID_YEAR) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const time_t value = utc_to_epoch(utc);
    if (value <= 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *epoch = value;
    return ESP_OK;
}

}  // namespace

bool is_time_valid(void)
{
    const time_t now = time(nullptr);
    if (now <= 0) {
        return false;
    }
    struct tm utc = {};
    gmtime_r(&now, &utc);
    return (utc.tm_year + 1900) >= MIN_VALID_YEAR;
}

bool restore_from_rtc(void)
{
    time_t epoch = 0;
    bool running = false;
    const esp_err_t err = read_rtc_time(&epoch, &running);
    if (err != ESP_OK) {
        if (!running) {
            // The RTC lost its supply (no backup battery yet) or was never set.
            ESP_LOGW(TAG, "RTC oscillator stopped; waiting for a time source");
        } else {
            ESP_LOGW(TAG, "RTC read failed: %s", esp_err_to_name(err));
        }
        s_rtc_kept_time.store(false);
        return false;
    }

    struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
    if (settimeofday(&tv, nullptr) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
        s_rtc_kept_time.store(false);
        return false;
    }

    s_rtc_kept_time.store(true);
    s_last_source = "rtc";
    struct tm utc = {};
    gmtime_r(&epoch, &utc);
    ESP_LOGI(TAG, "System clock restored from RTC (%04d-%02d-%02d %02d:%02d:%02d UTC)",
             utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
             utc.tm_hour, utc.tm_min, utc.tm_sec);
    return true;
}

bool correct_from_rtc(void)
{
    if (!is_time_valid()) {
        return false;
    }
    time_t rtc_epoch = 0;
    const esp_err_t err = read_rtc_time(&rtc_epoch, nullptr);
    if (err != ESP_OK) {
        return false;
    }

    const time_t system_epoch = time(nullptr);
    const long drift = static_cast<long>(rtc_epoch - system_epoch);

    /* One line a minute at most, and only when the clock is actually off or as a
     * once-in-ten-minutes heartbeat. This is the board's only drift telemetry:
     * it says whether the RC-timed system clock is losing time and by how much. */
    static unsigned checks = 0;
    static long last_logged = 0;
    ++checks;
    const bool heartbeat = (checks == 1) || (checks % 10 == 0);
    if (heartbeat || (drift != last_logged && (drift >= 1 || drift <= -1))) {
        last_logged = drift;
        ESP_LOGI(TAG, "Clock vs RTC: %+ld s", drift);
    }

    if (drift <= RTC_RESYNC_THRESHOLD_S && drift >= -RTC_RESYNC_THRESHOLD_S) {
        return false;
    }

    /* Half a second centres the RTC's whole-second sampling, so a correction is
     * as likely to be a fraction early as late rather than always early. */
    struct timeval tv = {.tv_sec = rtc_epoch, .tv_usec = 500000};
    if (settimeofday(&tv, nullptr) != 0) {
        return false;
    }
    ESP_LOGI(TAG, "Clock corrected %+ld s from RTC", drift);
    return true;
}

bool write_rtc_now(void)
{
    if (s_rtc_dev == nullptr || !is_time_valid()) {
        return false;
    }

    const time_t now = time(nullptr);
    struct tm utc = {};
    gmtime_r(&now, &utc);

    uint8_t control = 0;
    if (read_regs(PCF85063_REG_CONTROL_1, &control, 1) != ESP_OK) {
        return false;
    }

    // Stop the oscillator while the counters are rewritten so a tick cannot
    // tear the BCD fields, then restart and clear the OS flag.
    const esp_err_t stop_err = write_reg(PCF85063_REG_CONTROL_1, control | PCF85063_CTRL1_STOP);

    uint8_t payload[7] = {
        to_bcd(utc.tm_sec),                                // bit7 = 0 clears OS
        to_bcd(utc.tm_min),
        to_bcd(utc.tm_hour),
        to_bcd(utc.tm_mday),
        static_cast<uint8_t>(utc.tm_wday & 0x07),
        to_bcd(utc.tm_mon + 1),
        to_bcd((utc.tm_year + 1900) % 100),
    };
    const esp_err_t write_err = write_regs(PCF85063_REG_SECONDS, payload, sizeof(payload));
    const esp_err_t run_err = write_reg(PCF85063_REG_CONTROL_1, control & ~PCF85063_CTRL1_STOP);

    if (stop_err != ESP_OK || write_err != ESP_OK || run_err != ESP_OK) {
        ESP_LOGW(TAG, "RTC write failed (stop=%s write=%s run=%s)",
                 esp_err_to_name(stop_err), esp_err_to_name(write_err), esp_err_to_name(run_err));
        return false;
    }

    ESP_LOGD(TAG, "RTC updated: %04d-%02d-%02d %02d:%02d:%02d UTC",
             utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
             utc.tm_hour, utc.tm_min, utc.tm_sec);
    return true;
}

void on_time_synced(const char *source)
{
    s_last_source = (source != nullptr && source[0] != '\0') ? source : "external";
    if (!write_rtc_now()) {
        ESP_LOGW(TAG, "Clock set by %s but RTC writeback failed", s_last_source);
    }
}

esp_err_t set_timezone_offset_hours(int offset_hours)
{
    if (offset_hours < MIN_TZ_OFFSET_HOURS || offset_hours > MAX_TZ_OFFSET_HOURS) {
        return ESP_ERR_INVALID_ARG;
    }

    s_tz_offset_hours.store(offset_hours);
    apply_tz_environment(offset_hours);

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_i8(handle, NVS_TZ_KEY, static_cast<int8_t>(offset_hours));
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    ESP_LOGI(TAG, "Timezone set to UTC%+d (%s)", offset_hours, err == ESP_OK ? "saved" : "not saved");
    return err;
}

int get_timezone_offset_hours(void)
{
    return s_tz_offset_hours.load();
}

bool rtc_kept_time_at_boot(void)
{
    return s_rtc_kept_time.load();
}

const char *last_sync_source(void)
{
    return s_last_source;
}

esp_err_t start(void)
{
    load_tz_from_nvs();
    apply_tz_environment(s_tz_offset_hours.load());

    esp_err_t err = create_rtc_device();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PCF85063 unavailable (%s); time will rely on network sync", esp_err_to_name(err));
    } else if (!restore_from_rtc() && is_time_valid()) {
        // RTC empty but the clock is already set (warm reset): seed it now.
        write_rtc_now();
    }

    if (s_writeback_timer == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = resync_timer_callback;
        args.name = "rtc_resync";
        if (esp_timer_create(&args, &s_writeback_timer) == ESP_OK) {
            esp_timer_start_periodic(s_writeback_timer, RTC_RESYNC_PERIOD_US);
        }
    }

    ESP_LOGI(TAG, "Time service ready (UTC%+d, RTC %s, resync %lld s)",
             s_tz_offset_hours.load(), s_rtc_dev != nullptr ? "present" : "absent",
             static_cast<long long>(RTC_RESYNC_PERIOD_US / 1000000));
    return ESP_OK;
}

}  // namespace brookesia::time_service