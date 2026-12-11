/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "power_log.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_private/esp_clk.h"
#include "esp_pm.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "screen_wake.hpp"
#include "storage_service.h"
#include "system_status.hpp"
#include "bsp_board_extra.h"

namespace {

constexpr char TAG[] = "power";
constexpr const char *CSV_PATH = "/sdcard/powerlog.csv";
constexpr const char *CSV_ARCHIVE_PATH = "/sdcard/powerlog.old.csv";
/* Diagnostic: sweep the dark tick cadence on battery... Set to false for
 * product builds; the sweep changes UX (200 ms slows double-tap). Off now: the
 * cadence sweep is finished and the 100 ms tick is the baseline again. */
constexpr bool MONITOR_SWEEP = false;
/* Column names must match the row emitted below, field for field. This drifted
 * once already: `slp` was inserted after `cpu_pct` and the header was only ever
 * written to an empty file, so every existing CSV stayed mislabelled. Any file
 * whose first line does not match exactly is archived and restarted instead. */
constexpr const char *CSV_HEADER =
    "uptime_s,pct,mv,i_ma,avg_ma,mah,cpu_pct,slp,screen,app,wifi,rssi,pa,chg,est_ma,est_h,cs,vb,ulk,i38,wk,ep,sk\n";

/* The pack's rating; only turns a percent delta into mAh. */
constexpr int BATTERY_MAH = 500;
/* Long-view CSV line, independent of the sample period. */
/* Quiet measurement: one CSV row every 5 min instead of every minute. The SD
 * write is a real current burst, so writing 5x less often keeps the logger out
 * of the idle-floor number. 80 replayed rows still cover 6.7 h. */
constexpr int64_t CSV_INTERVAL_US = 300LL * 1000 * 1000;
constexpr int MAX_TASKS = 40;
constexpr int TOP_TASKS = 5;
constexpr uint32_t DEFAULT_PERIOD_MS = 10000;

/* Captured once at start: after a reboot this identifies the cause (watchdog,
 * panic, brownout) even though the log is only reachable over UDP. */
esp_reset_reason_t s_reset_reason = ESP_RST_UNKNOWN;

portMUX_TYPE s_app_mux = portMUX_INITIALIZER_UNLOCKED;
char s_active_app[24] = "-";

struct TaskSample {
    TaskHandle_t handle;
    uint32_t counter;
};
TaskSample s_prev[MAX_TASKS];
int s_prev_count = 0;
uint32_t s_prev_total = 0;

int s_last_percent = -1;
double s_consumed_mah = 0.0;
int64_t s_start_us = 0;
int64_t s_last_csv_us = 0;
bool s_csv_checked = false;

/* Rolling battery-life estimate. Percent is coarse, so it is only meaningful
 * over a long window; ten minutes is the shortest that gives a usable number. */
int64_t s_life_window_us = 0;
int s_life_window_pct = -1;
/* Longer anchor purely for the CSV: a 60-minute span gives the least noisy
 * estimate the gauge can offer, and it is what makes the file a usable
 * battery-life log rather than a list of percentages. */
int64_t s_long_window_us = 0;
int s_long_window_pct = -1;

const char *ps_name(wifi_ps_type_t ps)
{
    switch (ps) {
    case WIFI_PS_NONE: return "none";
    case WIFI_PS_MIN_MODEM: return "min";
    case WIFI_PS_MAX_MODEM: return "max";
    default: return "?";
    }
}

/* Light-sleep residency.
 *
 * Without this the log cannot tell "sleep configured" from "sleep happening",
 * which is how a 1 ms LVGL tick kept the chip awake for weeks unnoticed. The PM
 * framework reports the duration of each light-sleep interval from the exit
 * callback, so the total divided by uptime is the true residency.
 *
 * The counter lives behind a portMUX rather than std::atomic because a 64-bit
 * atomic is not lock-free here and its fallback path touches flash, which is
 * exactly what the sleep-exit callback must not do. */
volatile int64_t s_sleep_us = 0;
/* Attempts vs successes. IDF calls the enter callback *before* the
 * configEXPECTED_IDLE_TIME_BEFORE_SLEEP gate (pm_impl.c:874 vs 877) and passes
 * 0 to the exit callback when the sleep was skipped, so counting entries in the
 * enter callback measures attempts, not sleeps. Both are recorded: the ratio is
 * how often the idle hook wants to sleep and cannot, which is the real question.
 */
volatile uint32_t s_sleep_attempts = 0;
volatile uint32_t s_sleep_entries = 0;
portMUX_TYPE s_sleep_mux = portMUX_INITIALIZER_UNLOCKED;

/* Per-sample deltas, so the line shows the rate now and not since boot. */
int64_t s_prev_sleep_sample_us = 0;
int64_t s_prev_sleep_us = 0;
uint32_t s_prev_sleep_entries = 0;
uint32_t s_prev_sleep_attempts = 0;

esp_err_t IRAM_ATTR sleep_enter_cb(int64_t, void *)
{
    portENTER_CRITICAL(&s_sleep_mux);
    // Not ++: incrementing a volatile is deprecated in C++20 and is a hard error
    // under -Wvolatile here.
    s_sleep_attempts = s_sleep_attempts + 1;
    portEXIT_CRITICAL(&s_sleep_mux);
    return ESP_OK;
}

esp_err_t IRAM_ATTR sleep_exit_cb(int64_t sleep_time_us, void *)
{
    if (sleep_time_us <= 0) {
        return ESP_OK;
    }
    portENTER_CRITICAL(&s_sleep_mux);
    s_sleep_us += sleep_time_us;
    s_sleep_entries = s_sleep_entries + 1;
    portEXIT_CRITICAL(&s_sleep_mux);
    return ESP_OK;
}

/* Percent of uptime actually spent in light sleep, or -1 before any report. */
int sleep_percent(int64_t uptime_us)
{
    if (uptime_us <= 0) {
        return -1;
    }
    portENTER_CRITICAL(&s_sleep_mux);
    const int64_t slept = s_sleep_us;
    portEXIT_CRITICAL(&s_sleep_mux);
    return static_cast<int>((slept * 100) / uptime_us);
}

void register_sleep_stats()
{
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t cbs = {};
    cbs.enter_cb = sleep_enter_cb;
    cbs.exit_cb = sleep_exit_cb;
    cbs.enter_cb_prior = 100;
    cbs.exit_cb_prior = 100;
    esp_err_t err = esp_pm_light_sleep_register_cbs(&cbs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "light-sleep stats unavailable: %s", esp_err_to_name(err));
    }
#endif
}

/* Light sleep is held off whenever USB is plugged in: that is both the flashing
 * and the charging case, and on this part USB-Serial-JTAG cannot survive light
 * sleep. Keyed on USB power (charge state / VBUS), not on an enumerated host, so
 * a wall charger counts too. On battery the lock is released and the device
 * sleeps. */
esp_pm_lock_handle_t s_usb_lock = nullptr;
bool s_usb_held = false;

void update_usb_lock(bool usb_power)
{
    if (s_usb_lock == nullptr) {
        return;
    }
    if (usb_power == s_usb_held) {
        return;
    }
    if (usb_power) {
        esp_pm_lock_acquire(s_usb_lock);
    } else {
        esp_pm_lock_release(s_usb_lock);
    }
    s_usb_held = usb_power;
}

/* A USB source is attached when the PMU says VBUS is good (AXP2101 STATUS1 bit
 * 5), or while the pack is actually accepting charge.
 *
 * This used to be `charging || charger_status != 0 || current_raw_38 >= 4000`,
 * and every term except `charging` is permanently true on battery:
 *   - charger_status is a charge *state* enum: 5 ("not charging") when
 *     discharging, so `!= 0` never goes false;
 *   - 0x38 is the VBUS voltage ADC (VBUS_H), which reads ~8182 with no cable
 *     attached, so `>= 4000` never goes false.
 * Result: the NO_LIGHT_SLEEP lock stayed acquired on battery forever and the
 * device never slept. */
bool usb_power_present(const brookesia::system_status::Snapshot &snap)
{
    return snap.vbus_present || snap.charging;
}

struct CpuUsage {
    bool valid = false;
    int busy_percent = 0;
    int idle_percent = 0;
    int count = 0;
    struct Entry {
        char name[configMAX_TASK_NAME_LEN];
        int percent;
    } top[TOP_TASKS] = {};
};

/* Per-task CPU shares since the previous call.
 *
 * Tasks are matched by handle, not name: several tasks share a 16-character
 * prefix ("swdraw..."), and name matching double-counted them, which produced
 * idle totals above 100%.
 *
 * Without CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS every counter reads zero; that
 * is reported as invalid so a 0% line cannot be mistaken for an idle system. */
CpuUsage sample_cpu(bool dump_all = false)
{
    CpuUsage usage;
    // Static, not stack: TaskStatus_t[40] plus the delta table overflowed a
    // 4 KB task stack and the corruption surfaced as an interrupt-watchdog
    // reset once per sample.
    static TaskStatus_t status[MAX_TASKS];
    static struct Delta {
        char name[configMAX_TASK_NAME_LEN];
        uint32_t counter;
    } deltas[MAX_TASKS];
    memset(status, 0, sizeof(status));
    memset(deltas, 0, sizeof(deltas));

    configRUN_TIME_COUNTER_TYPE total = 0;
    const UBaseType_t count = uxTaskGetSystemState(status, MAX_TASKS, &total);

    const bool baseline_only = (s_prev_total == 0);
    if (count == 0 || total == 0 || baseline_only) {
        // First pass only establishes the baseline.
        for (UBaseType_t i = 0; i < count; ++i) {
            s_prev[i].handle = status[i].xHandle;
            s_prev[i].counter = static_cast<uint32_t>(status[i].ulRunTimeCounter);
        }
        s_prev_count = static_cast<int>(count);
        s_prev_total = static_cast<uint32_t>(total);
        return usage;
    }

    const uint32_t total_delta = static_cast<uint32_t>(total) - s_prev_total;
    if (total_delta == 0) {
        return usage;
    }
    usage.valid = true;
    if (count >= MAX_TASKS) {
        // The array was too small, so percentages are shares of a partial list.
        ESP_LOGW(TAG, "task table truncated at %d entries", MAX_TASKS);
    }

    uint64_t idle_delta = 0;
    uint64_t sum_delta = 0;
    int delta_count = 0;

    for (UBaseType_t i = 0; i < count; ++i) {
        const char *name = status[i].pcTaskName;
        const uint32_t now = static_cast<uint32_t>(status[i].ulRunTimeCounter);
        uint32_t previous = now;
        for (int p = 0; p < s_prev_count; ++p) {
            if (s_prev[p].handle == status[i].xHandle) {
                previous = s_prev[p].counter;
                break;
            }
        }
        const uint32_t delta = now - previous;
        sum_delta += delta;
        if (delta_count < MAX_TASKS) {
            snprintf(deltas[delta_count].name, sizeof(deltas[delta_count].name), "%s", name);
            deltas[delta_count].counter = delta;
            ++delta_count;
        }
        // Idle tasks are named IDLE / IDLE0 / IDLE1 depending on the port.
        if (strncmp(name, "IDLE", 4) == 0) {
            idle_delta += delta;
        }
    }

    if (sum_delta == 0) {
        return usage;
    }
    usage.idle_percent = static_cast<int>((idle_delta * 100ULL) / sum_delta);
    usage.busy_percent = 100 - usage.idle_percent;

    /* Full table on request. The top-N list cannot answer "which task wakes the
     * chip" because a task that wakes often but does little shows 0% CPU; the
     * state column can (a blocked task that is repeatedly ready is the wake). */
    if (dump_all) {
        ESP_LOGI(TAG, "task table: %u tasks, %llu us total",
                 static_cast<unsigned>(count), static_cast<unsigned long long>(sum_delta));
        for (int i = 0; i < delta_count && i < static_cast<int>(count); ++i) {
            const int pct = static_cast<int>((deltas[i].counter * 100ULL) / sum_delta);
            ESP_LOGI(TAG, "  %-16s state=%d prio=%u cpu=%d%% stack=%u",
                     deltas[i].name,
                     static_cast<int>(status[i].eCurrentState),
                     static_cast<unsigned>(status[i].uxCurrentPriority),
                     pct,
                     static_cast<unsigned>(status[i].usStackHighWaterMark));
        }
    }

    // Partial selection sort: the list is tiny.
    for (int slot = 0; slot < TOP_TASKS; ++slot) {
        int best = -1;
        for (int i = 0; i < delta_count; ++i) {
            if (deltas[i].counter == 0) {
                continue;
            }
            if (best < 0 || deltas[i].counter > deltas[best].counter) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        snprintf(usage.top[slot].name, sizeof(usage.top[slot].name), "%s", deltas[best].name);
        usage.top[slot].percent = static_cast<int>((deltas[best].counter * 100ULL) / sum_delta);
        deltas[best].counter = 0;
        usage.count = slot + 1;
    }

    for (UBaseType_t i = 0; i < count; ++i) {
        s_prev[i].handle = status[i].xHandle;
        s_prev[i].counter = static_cast<uint32_t>(status[i].ulRunTimeCounter);
    }
    s_prev_count = static_cast<int>(count);
    s_prev_total = static_cast<uint32_t>(total);
    return usage;
}

void append_csv(const char *line)
{
    storage_service_lease_t lease = {};
    if (storage_service_acquire(&lease) != ESP_OK) {
        return;
    }
    FILE *fh = fopen(CSV_PATH, "a");
    if (fh != nullptr) {
        if (!s_csv_checked) {
            // Header only when the file is new, so a reboot appends instead of
            // interleaving a header into the middle.
            fseek(fh, 0, SEEK_END);
            if (ftell(fh) == 0) {
                fputs(CSV_HEADER, fh);
            }
            s_csv_checked = true;
        }
        fputs(line, fh);
        fclose(fh);
    }
    storage_service_release(&lease);
}

/* Same line over UDP broadcast, so the watch can be measured while unplugged
 * from USB: serial is unavailable once the cable is out, and there is no
 * mass-storage mode to read the CSV afterwards. Broadcast avoids hard-coding
 * the PC's address. */
void udp_emit(const char *text)
{
    static int sock = -1;
    if (sock < 0) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            return;
        }
        int broadcast = 1;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    }
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(5514);
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(sock, text, strlen(text), 0, reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
}

/* The CSV is the only record of a battery run: no USB, no UDP (Wi-Fi is off by
 * default) and no mass-storage mode. A mislabelled header silently invalidates
 * every reading taken from it, so verify it once at boot and archive any file
 * whose first line does not match the row we actually emit. */
void ensure_csv_header()
{
    storage_service_lease_t lease = {};
    if (storage_service_acquire(&lease) != ESP_OK) {
        return;
    }

    bool stale = false;
    FILE *fh = fopen(CSV_PATH, "r");
    if (fh != nullptr) {
        char first[160] = {};
        stale = (fgets(first, sizeof(first), fh) == nullptr) ||
                (strncmp(first, CSV_HEADER, strlen(CSV_HEADER)) != 0);
        fclose(fh);
    }

    if (stale) {
        // Archive rather than rewrite in place: the old rows really were laid
        // out under a different header and would be misread under the new one.
        remove(CSV_ARCHIVE_PATH);
        if (rename(CSV_PATH, CSV_ARCHIVE_PATH) == 0) {
            ESP_LOGW(TAG, "powerlog header changed; previous run archived to %s", CSV_ARCHIVE_PATH);
        } else {
            ESP_LOGW(TAG, "powerlog header changed; could not archive previous run");
        }
    }

    fh = fopen(CSV_PATH, "a");
    if (fh != nullptr) {
        if (ftell(fh) == 0) {
            fputs(CSV_HEADER, fh);
        }
        fclose(fh);
        s_csv_checked = true;
        // Print it, so a future reader never has to guess the field order.
        ESP_LOGI(TAG, "csv header: %s", CSV_HEADER);
    }
    storage_service_release(&lease);
}

/* With Wi-Fi off by default there is no UDP path and no mass-storage mode, so
 * the only way to see a battery run is to replay the CSV at the next boot.
 * Runs on the main task (20 KB stack) rather than the logger task. */
void dump_csv_tail()
{
    storage_service_lease_t lease = {};
    if (storage_service_acquire(&lease) != ESP_OK) {
        return;
    }
    FILE *fh = fopen(CSV_PATH, "r");
    if (fh == nullptr) {
        storage_service_release(&lease);
        return;
    }
    constexpr int KEEP = 80;
    // PSRAM, not static: 10 KB of internal RAM is enough to break the app
    // installer (AIChats failed with ESP_ERR_NO_MEM when this was a static
    // array).
    char (*ring)[128] = static_cast<char (*)[128]>(
        heap_caps_malloc(KEEP * 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (ring == nullptr) {
        fclose(fh);
        storage_service_release(&lease);
        return;
    }
    int seen = 0;
    char line[128];
    while (fgets(line, sizeof(line), fh) != nullptr) {
        snprintf(ring[seen % KEEP], sizeof(ring[0]), "%s", line);
        ++seen;
    }
    fclose(fh);
    storage_service_release(&lease);

    const int count = (seen < KEEP) ? seen : KEEP;
    ESP_LOGI(TAG, "csv tail: %d of %d rows", count, seen);
    for (int i = 0; i < count; ++i) {
        char *row = ring[(seen - count + i) % KEEP];
        const size_t len = strlen(row);
        if (len > 0 && row[len - 1] == '\n') {
            row[len - 1] = '\0';
        }
        ESP_LOGI(TAG, "csv %s", row);
    }
    heap_caps_free(ring);
}

void power_task(void *arg)
{
    const uint32_t period_ms = *static_cast<const uint32_t *>(arg);
    s_start_us = esp_timer_get_time();
    s_last_csv_us = s_start_us;
    int sample_index = 0;
    // No file access here: an SD lease at task start coincided with a task
    // watchdog reset on boot. History can be read by dumping the CSV later.

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(period_ms));
        const int64_t now_us = esp_timer_get_time();

        brookesia::system_status::Snapshot snap;
        const bool have = brookesia::system_status::get_snapshot(snap);
        update_usb_lock(have && usb_power_present(snap));

        // Percent is the authoritative energy counter: integrate only upward
        // moves of "remaining" so charging and reads that bounce do not count.
        if (have && snap.battery_percent >= 0) {
            // Count any downward move while not charging: a light idle load
            // reports STANDBY, not DISCHARGING, so keying on the enum lost the
            // whole baseline.
            if (!snap.charging && s_last_percent >= 0 &&
                snap.battery_percent < s_last_percent) {
                s_consumed_mah += (s_last_percent - snap.battery_percent) * (BATTERY_MAH / 100.0);
            }
            s_last_percent = snap.battery_percent;
        }

        const double hours = (now_us - s_start_us) / 3.6e9;
        const double avg_ma = (hours > 0.0003) ? (s_consumed_mah / hours) : 0.0;

        /* Ten-minute battery-life report. This is the number worth keeping in
         * the log: it averages out the 5 mAh percent step and projects runtime
         * from the draw actually observed. */
        if (have && snap.battery_percent >= 0 && !snap.charging) {
            if (s_life_window_pct < 0) {
                s_life_window_pct = snap.battery_percent;
                s_life_window_us = now_us;
            } else if (now_us - s_life_window_us >= 10LL * 60 * 1000000) {
                const double window_h = (now_us - s_life_window_us) / 3.6e9;
                const int dropped = s_life_window_pct - snap.battery_percent;
                char life[160];
                if (dropped > 0 && window_h > 0.0) {
                    const double ma = dropped * (BATTERY_MAH / 100.0) / window_h;
                    const double left_h = (ma > 1.0)
                        ? (snap.battery_percent * (BATTERY_MAH / 100.0)) / ma : 0.0;
                    snprintf(life, sizeof(life),
                             "battery life: %.0f mA over %.0f min, ~%.1f h left at %d%% "
                             "(window %d%%->%d%%)",
                             ma, window_h * 60.0, left_h, snap.battery_percent,
                             s_life_window_pct, snap.battery_percent);
                } else {
                    snprintf(life, sizeof(life),
                             "battery life: no measurable drop in %.0f min at %d%%",
                             window_h * 60.0, snap.battery_percent);
                }
                if (s_usb_held) {
                    ESP_LOGI(TAG, "%s", life);
                    udp_emit(life);
                }
                s_life_window_pct = snap.battery_percent;
                s_life_window_us = now_us;
            }
        }
        if (have && snap.charging) {
            // A charge invalidates the window: the next discharge starts fresh.
            s_life_window_pct = -1;
        }

        static bool task_table_dumped = false;
        // One full table per boot. Print it on USB too: serial is the only
        // readable channel, and the table is identical to the battery-side one.
        const bool dump_tasks_now = !task_table_dumped && now_us > 60LL * 1000 * 1000;
        if (dump_tasks_now) {
            task_table_dumped = true;
        }
        CpuUsage cpu = sample_cpu(dump_tasks_now);

        /* One-shot PMU audit while dark: read-only, so it can run on the same
         * boot as the power measurement without perturbing it beyond ~130 ms. */
        static bool pmu_dumped = false;
        if (!pmu_dumped && now_us > 62LL * 1000 * 1000) {
            pmu_dumped = true;
            brookesia::system_status::dump_pmu_registers();
        }

        wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
        const bool ps_ok = (esp_wifi_get_ps(&ps) == ESP_OK);

        char app[sizeof(s_active_app)];
        portENTER_CRITICAL(&s_app_mux);
        memcpy(app, s_active_app, sizeof(app));
        portEXIT_CRITICAL(&s_app_mux);

        char current[16];
        if (have && snap.battery_current_valid) {
            snprintf(current, sizeof(current), "%d", snap.battery_current_ma);
        } else {
            snprintf(current, sizeof(current), "--");
        }

        /* Estimated draw and runtime from the long anchor, or -1 when the span
         * is too short to mean anything. */
        double est_ma = -1.0;
        double est_h = -1.0;
        if (have && snap.battery_percent >= 0) {
            if (snap.charging) {
                s_long_window_pct = -1;
            } else if (s_long_window_pct < 0) {
                s_long_window_pct = snap.battery_percent;
                s_long_window_us = now_us;
            } else {
                const double span_h = (now_us - s_long_window_us) / 3.6e9;
                const int dropped = s_long_window_pct - snap.battery_percent;
                if (span_h >= (10.0 / 60.0) && dropped > 0) {
                    est_ma = dropped * (BATTERY_MAH / 100.0) / span_h;
                    if (est_ma > 1.0) {
                        est_h = (snap.battery_percent * (BATTERY_MAH / 100.0)) / est_ma;
                    }
                }
                if (span_h >= 1.0) {
                    // Re-anchor hourly so an old stretch cannot dominate.
                    s_long_window_pct = snap.battery_percent;
                    s_long_window_us = now_us;
                }
            }
        }

        char msg[280];
        const int slp = sleep_percent(now_us);
        // Our own lock state, sampled once so the serial line, the CSV and the
        // lock-dump condition all agree on the same value.
        const bool usb_held_now = s_usb_held;

        /* Cadence sweep, 2 h per phase, only while actually discharging:
         *   0-2 h 100 ms baseline, 2-4 h 50 ms (double the I2C work),
         *   4-6 h 200 ms (half the I2C work).
         * Draw = awake*I_awake + sleep*I_sleep; three (draw, slp) points make
         * that a solvable line instead of two guessed constants. The CSV keeps
         * uptime, so the analysis splits phases by time from the first battery
         * row. */
        if (MONITOR_SWEEP && have && !snap.vbus_present && !snap.charging) {
            static int64_t sweep_start_us = -1;
            static int sweep_phase = -1;
            if (sweep_start_us < 0) {
                sweep_start_us = now_us;
            }
            const int64_t on_batt = now_us - sweep_start_us;
            const int phase = on_batt < 7200LL * 1000 * 1000
                              ? 0
                              : (on_batt < 14400LL * 1000 * 1000 ? 1 : 2);
            if (phase != sweep_phase) {
                sweep_phase = phase;
                const uint32_t period_ms = phase == 0 ? 100 : (phase == 1 ? 50 : 200);
                brookesia::screen_wake::set_monitor_period_ms(period_ms);
                ESP_LOGI(TAG, "sweep phase %d: monitor %u ms at %.2f h on battery",
                         phase, static_cast<unsigned>(period_ms),
                         static_cast<double>(on_batt) / 3.6e9);
            }
        }

        // Wake rate and mean episode over the last sample period. A high rate
        // with short episodes means the chip sleeps between timer ticks and
        // pays the restore cost each time; a low rate with long episodes means
        // sleep is actually working.
        uint32_t entries_now = 0;
        uint32_t attempts_now = 0;
        int64_t slept_now = 0;
        portENTER_CRITICAL(&s_sleep_mux);
        entries_now = s_sleep_entries;
        attempts_now = s_sleep_attempts;
        slept_now = s_sleep_us;
        portEXIT_CRITICAL(&s_sleep_mux);
        int wake_per_s = 0;
        int episode_ms = 0;
        int skip_percent = 0;
        {
            const int64_t span = now_us - s_prev_sleep_sample_us;
            const uint32_t added = entries_now - s_prev_sleep_entries;
            const uint32_t tried = attempts_now - s_prev_sleep_attempts;
            if (span > 0) {
                wake_per_s = static_cast<int>((static_cast<int64_t>(added) * 1000000) / span);
            }
            if (added > 0) {
                // Mean of successful sleeps only. Dividing by attempts instead
                // was the bug that produced the bogus "4 ms episodes".
                episode_ms = static_cast<int>(((slept_now - s_prev_sleep_us) / 1000) / added);
            }
            if (tried > 0) {
                skip_percent = static_cast<int>(((tried - added) * 100) / tried);
            }
            s_prev_sleep_sample_us = now_us;
            s_prev_sleep_entries = entries_now;
            s_prev_sleep_attempts = attempts_now;
            s_prev_sleep_us = slept_now;
        }
        snprintf(msg, sizeof(msg),
                 "up=%lld rst=%d pct=%d%% mV=%u i=%smA avg=%.0fmA mAh=%.1f cpu=%d%% "
                 "mhz=%u slp=%d%% wk=%d ep=%dms sk=%d%% scr=%s app=%s wifi=%d rssi=%d ps=%s pa=%d chg=%d cs=%u vb=%d ulk=%d i36=%u i38=%u heap=%u psram=%u",
                 static_cast<long long>(now_us / 1000000),
                 static_cast<int>(s_reset_reason),
                 have ? snap.battery_percent : -1,
                 have ? snap.battery_mv : 0u,
                 current,
                 avg_ma,
                 s_consumed_mah,
                 cpu.valid ? cpu.busy_percent : -1,
                 static_cast<unsigned>(esp_clk_cpu_freq() / 1000000),
                 slp,
                 wake_per_s,
                 episode_ms,
                 skip_percent,
                 brookesia::screen_wake::is_screen_on() ? "on" : "dark",
                 app,
                 have && snap.wifi_connected ? 1 : 0,
                 have ? snap.wifi_rssi : -127,
                 ps_ok ? ps_name(ps) : "?",
                 bsp_extra_codec_pa_is_enabled() ? 1 : 0,
                 have && snap.charging ? 1 : 0,
                 have ? static_cast<unsigned>(snap.charger_status) : 0u,
                 have && snap.vbus_present ? 1 : 0,
                 usb_held_now ? 1 : 0,
                 static_cast<unsigned>(snap.current_raw_36),
                 static_cast<unsigned>(snap.current_raw_38),
                 static_cast<unsigned>(esp_get_free_heap_size()),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        // Quiet on battery: the USB-Serial-JTAG link is dead once unplugged, so the
        // line and the UDP copy are pure work with no reader. The CSV is the
        // measurement channel then.
        if (usb_held_now) {
            ESP_LOGI(TAG, "%s", msg);
            udp_emit(msg);
        }
        if (cpu.valid && (sample_index % 6) == 5) {
            char line[160] = {};
            int used = snprintf(line, sizeof(line), "cpu top (last %us):", static_cast<unsigned>(period_ms / 1000));
            for (int i = 0; i < cpu.count && used > 0 && used < static_cast<int>(sizeof(line)); ++i) {
                used += snprintf(line + used, sizeof(line) - used, " %s=%d%%",
                                 cpu.top[i].name, cpu.top[i].percent);
            }
            char msg[200];
            snprintf(msg, sizeof(msg), "%s idle=%d%%", line, cpu.idle_percent);
            if (usb_held_now) {
                ESP_LOGI(TAG, "%s", msg);
                udp_emit(msg);
            }
        }
        ++sample_index;

        // Once at boot: if the CPU is still at 240 MHz with nothing running,
        // the lock holders say which driver refuses to let it scale down.
        //
        // That single dump only ever fired ~60 s after boot, and every boot in
        // our testing is on USB, so the lock state on *battery* was never
        // observed. While on battery with no light sleep, dump it again every
        // minute: that is what names the veto instead of guessing at it.
#if CONFIG_PM_ENABLE
        // Only on USB: on battery the console is gone, and the dump would just
        // cost formatting work in the middle of the measurement.
        if (usb_held_now && sample_index == 6) {
            esp_pm_dump_locks(stdout);
        }
#endif

        if (now_us - s_last_csv_us >= CSV_INTERVAL_US) {
            s_last_csv_us = now_us;
            char row[280];
            snprintf(row, sizeof(row), "%lld,%d,%u,%s,%.1f,%.1f,%d,%d,%s,%s,%d,%d,%d,%d,%.0f,%.1f,%u,%d,%d,%u,%d,%d,%d\n",
                     static_cast<long long>(now_us / 1000000),
                     have ? snap.battery_percent : -1,
                     have ? snap.battery_mv : 0u,
                     current,
                     avg_ma,
                     s_consumed_mah,
                     cpu.valid ? cpu.busy_percent : -1,
                     slp,
                     brookesia::screen_wake::is_screen_on() ? "on" : "dark",
                     app,
                     have && snap.wifi_connected ? 1 : 0,
                     have ? snap.wifi_rssi : -127,
                     bsp_extra_codec_pa_is_enabled() ? 1 : 0,
                     have && snap.charging ? 1 : 0, est_ma, est_h,
                     have ? static_cast<unsigned>(snap.charger_status) : 0u,
                     have && snap.vbus_present ? 1 : 0,
                     usb_held_now ? 1 : 0,
                     static_cast<unsigned>(snap.current_raw_38),
                     wake_per_s,
                     episode_ms,
                     skip_percent);
            append_csv(row);
        }
    }
}

}  // namespace

void power_log_note_active_app(const char *name)
{
    portENTER_CRITICAL(&s_app_mux);
    snprintf(s_active_app, sizeof(s_active_app), "%s", (name != nullptr) ? name : "-");
    portEXIT_CRITICAL(&s_app_mux);
}

void power_log_boot_guard(void)
{
    if (s_usb_lock != nullptr) {
        return;
    }
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_host", &s_usb_lock) != ESP_OK) {
        s_usb_lock = nullptr;
        return;
    }
    esp_pm_lock_acquire(s_usb_lock);
    s_usb_held = true;
}

void power_log_start(uint32_t period_ms)
{
    s_reset_reason = esp_reset_reason();
    // Replay the last battery run before new samples overwrite the view, then
    // make sure the file we append to is labelled like the rows we emit.
    ensure_csv_header();
    dump_csv_tail();
    register_sleep_stats();
    /* Keep the boot guard's lock (created before esp_pm_configure) if it is
     * already there; create it here when the platform did not walk that path. */
    power_log_boot_guard();
    static uint32_t period = DEFAULT_PERIOD_MS;
    period = (period_ms >= 2000 && period_ms <= 120000) ? period_ms : DEFAULT_PERIOD_MS;

    // Decide now, with the PMU available: cable in -> stay awake.
    {
        brookesia::system_status::Snapshot snap;
        if (brookesia::system_status::get_snapshot(snap)) {
            update_usb_lock(usb_power_present(snap));
        }
    }

    /* PSRAM stack: every kilobyte of internal RAM counts here — AIChats needs a
     * large internal allocation at install time and fails with ESP_ERR_NO_MEM
     * when the internal heap is a little smaller. The logger's own buffers are
     * static, so 4 KB of PSRAM stack is plenty. */
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        power_task, "power_log", 4096, &period, 1, nullptr, tskNO_AFFINITY,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        ESP_LOGW(TAG, "power log task not created");
        return;
    }
    ESP_LOGI(TAG, "sampling every %ums (battery %d mAh, csv %s)",
             static_cast<unsigned>(period), BATTERY_MAH, CSV_PATH);
}