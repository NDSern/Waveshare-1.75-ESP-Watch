/*
 * SPDX-FileCopyrightText: 2023-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <ctime>
#include <cstring>
#include "driver/gpio.h"
#include <atomic>
#include <new>

#include "app_router.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_brookesia.hpp"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_lv_adapter.h"
#include "misc/lv_timer_private.h"  // diagnostic: timer periods for the wake audit
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "MusicPlayer.hpp"
#include "Recorder.hpp"
#include "Settings.hpp"
#include "Timer.hpp"
#if CONFIG_BROOKESIA_SHOW_DEV_APPS
#include "SpecAnalyzer.hpp"
#endif
#include "XiaozhiApp.hpp"
#include "bsp_board_extra.h"
#include "chat_history.h"
#include "display_perf_monitor.hpp"
#include "ui_motion_boost.hpp"
#include "ui_screen_transition.hpp"
#include "esp_brookesia_app_squareline_demo.hpp"

#include "motion_service.hpp"
#include "screen_wake.hpp"
#include "storage_service.h"
#include "system_status.hpp"
#include "time_service.hpp"
#include "ble_time_svc.hpp"
#include "file_server.h"
#include "power_log.h"
#include "power_mode.h"

#ifdef ESP_UTILS_LOG_TAG
#undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BrookesiaFirmware"
#include "esp_lib_utils.h"
#include "esp_pm.h"

using namespace esp_brookesia;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems::phone;

namespace {

constexpr int ROUND_STATUS_BAR_HEIGHT = 56;
constexpr uint32_t BROOKESIA_LVGL_TASK_STACK_SIZE = 20 * 1024;
constexpr uint16_t BROOKESIA_LCD_DRAW_BUFFER_HEIGHT = 24;
constexpr size_t BROOKESIA_LCD_MAX_TRANSFER_SIZE =
    BSP_LCD_H_RES * BROOKESIA_LCD_DRAW_BUFFER_HEIGHT * BSP_LCD_BITS_PER_PIXEL / 8;

class BootLoadingUi {
public:
    static constexpr uint32_t STATUS_UPDATE_PERIOD_MS = 30;
    static constexpr uint32_t READY_HOLD_MS = 300;
    static constexpr uint32_t FADE_OUT_TIME_MS = 240;

    bool create()
    {
        root_ = lv_obj_create(lv_layer_top());
        if (root_ == nullptr) {
            return false;
        }

        spinner_ = lv_spinner_create(root_);
        title_ = lv_label_create(root_);
        phase_ = lv_label_create(root_);
        status_ = lv_label_create(root_);
        progress_ = lv_bar_create(root_);
        if (spinner_ == nullptr || title_ == nullptr || phase_ == nullptr ||
                status_ == nullptr || progress_ == nullptr) {
            destroy();
            return false;
        }

        // This is the same loading composition used by the P4 reference
        // firmware, fitted to the 466 x 466 round AMOLED.  All important
        // elements remain inside the panel's central visible chord.
        lv_obj_remove_style_all(root_);
        lv_obj_set_size(root_, lv_pct(100), lv_pct(100));
        lv_obj_align(root_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(root_, lv_color_hex(0x101417), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_flag(root_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(
            root_,
            LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE
        );

        lv_obj_set_size(spinner_, 64, 64);
        lv_obj_align(spinner_, LV_ALIGN_CENTER, 0, -110);
        lv_obj_set_style_arc_width(spinner_, 5, LV_PART_MAIN);
        lv_obj_set_style_arc_width(spinner_, 5, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(spinner_, lv_color_hex(0x313B42), LV_PART_MAIN);
        lv_obj_set_style_arc_color(spinner_, lv_color_hex(0x27C1A8), LV_PART_INDICATOR);

        lv_label_set_text(title_, "ESP32-S3");
        lv_obj_set_style_text_font(title_, &lv_font_montserrat_32, LV_PART_MAIN);
        lv_obj_set_style_text_color(title_, lv_color_hex(0xF7F9FA), LV_PART_MAIN);
        lv_obj_align(title_, LV_ALIGN_CENTER, 0, -36);

        lv_label_set_text(phase_, "LOADING");
        lv_obj_set_style_text_font(phase_, &lv_font_montserrat_16, LV_PART_MAIN);
        lv_obj_set_style_text_color(phase_, lv_color_hex(0xF2B84B), LV_PART_MAIN);
        lv_obj_align(phase_, LV_ALIGN_CENTER, 0, 4);

        lv_obj_set_width(status_, lv_pct(84));
        lv_label_set_long_mode(status_, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_style_text_align(status_, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_font(status_, &lv_font_montserrat_18, LV_PART_MAIN);
        lv_obj_set_style_text_color(status_, lv_color_hex(0xA8B1B8), LV_PART_MAIN);
        lv_obj_align(status_, LV_ALIGN_CENTER, 0, 44);

        lv_obj_set_size(progress_, lv_pct(52), 7);
        lv_obj_align(progress_, LV_ALIGN_CENTER, 0, 82);
        lv_bar_set_range(progress_, 0, 100);
        lv_obj_set_style_radius(progress_, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_radius(progress_, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(progress_, lv_color_hex(0x2A343B), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(progress_, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(progress_, lv_color_hex(0x27C1A8), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(progress_, LV_OPA_COVER, LV_PART_INDICATOR);

        update_timer_ = lv_timer_create(onUpdateTimer, STATUS_UPDATE_PERIOD_MS, this);
        if (update_timer_ == nullptr) {
            destroy();
            return false;
        }

        setStageNow("Preparing display...", 8);
        lv_obj_invalidate(root_);
        return true;
    }

    void queueStage(const char *status, int progress)
    {
        if (status == nullptr || root_ == nullptr) {
            return;
        }

        if (progress < 0) {
            progress = 0;
        } else if (progress > 100) {
            progress = 100;
        }

        // Status strings passed during startup are string literals.  Atomics
        // let app_main publish progress without touching LVGL from its task;
        // the LVGL timer applies the pending state under the adapter's owner.
        pending_status_.store(status, std::memory_order_relaxed);
        pending_progress_.store(progress, std::memory_order_relaxed);
        pending_revision_.fetch_add(1, std::memory_order_release);
    }

    void showError(const char *status)
    {
        if (root_ == nullptr) {
            return;
        }

        stopUpdateTimer();
        lv_obj_add_flag(spinner_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(phase_, "STARTUP FAILED");
        lv_obj_set_style_text_color(phase_, lv_color_hex(0xF06A6A), LV_PART_MAIN);
        lv_obj_align(phase_, LV_ALIGN_CENTER, 0, 4);
        lv_label_set_text(status_, status != nullptr ? status : "Unable to finish startup.");
        lv_obj_set_style_text_color(status_, lv_color_hex(0xF7F9FA), LV_PART_MAIN);
        lv_bar_set_value(progress_, 100, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(progress_, lv_color_hex(0xF06A6A), LV_PART_INDICATOR);
        lv_obj_move_foreground(root_);
        lv_obj_invalidate(root_);
    }

    void finish()
    {
        if (root_ == nullptr) {
            return;
        }

        stopUpdateTimer();
        setStageNow("Ready", 100);

        lv_anim_t fade;
        lv_anim_init(&fade);
        lv_anim_set_var(&fade, root_);
        lv_anim_set_values(&fade, LV_OPA_COVER, LV_OPA_TRANSP);
        lv_anim_set_time(&fade, FADE_OUT_TIME_MS);
        lv_anim_set_delay(&fade, READY_HOLD_MS);
        lv_anim_set_exec_cb(&fade, [](void *object, int32_t opacity) {
            lv_obj_set_style_opa(static_cast<lv_obj_t *>(object), opacity, LV_PART_MAIN);
        });
        lv_anim_set_completed_cb(&fade, lv_obj_delete_anim_completed_cb);
        lv_anim_start(&fade);

        // LVGL owns and deletes the root when the fade completes.
        clearObjectPointers();
    }

    void attachToTopLayer(lv_display_t *display)
    {
        attachToLayer(display != nullptr ? lv_display_get_layer_top(display) : nullptr);
    }

    void attachToSystemLayer(lv_display_t *display)
    {
        attachToLayer(display != nullptr ? lv_display_get_layer_sys(display) : nullptr);
    }

    void destroy()
    {
        stopUpdateTimer();
        if (root_ != nullptr) {
            lv_obj_delete(root_);
        }
        clearObjectPointers();
    }

private:
    static void onUpdateTimer(lv_timer_t *timer)
    {
        auto *self = static_cast<BootLoadingUi *>(lv_timer_get_user_data(timer));
        if (self != nullptr) {
            self->applyPendingStage();
        }
    }

    void applyPendingStage()
    {
        const uint32_t revision = pending_revision_.load(std::memory_order_acquire);
        if (revision == applied_revision_) {
            return;
        }

        const char *status = pending_status_.load(std::memory_order_relaxed);
        const int progress = pending_progress_.load(std::memory_order_relaxed);
        if (status != nullptr) {
            setStageNow(status, progress);
        }
        applied_revision_ = revision;
    }

    void setStageNow(const char *status, int progress)
    {
        if (root_ == nullptr) {
            return;
        }
        lv_label_set_text(status_, status);
        lv_bar_set_value(progress_, progress, LV_ANIM_OFF);
        lv_obj_move_foreground(root_);
    }

    void stopUpdateTimer()
    {
        if (update_timer_ != nullptr) {
            lv_timer_delete(update_timer_);
            update_timer_ = nullptr;
        }
    }

    void clearObjectPointers()
    {
        root_ = nullptr;
        spinner_ = nullptr;
        title_ = nullptr;
        phase_ = nullptr;
        status_ = nullptr;
        progress_ = nullptr;
    }

    void attachToLayer(lv_obj_t *parent)
    {
        if (root_ == nullptr || parent == nullptr) {
            return;
        }
        if (lv_obj_get_parent(root_) != parent) {
            lv_obj_set_parent(root_, parent);
            lv_obj_set_size(root_, lv_pct(100), lv_pct(100));
            lv_obj_align(root_, LV_ALIGN_CENTER, 0, 0);
        }
        lv_obj_move_foreground(root_);
    }

    lv_obj_t *root_ = nullptr;
    lv_obj_t *spinner_ = nullptr;
    lv_obj_t *title_ = nullptr;
    lv_obj_t *phase_ = nullptr;
    lv_obj_t *status_ = nullptr;
    lv_obj_t *progress_ = nullptr;
    lv_timer_t *update_timer_ = nullptr;
    std::atomic<const char *> pending_status_{nullptr};
    std::atomic<int> pending_progress_{0};
    std::atomic<uint32_t> pending_revision_{0};
    uint32_t applied_revision_ = 0;
};

void refresh_boot_loading(BootLoadingUi &loading, const char *status, int progress)
{
    ESP_UTILS_LOGI("Startup stage: %s (%d%%)", status, progress);
    loading.queueStage(status, progress);
}

class BootLoadingFailureGuard {
public:
    BootLoadingFailureGuard(BootLoadingUi &loading, lv_display_t *display)
        : _loading(loading), _display(display) {}

    ~BootLoadingFailureGuard()
    {
        if (!_armed) {
            return;
        }
        LvLockGuard gui_guard;
        _loading.attachToSystemLayer(_display);
        _loading.showError("Unable to finish startup. Please restart the device.");
    }

    BootLoadingFailureGuard(const BootLoadingFailureGuard &) = delete;
    BootLoadingFailureGuard &operator=(const BootLoadingFailureGuard &) = delete;

    void dismiss() { _armed = false; }

private:
    BootLoadingUi &_loading;
    lv_display_t *_display;
    bool _armed = true;
};

void set_display_inputs_enabled_locked(lv_display_t *display, bool enabled)
{
    for (lv_indev_t *indev = lv_indev_get_next(nullptr); indev != nullptr;
            indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_display(indev) == display) {
            lv_indev_enable(indev, enabled);
        }
    }
}

class DisplayInputGuard {
public:
    explicit DisplayInputGuard(lv_display_t *display) : _display(display), _active(false)
    {
        if (_display != nullptr && esp_lv_adapter_lock(-1) == ESP_OK) {
            set_display_inputs_enabled_locked(_display, false);
            esp_lv_adapter_unlock();
            _active = true;
        }
    }

    ~DisplayInputGuard() { enable(); }

    DisplayInputGuard(const DisplayInputGuard &) = delete;
    DisplayInputGuard &operator=(const DisplayInputGuard &) = delete;

    void enable()
    {
        if (_active && esp_lv_adapter_lock(-1) == ESP_OK) {
            set_display_inputs_enabled_locked(_display, true);
            esp_lv_adapter_unlock();
            _active = false;
        }
    }

private:
    lv_display_t *_display;
    bool _active;
};

void round_display_flush_area(lv_event_t *event)
{
    auto *area = static_cast<lv_area_t *>(lv_event_get_param(event));
    if (area == nullptr) {
        return;
    }

    // CO5300 QSPI transfers must start and end on an even pixel boundary.
    area->x1 = (area->x1 >> 1) << 1;
    area->y1 = (area->y1 >> 1) << 1;
    area->x2 = ((area->x2 >> 1) << 1) + 1;
    area->y2 = ((area->y2 >> 1) << 1) + 1;
}

lv_display_t *start_brookesia_display(esp_lcd_panel_handle_t *out_panel)
{
    esp_lv_adapter_config_t adapter_config = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_config.task_stack_size = BROOKESIA_LVGL_TASK_STACK_SIZE;
    /* The adapter default is a 1 ms periodic tick: 1000 timer interrupts a
     * second, each far shorter than the time light sleep needs to be worth
     * entering. That alone kept the chip awake permanently, no matter what
     * esp_pm_configure() asked for.
     *
     * The tick timer is not needed at all here. LVGL can read the time from a
     * callback instead of accumulating it, so the periodic timer is left at a
     * harmless 1 s and lv_tick_get() is re-pointed at esp_timer below. */
    adapter_config.tick_period_ms = 1000;
    /* Let the worker block for as long as nothing is due, so the idle task can
     * enter light sleep instead of waking 66 times a second. */
    /* Below configEXPECTED_IDLE_TIME_BEFORE_SLEEP (8 ms) any "due now" wake
     * produced a 5 ms idle window that could not sleep. That is the sk=50-70%
     * in the log: half to two-thirds of sleep attempts skipped. 10 ms is over
     * the gate, so every window can actually sleep, at the cost of at most
     * 10 ms of LVGL latency. */
    adapter_config.task_min_delay_ms = 10;
    adapter_config.task_max_delay_ms = 250;
    /* Brookesia runs application entry points directly from LVGL event
     * callbacks. Some applications access SPIFFS/NVS there; ESP-IDF briefly
     * disables the flash/PSRAM cache for those operations, so the executing
     * task's stack must remain in internal RAM. An external LVGL stack trips
     * esp_task_stack_is_sane_cache_disabled() before MusicPlayer can create
     * its UI. */
    adapter_config.stack_in_psram = false;
    if (esp_lv_adapter_init(&adapter_config) != ESP_OK) {
        return nullptr;
    }

    // esp_lcd's SPI panel IO does not mark queued color transactions with
    // SPI_TRANS_DMA_USE_PSRAM. A PSRAM draw buffer therefore needs a large
    // temporary internal-DMA copy for every flush and exhausts SRAM once all
    // Brookesia apps are installed. Use a small internal single-buffer SPI
    // profile.
    //
    // The height is a straight trade of internal RAM against how many strips
    // one invalid rectangle arrives in. A partial update reaches this panel as
    // consecutive buffer-height strips written top to bottom, so a tall element
    // repainted on a short buffer visibly wipes down the screen. Twelve rows
    // split a full 466-line refresh into 39 transfers; 24 rows halves that to
    // 20 and costs one 466x24x2 buffer, about 22 KiB of internal RAM instead of
    // 11. Twenty-four rows is what the timer's alert pulse needs: its 300 px
    // arc drops from 25 strips to 13.
    const bsp_display_config_t panel_config = {
        .max_transfer_sz = BROOKESIA_LCD_MAX_TRANSFER_SIZE,
    };
    esp_lcd_panel_handle_t panel = nullptr;
    esp_lcd_panel_io_handle_t panel_io = nullptr;
    if (bsp_display_new(&panel_config, &panel, &panel_io) != ESP_OK) {
        return nullptr;
    }

    esp_lv_adapter_display_config_t display_config =
        ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(
            panel,
            panel_io,
            BSP_LCD_H_RES,
            BSP_LCD_V_RES,
            ESP_LV_ADAPTER_ROTATE_0
        );
    display_config.profile.buffer_height = BROOKESIA_LCD_DRAW_BUFFER_HEIGHT;
    lv_display_t *display = esp_lv_adapter_register_display(&display_config);
    if (display == nullptr) {
        return nullptr;
    }
    lv_display_add_event_cb(display, round_display_flush_area, LV_EVENT_INVALIDATE_AREA, nullptr);

    const bsp_display_cfg_t board_config = {
        .lv_adapter_cfg = adapter_config,
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {
            .swap_xy = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };
    esp_lcd_touch_handle_t touch = nullptr;
    if (bsp_touch_new(&board_config, &touch) != ESP_OK) {
        return nullptr;
    }
    const esp_lv_adapter_touch_config_t touch_config =
        ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(display, touch);
    if (esp_lv_adapter_register_touch(&touch_config) == nullptr) {
        return nullptr;
    }

    if (bsp_display_brightness_init() != ESP_OK) {
        return nullptr;
    }
    // Match the P4 reference startup sequence: keep the panel dark until the
    // first complete loading frame is ready, avoiding a flash of an empty LVGL
    // screen between panel initialization and UI creation.
    if (bsp_display_backlight_off() != ESP_OK || esp_lv_adapter_start() != ESP_OK) {
        return nullptr;
    }

    /* LVGL accumulates time from the tick interrupt. Read it from esp_timer
     * instead: same microsecond timebase, no periodic interrupt, so the CPU is
     * free to stay in light sleep between real events. Animations, gesture
     * timeouts and lv_timer periods all derive from lv_tick_get(), so they keep
     * working unchanged. */
    lv_tick_set_cb([]() -> uint32_t {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    });

    // The wake manager needs the panel to gate scan-out (DISPOFF) while dark.
    if (out_panel != nullptr) {
        *out_panel = panel;
    }
    return display;
}

Stylesheet make_round_display_stylesheet()
{
    Stylesheet stylesheet = STYLESHEET_DEFAULT_DARK;
    stylesheet.core.name = "466 Round Dark";

    // On a round panel the top-left and top-right corners do not exist, and the
    // old two-area layout (clock at the left edge, everything else at the right)
    // put its outer items past the chord: each running app also contributed a
    // 24 px status icon, so the row grew until it spewed out of the bezel.
    //
    // One centred area instead. The content is a Wi-Fi icon plus the clock,
    // about 80 px wide, which stays inside the circle even at the bar's
    // vertical extremes, and nothing can be appended to the ends any more.
    // The battery left the bar for the edge ring drawn over every screen.
    auto &status_bar = stylesheet.display.status_bar.data;
    status_bar.main.size = StyleSize::RECT_W_PERCENT(100, ROUND_STATUS_BAR_HEIGHT);
    // Pure black: no grey band on the AMOLED (black pixels are unlit).
    status_bar.main.background_color = StyleColor::COLOR(0x000000);
    status_bar.main.text_font = StyleFont::SIZE(18);
    status_bar.flags.enable_main_size_min = 0;
    status_bar.flags.enable_main_size_max = 0;
    status_bar.flags.enable_battery_icon = 0;
    status_bar.flags.enable_battery_label = 0;
    status_bar.icon_common_size = StyleSize::SQUARE(24);

    status_bar.area.num = 1;
    status_bar.area.data[0].size = StyleSize::RECT_PERCENT(100, 100);
    status_bar.area.data[0].layout_column_align = StatusBar::AreaAlign::CENTER;
    status_bar.area.data[0].layout_column_start_offset = 0;
    status_bar.area.data[0].layout_column_pad = 6;
    /* calibrateIconData() sizes every icon against the battery area, so this
     * index must stay valid even though the battery itself is gone. */
    status_bar.battery.area_index = 0;
    status_bar.wifi.area_index = 0;
    status_bar.clock.area_index = 0;

    // Round watch: no phone-style left/right edge back-swipe; GPIO0 goes home.
    stylesheet.manager.flags.enable_gesture_navigation_back = 0;

    // Fit the launcher grid to the 466 px circle. The previous 400 x 400 table
    // was aligned TOP_MID at y=0, so the grid sat ~33 px above centre and the
    // corner cells reached 274 px from the centre against a 233 px radius --
    // ~41 px of every corner icon was cut off by the bezel. Shrinking the image
    // alone did not help (80 px icons still reached 272 px); the table has to be
    // centred AND sized to the circle.
    //
    // 344 x 344 with 104 px cells keeps 3 x 3 = 9 icons per page. Centred on
    // both axes, the worst icon edge reaches 227 px, 5.7 px inside the bezel.
    auto &launcher = stylesheet.display.app_launcher.data;
    launcher.main.y_start = 61;
    launcher.main.size = StyleSize::RECT_W_PERCENT(100, 405);
    launcher.table.size = StyleSize::RECT(344, 344);
    launcher.icon.main.size = StyleSize::SQUARE(104);
    launcher.icon.main.layout_row_pad = 6;
    launcher.icon.image.default_size = StyleSize::SQUARE(72);
    launcher.icon.image.press_size = StyleSize::SQUARE(64);

    return stylesheet;
}

esp_err_t init_nvs()
{
    esp_err_t result = nvs_flash_init();
    /* Enabling NVS encryption makes the previous plaintext contents unreadable,
     * and a truncated or re-keyed partition reports similar errors. The data is
     * already unusable at that point, so wipe once and retry: the watch simply
     * re-provisions Wi-Fi and re-pairs. */
    const bool needs_erase =
        result == ESP_ERR_NVS_NO_FREE_PAGES ||
        result == ESP_ERR_NVS_NEW_VERSION_FOUND ||
        result == ESP_ERR_NVS_XTS_CFG_FAILED ||
        result == ESP_ERR_NVS_XTS_CFG_NOT_FOUND ||
        result == ESP_ERR_NVS_XTS_DECR_FAILED ||
        result == ESP_ERR_NVS_CORRUPT_KEY_PART;
    if (needs_erase) {
        ESP_LOGW(ESP_UTILS_LOG_TAG, "NVS unusable (%s); erasing once", esp_err_to_name(result));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), ESP_UTILS_LOG_TAG, "Erase NVS failed");
        result = nvs_flash_init();
    }
    return result;
}

void update_status_bar_clock(lv_timer_t *timer)
{
    auto *phone = static_cast<Phone *>(lv_timer_get_user_data(timer));
    if (phone == nullptr) {
        return;
    }

    time_t now = 0;
    struct tm time_info = {};
    time(&now);
    localtime_r(&now, &time_info);

    auto *status_bar = phone->getDisplay().getStatusBar();
    if (status_bar == nullptr) {
        return;
    }
    status_bar->setClock(time_info.tm_hour, time_info.tm_min);
}

// Set once the watch face is installed; used to make every gesture wake land
// on the clock instead of whatever screen was up when the panel went dark.
Phone *g_phone = nullptr;
int g_watch_face_id = systems::base::App::APP_ID_MIN - 1;

bool show_watch_face()
{
    if (g_phone == nullptr || g_watch_face_id < systems::base::App::APP_ID_MIN) {
        return false;
    }

    // sendAppEvent() re-enters the manager: a running face is resumed (which
    // pauses the foreground app), a closed one is started again.  This runs on
    // the LVGL task from the screen wake monitor, so the adapter lock is held.
    systems::base::Context::AppEventData event_data = {};
    event_data.id = g_watch_face_id;
    event_data.type = systems::base::Context::AppEventType::START;
    if (!g_phone->sendAppEvent(&event_data)) {
        ESP_UTILS_LOGW("Show watch face failed");
        return false;
    }

    /* The watch face is home, so nothing stays resident behind it. Every other
     * running app is stopped now: a paused app still owns its screen, timers and
     * allocations, and keeping several of those alive is what kept the device
     * from idling cheaply.
     *
     * The face is started first on purpose. Closing an app that is still the
     * active one makes the display load the launcher, which would leave the
     * launcher on screen instead of the clock.
     */
    auto &manager = g_phone->getManager();
    for (int guard = 0; guard < 16; ++guard) {
        systems::base::App *victim = nullptr;
        const uint8_t count = manager.getRunningAppCount();
        for (uint8_t i = 0; i < count; ++i) {
            systems::base::App *app = manager.getRunningAppByIdenx(i);
            if (app != nullptr && app->getId() != g_watch_face_id) {
                victim = app;
                break;
            }
        }
        if (victim == nullptr) {
            break;
        }
        systems::base::Context::AppEventData stop_data = {};
        stop_data.id = victim->getId();
        stop_data.type = systems::base::Context::AppEventType::STOP;
        if (!g_phone->sendAppEvent(&stop_data)) {
            ESP_UTILS_LOGW("Close app %d failed", victim->getId());
            break;
        }
        ESP_UTILS_LOGI("Closed app %d on return to the face", victim->getId());
    }
    return true;
}

bool open_app_by_name(const char *name)
{
    if (g_phone == nullptr || name == nullptr) {
        return false;
    }
    auto &manager = g_phone->getManager();
    for (int id = systems::base::App::APP_ID_MIN; id < 64; ++id) {
        auto *app = manager.getInstalledApp(id);
        if (app == nullptr || strcmp(app->getName(), name) != 0) {
            continue;
        }
        systems::base::Context::AppEventData event_data = {};
        event_data.id = id;
        event_data.type = systems::base::Context::AppEventType::START;
        return g_phone->sendAppEvent(&event_data);
    }
    return false;
}

void on_gesture_wake()
{
    /* Returning to the face closes every other app. While music is playing or
     * a recording is running that would stop it, so the wake just lights the
     * app that is doing the work instead. */
    if (power_mode_background_active() && g_phone != nullptr) {
        auto *active = g_phone->getManager().getActiveApp();
        if (active != nullptr && active->getId() != g_watch_face_id) {
            return;
        }
    }
    (void)show_watch_face();
    /* The face skips its updates while dark; bring the time and date up to
     * date now, so the frame rendered before the panel lights is current. */
    auto *face = esp_brookesia::apps::SquarelineDemo::requestInstance();
    if (face != nullptr) {
        face->refresh();
    }
}

/* Apps used to keep the panel lit for as long as they were in front, so an app
 * left open drained the battery until home was pressed. They now get a longer
 * timeout than the face instead of none. Apps that really need the screen
 * (navigation, a running timer, file transfers) hold keep_awake, which skips
 * this predicate entirely. Loading states (Wi-Fi association, installs) finish
 * well inside the app timeout. */
constexpr uint32_t APP_IDLE_TIMEOUT_MS = CONFIG_WATCH_APP_SCREEN_TIMEOUT_S * 1000U;

bool idle_dim_allowed()
{
    if (g_phone == nullptr) {
        return true;
    }
    auto *active = g_phone->getManager().getActiveApp();
    if (active == nullptr || active->getId() == g_watch_face_id) {
        return true;
    }
    uint32_t timeout = APP_IDLE_TIMEOUT_MS;
    const uint32_t face_timeout = brookesia::screen_wake::idle_timeout_ms();
    if (face_timeout > timeout) {
        timeout = face_timeout;
    }
    lv_display_t *display = lv_display_get_default();
    return display == nullptr || lv_display_get_inactive_time(display) >= timeout;
}

void update_app_demand();

/* The Brookesia gesture detector polls touch every 20 ms and reads the panel on
 * every run: 50 wakeups a second, plus 50 I2C transactions, while the screen is
 * dark and no gesture can even begin. Parking it is the single largest idle
 * saving found so far. */
void on_screen_state(bool on)
{
    /* Slow advertising while dark. Independent of the UI objects below, so it
     * runs first and unconditionally. */
    ble_time_svc_set_screen_on(on);
    /* Drops the animation boost (240 MHz, 16 ms timers) as the panel goes dark. */
    ui_motion_boost_set_screen_on(on);
    /* A demanding app only needs 240 MHz while it is drawing. */
    update_app_demand();
    if (g_phone == nullptr) {
        return;
    }
    auto *gesture = g_phone->getManager().getGesture();
    if (gesture == nullptr) {
        return;
    }
    (void)gesture->setDetectTimerEnabled(on);
    display_perf_monitor_set_dark(!on);
}

// GPIO0 (active low): press returns to the face from anywhere.
constexpr gpio_num_t HOME_BUTTON_GPIO = GPIO_NUM_0;

void poll_home_button()
{
    static bool was_pressed = false;
    const bool pressed = gpio_get_level(HOME_BUTTON_GPIO) == 0;
    const bool edge = pressed && !was_pressed;
    was_pressed = pressed;
    if (!edge || g_phone == nullptr) {
        return;
    }

    auto *active = g_phone->getManager().getActiveApp();
    if (active != nullptr) {
        if (active->getId() == g_watch_face_id) {
            /* Already home: the key still means "back to the clock", so it
             * closes the notification list or quick settings if one is up. */
            auto *face = esp_brookesia::apps::SquarelineDemo::requestInstance();
            if (face != nullptr) {
                face->return_to_clock();
            }
            return;
        }
    }
    (void)show_watch_face();
}

void start_home_button()
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << HOME_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&config) != ESP_OK) {
        ESP_UTILS_LOGW("Home button GPIO config failed");
        return;
    }
    // Ride the monitor tick instead of owning a 100 ms timer: while dark the
    // monitor, the touch read and this poll were three timers stamped a few ms
    // apart, which cost a second LVGL pass every tick.
    brookesia::screen_wake::set_tick_handler(poll_home_button);
}

/* ---------------------------------------------------------- BLE pairing ---- */

/* Passkey overlay. The passkey is generated on the BLE host task, so it is
 * polled here on the LVGL task rather than drawn from the GAP callback.
 *
 * It fades in and out instead of cutting, and once the passkey is gone it says
 * how pairing ended (paired, or not) before it leaves, so the user is not left
 * wondering whether typing the code worked. */
constexpr uint32_t PAIR_FADE_IN_MS = 200;
constexpr uint32_t PAIR_FADE_OUT_MS = 260;
/* Time after the passkey goes away before the outcome is read: the BLE host
 * clears the passkey a moment before it refreshes the bond state. */
constexpr uint32_t PAIR_RESULT_DELAY_MS = 250;
constexpr uint32_t PAIR_HOLD_MS = 1800;
constexpr uint32_t PAIR_ACCENT = 0x27C1A8;
constexpr uint32_t PAIR_OK = 0x30D158;
constexpr uint32_t PAIR_FAIL = 0xFF453A;
constexpr uint32_t PAIR_SECONDARY = 0x8E8E93;

lv_obj_t *g_pair_panel = nullptr;
lv_obj_t *g_pair_content = nullptr;   /* title, code, hint */
lv_obj_t *g_pair_label = nullptr;
lv_obj_t *g_pair_result = nullptr;
uint32_t g_pair_shown_key = 0;
uint32_t g_pair_closed_tick = 0;
bool g_pair_result_shown = false;
bool g_pair_fading_out = false;

void pair_panel_opa_cb(void *obj, int32_t value)
{
    /* Background and text opacity rather than the panel's own opacity: text
     * opacity is inherited by every label on it, and neither forces the
     * full-screen layer that a whole-object opacity would. */
    auto *panel = static_cast<lv_obj_t *>(obj);
    lv_obj_set_style_bg_opa(panel, static_cast<lv_opa_t>(value), 0);
    lv_obj_set_style_text_opa(panel, static_cast<lv_opa_t>(value), 0);
}

void pair_fade(int32_t to, uint32_t duration, lv_anim_completed_cb_t done)
{
    lv_anim_delete(g_pair_panel, pair_panel_opa_cb);
    const int32_t from = lv_obj_get_style_bg_opa(g_pair_panel, LV_PART_MAIN);
    if (!brookesia::screen_wake::is_screen_on() || from == to) {
        pair_panel_opa_cb(g_pair_panel, to);
        if (done != nullptr) {
            done(nullptr);
        }
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_pair_panel);
    lv_anim_set_exec_cb(&a, pair_panel_opa_cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, to > from ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    if (done != nullptr) {
        lv_anim_set_completed_cb(&a, done);
    }
    lv_anim_start(&a);
}

void pair_panel_hidden(lv_anim_t *)
{
    if (g_pair_panel == nullptr || !g_pair_fading_out) {
        return;
    }
    g_pair_fading_out = false;
    lv_obj_add_flag(g_pair_panel, LV_OBJ_FLAG_HIDDEN);
    pair_panel_opa_cb(g_pair_panel, LV_OPA_COVER);
    g_pair_closed_tick = 0;
    g_pair_shown_key = 0;
    g_pair_result_shown = false;
}

void pair_show_result()
{
    g_pair_result_shown = true;
    const bool paired = ble_time_svc_is_connected() && ble_time_svc_has_bond();
    lv_obj_add_flag(g_pair_content, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_static(g_pair_result, paired ? LV_SYMBOL_OK "  Paired" : LV_SYMBOL_CLOSE "  Not paired");
    lv_obj_set_style_text_color(g_pair_result, lv_color_hex(paired ? PAIR_OK : PAIR_FAIL), 0);
    lv_obj_remove_flag(g_pair_result, LV_OBJ_FLAG_HIDDEN);
}

void build_pair_panel()
{
    // On lv_layer_top() so it covers whatever app is open.
    g_pair_panel = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_pair_panel);
    lv_obj_set_size(g_pair_panel, 466, 466);
    lv_obj_center(g_pair_panel);
    lv_obj_set_style_bg_color(g_pair_panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_pair_panel, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_pair_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_pair_panel, LV_OBJ_FLAG_HIDDEN);

    g_pair_content = lv_obj_create(g_pair_panel);
    lv_obj_remove_style_all(g_pair_content);
    lv_obj_set_size(g_pair_content, 360, LV_SIZE_CONTENT);
    lv_obj_center(g_pair_content);
    lv_obj_set_flex_flow(g_pair_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_pair_content, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_pair_content, 10, 0);
    lv_obj_remove_flag(g_pair_content, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *icon = lv_label_create(g_pair_content);
    lv_label_set_text_static(icon, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(PAIR_ACCENT), 0);

    lv_obj_t *title = lv_label_create(g_pair_content);
    lv_label_set_text_static(title, "Pair with phone");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);

    g_pair_label = lv_label_create(g_pair_content);
    lv_label_set_text_static(g_pair_label, "");
    lv_obj_set_style_text_font(g_pair_label, &lv_font_montserrat_44, 0);
    lv_obj_set_style_text_color(g_pair_label, lv_color_hex(PAIR_ACCENT), 0);
    lv_obj_set_style_text_letter_space(g_pair_label, 2, 0);

    lv_obj_t *hint = lv_label_create(g_pair_content);
    lv_label_set_text_static(hint, "Enter this code on your phone");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(PAIR_SECONDARY), 0);

    g_pair_result = lv_label_create(g_pair_panel);
    lv_label_set_text_static(g_pair_result, "");
    lv_obj_set_style_text_font(g_pair_result, &lv_font_montserrat_32, 0);
    lv_obj_center(g_pair_result);
    lv_obj_add_flag(g_pair_result, LV_OBJ_FLAG_HIDDEN);
}

void poll_pairing_passkey(lv_timer_t *)
{
    uint32_t key = 0;
    const bool have = ble_time_svc_pairing_passkey(&key);

    if (!have) {
        // Closed on ENC_CHANGE or disconnect. Keep the panel up briefly so the
        // outcome can be read, then fade it away.
        if (g_pair_panel != nullptr && !lv_obj_has_flag(g_pair_panel, LV_OBJ_FLAG_HIDDEN) &&
                !g_pair_fading_out) {
            if (g_pair_closed_tick == 0) {
                g_pair_closed_tick = lv_tick_get();
            } else {
                const uint32_t elapsed = lv_tick_elaps(g_pair_closed_tick);
                if (!g_pair_result_shown && elapsed >= PAIR_RESULT_DELAY_MS) {
                    pair_show_result();
                } else if (elapsed >= PAIR_HOLD_MS) {
                    g_pair_fading_out = true;
                    pair_fade(LV_OPA_TRANSP, PAIR_FADE_OUT_MS, pair_panel_hidden);
                }
            }
        }
        return;
    }
    g_pair_closed_tick = 0;

    if (g_pair_panel == nullptr) {
        build_pair_panel();
    }

    if (key != g_pair_shown_key) {
        g_pair_shown_key = key;
        lv_label_set_text_fmt(g_pair_label, "%03u %03u", (unsigned)(key / 1000u),
                              (unsigned)(key % 1000u));
    }
    if (g_pair_result_shown) {
        g_pair_result_shown = false;
        lv_obj_add_flag(g_pair_result, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(g_pair_content, LV_OBJ_FLAG_HIDDEN);
    }
    const bool was_hidden = lv_obj_has_flag(g_pair_panel, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden || g_pair_fading_out) {
        g_pair_fading_out = false;
        if (was_hidden) {
            pair_panel_opa_cb(g_pair_panel, LV_OPA_TRANSP);
        }
        lv_obj_remove_flag(g_pair_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_pair_panel);
        // Light the panel so the number is visible if it was dark.
        brookesia::screen_wake::request_wake("ble-pair");
        pair_fade(LV_OPA_COVER, PAIR_FADE_IN_MS, nullptr);
        return;
    }
    lv_obj_move_foreground(g_pair_panel);
    // Light the panel so the number is visible if it was dark.
    brookesia::screen_wake::request_wake("ble-pair");
}

/* The phone can ask the watch to open an app (APP_OPEN, 0xFE0D) so a started
 * navigation lands on NavWatch without the user digging through the launcher.
 * The request is posted by the BLE host task and applied here, on the LVGL
 * task, because opening an app re-enters the app manager. */
void poll_app_open_request(lv_timer_t *)
{
    char name[BLE_TIME_SVC_APP_NAME_MAX + 1];
    if (!ble_time_svc_take_app_open(name, sizeof(name))) {
        return;
    }
    const bool opened = open_app_by_name(name);
    ESP_UTILS_LOGI("App open \"%s\": %s", name, opened ? "ok" : "not installed");
    if (opened) {
        // A dark panel would open the app out of sight.
        brookesia::screen_wake::request_wake("ble-app-open");
    }
}

/* ---------------- Phone notification feed ---------------- */

/* The cards themselves belong to the clock face (see SquarelineDemo): they are
 * children of its screen, so they cannot be drawn over another app, and the face
 * clears them in pause(). This side only moves the BLE queue into the face. */

/* Is the clock face the app in front? HOME resets the active app to nullptr while
 * the launcher is showing, so nullptr must NOT be treated as the face. */
bool on_watch_face()
{
    if (g_phone == nullptr) {
        return false;
    }
    auto *active = g_phone->getManager().getActiveApp();
    return active != nullptr && active->getId() == g_watch_face_id;
}

/* Keys the face held just before the last CLEAR, and when it arrived. The phone
 * sends CLEAR followed by the whole shade every time the link comes back, so a
 * card that reappears within this window is a re-sync of something the user has
 * already been told about, not news. */
uint32_t s_cleared_keys[esp_brookesia::apps::NOTIF_MAX];
size_t s_cleared_count = 0;
int64_t s_cleared_at_us = 0;
constexpr int64_t RESYNC_WINDOW_US = 10 * 1000 * 1000;

bool was_just_cleared(uint32_t key)
{
    if (s_cleared_count == 0 || esp_timer_get_time() - s_cleared_at_us > RESYNC_WINDOW_US) {
        return false;
    }
    for (size_t i = 0; i < s_cleared_count; ++i) {
        if (s_cleared_keys[i] == key) {
            return true;
        }
    }
    return false;
}

/* The BLE task parses the write; this runs on the LVGL task and owns every
 * widget, so nothing here can touch the ATT callback's buffers. */
void poll_notification(lv_timer_t *)
{
    char app[BLE_TIME_SVC_NOTIFY_APP_MAX + 1];
    char title[BLE_TIME_SVC_NOTIFY_TITLE_MAX + 1];
    char text[BLE_TIME_SVC_NOTIFY_TEXT_MAX + 1];
    uint8_t icon[BLE_TIME_SVC_NOTIFY_ICON_MAX];
    bool has_icon = false;
    uint8_t op = BLE_TIME_SVC_NOTIFY_UPSERT;
    uint32_t key = 0;
    /* Only a card the user has not seen yet earns a wake or a ring flash. Edits,
     * removals, clear-all and the re-sync after a reconnect change the list
     * quietly: lighting the panel for each of those cost battery and showed
     * nothing new. */
    bool got_new = false;
    auto *face = esp_brookesia::apps::SquarelineDemo::requestInstance();
    /* Captured before any wake request below changes it. */
    const bool screen_was_on = brookesia::screen_wake::is_screen_on();
    const bool on_face = on_watch_face();

    /* Drain the whole queue each tick: a burst inside one 250 ms window must not
     * be dropped just because only one was read. */
    while (ble_time_svc_take_notification(app, sizeof(app), title, sizeof(title),
                                          text, sizeof(text), icon, sizeof(icon),
                                          &has_icon, &op, &key)) {
        if (face == nullptr) {
            continue;
        }
        /* The face keeps the model whether or not it is on screen, so a card
         * that arrives while another app is in front is remembered and shows
         * when the user returns. */
        if (op == BLE_TIME_SVC_NOTIFY_CLEAR) {
            s_cleared_count = face->notification_keys(s_cleared_keys,
                                                      esp_brookesia::apps::NOTIF_MAX);
            s_cleared_at_us = esp_timer_get_time();
            face->clear_notifications();
            continue;
        }
        if (op == BLE_TIME_SVC_NOTIFY_REMOVE) {
            face->remove_notification(key);
            continue;
        }
        /* A re-synced card goes in quietly: no short look, no wake. */
        const bool resync = was_just_cleared(key);
        const bool is_new =
            face->upsert_notification(key, app, title, text, has_icon ? icon : nullptr, resync);
        if (!is_new || resync) {
            continue;
        }
        got_new = true;
        /* The card has nowhere to go while another app is in front. Signal it
         * on the battery ring instead, the only actuator this board has, and
         * only when the user is actually looking at the screen. */
        if (!on_face && screen_was_on) {
            brookesia::system_status::flash_battery_ring(3);
        }
    }
    if (got_new && on_face) {
        // A new notification is worth seeing even with the panel dark.
        brookesia::screen_wake::request_wake("notification");
    }
}

/* A card swiped away on the wrist must leave the phone's shade too. Called from
 * the face, which owns the key the card was posted under. */
void on_notification_dismissed(uint32_t key)
{
    ble_time_svc_notify_dismiss(key);
}

/* Wi-Fi provisioning reports back through a notify byte; the worker runs off
 * the LVGL task, so the result is polled and pushed from here. */
void poll_wifi_provision_status(lv_timer_t *)
{
    ble_time_svc_poll_wifi_status();
    // Same timer: a NavWatch long press sets a flag the UI task must not act on.
    ble_time_svc_poll_nav_control();
    // The phone asked to end navigation: clear the banner and go back to the
    // watch face instead of leaving a dead map on screen.
    if (ble_time_svc_take_nav_command() == 1) {
        show_watch_face();
    }
}

/* Apps that need real throughput while they are on screen. Everything else
 * keeps the sleeping default (80 MHz + light sleep). MusicPlayer and Recorder
 * are no longer on this list: they claim power_mode_background() themselves,
 * only while audio is actually playing or a recording is running, instead of
 * for as long as they are in front. */
bool is_demanding_app(const char *name)
{
    static const char *const demanding[] = {
        "NavWatch", "SpecAnalyzer",
    };
    if (name == nullptr) {
        return false;
    }
    for (const char *candidate : demanding) {
        if (strcmp(name, candidate) == 0) {
            return true;
        }
    }
    return false;
}

/* Polls the pairing overlay and the phone's app-open request. */
static void poll_active_app(lv_timer_t *timer);

void start_pairing_overlay()
{
    // While dark these three only need to be checked about once a second: the
    // phone-facing events they carry (pairing, app-open, notification) are not
    // latency-critical, and 250 ms each was 12 extra wakes a second. Pairing
    // itself happens with the panel lit, where 250 ms is restored.
    lv_timer_t *passkey_timer = lv_timer_create(poll_pairing_passkey, 250, nullptr);
    lv_timer_t *app_open_timer = lv_timer_create(poll_app_open_request, 250, nullptr);
    lv_timer_t *notify_timer = lv_timer_create(poll_notification, 250, nullptr);
    lv_timer_t *polls[] = {passkey_timer, app_open_timer, notify_timer};
    for (lv_timer_t *timer : polls) {
        brookesia::screen_wake::set_dark_timer(timer, 250, 1000);
    }
    // The app manager is only safe to query from the LVGL task; the power log
    // task reads this copy instead.
    lv_timer_t *active_timer = lv_timer_create(poll_active_app, 1000, nullptr);
    brookesia::screen_wake::set_dark_timer(active_timer, 1000, 1000);
}

/* Power diagnostics: one line every 10 s with battery, foreground app, screen
 * and Wi-Fi state, plus a per-task CPU breakdown every minute. */
/* One-shot audit of the LVGL timer set while the panel is dark.
 *
 * The adapter's worker blocks for lv_timer_handler()'s return value clamped to
 * task_min_delay_ms (5 ms). That is below configEXPECTED_IDLE_TIME_BEFORE_SLEEP
 * (8 ms), so if the value is always tiny every idle window is too short to
 * sleep and the CPU spins awake. Logging the actual value and the periods of
 * every timer names the cause instead of inferring it. */
void dump_lvgl_timers_once()
{
    // Two dumps per boot: one while on USB (sleep suppressed, timer set only),
    // one on battery (the state that actually matters). The battery one is the
    // one that answers whether any LVGL timer keeps the chip out of sleep.
    static bool dumped_usb = false;
    static bool dumped_battery = false;
    if (brookesia::screen_wake::is_screen_on() ||
            esp_timer_get_time() < 15LL * 1000 * 1000) {
        return;
    }

    brookesia::system_status::Snapshot snap;
    const bool have = brookesia::system_status::get_snapshot(snap);
    const bool on_battery = have && !snap.vbus_present && !snap.charging;
    if (on_battery) {
        if (dumped_battery) {
            return;
        }
        dumped_battery = true;
    } else {
        if (dumped_usb) {
            return;
        }
        dumped_usb = true;
    }

    ESP_UTILS_LOGI("lvgl timers (%s): next-in=%u ms (sampled mid-pass)",
                   on_battery ? "battery" : "usb",
                   static_cast<unsigned>(lv_timer_get_time_until_next()));
    const uint32_t now = lv_tick_get();
    for (lv_timer_t *t = lv_timer_get_next(nullptr); t != nullptr;
            t = lv_timer_get_next(t)) {
        const uint32_t since = now - t->last_run;
        ESP_UTILS_LOGI("  timer cb=%p period=%u paused=%d since=%u due=%d",
                       reinterpret_cast<const void *>(t->timer_cb),
                       static_cast<unsigned>(t->period),
                       t->paused ? 1 : 0,
                       static_cast<unsigned>(since),
                       static_cast<int>(t->period) - static_cast<int>(since));
    }
}

void poll_active_app(lv_timer_t *)
{
    dump_lvgl_timers_once();
    const char *name = "-";
    if (g_phone != nullptr) {
        auto *active = g_phone->getManager().getActiveApp();
        if (active != nullptr) {
            name = active->getName();
        }
    }
    power_log_note_active_app(name);
    update_app_demand();
}

/* Demand-driven power: a heavy app holds the CPU at 240 MHz and keeps light
 * sleep off while it is in front and the panel is lit, then everything returns
 * to the sleeping default. Dark, nothing is drawn, so the demand is dropped.
 * Only on change, so the reference count stays balanced. */
void update_app_demand()
{
    const char *name = nullptr;
    if (g_phone != nullptr) {
        auto *active = g_phone->getManager().getActiveApp();
        if (active != nullptr) {
            name = active->getName();
        }
    }
    static bool demanding = false;
    const bool want = is_demanding_app(name) && brookesia::screen_wake::is_screen_on();
    if (want != demanding) {
        demanding = want;
        power_mode_demanding(want);
    }
}

}  // namespace

extern "C" void app_main(void)
{
    ESP_UTILS_LOGI("Starting ESP32-S3-Touch-AMOLED-1.75 Brookesia firmware");
    /* Take the "stay awake" guard BEFORE light sleep is enabled. Otherwise the
     * idle task can sleep during boot, and on this board USB-Serial-JTAG never
     * recovers from light sleep: the console, the app-open path and BLE all
     * come up dead. power_log_start() releases the guard if no cable is in. */
    power_log_boot_guard();
    /* Dynamic frequency scaling plus automatic light sleep: 240 MHz under load,
     * 80 MHz idle, and the CPU parks entirely between wake-ups. Wi-Fi is off by
     * default so the usual light-sleep/Wi-Fi conflict does not apply; BLE holds
     * its own PM lock while it needs the radio. */
    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = 240;
    pm_config.min_freq_mhz = 80;
    pm_config.light_sleep_enable = true;
    const esp_err_t pm_result = esp_pm_configure(&pm_config);
    if (pm_result == ESP_OK) {
        ESP_UTILS_LOGI("Power management: DFS 80-240 MHz");
    } else {
        ESP_UTILS_LOGW("Power management unavailable: %s", esp_err_to_name(pm_result));
    }
    // Kept for the wake manager, which gates the panel's scan-out while dark.
    esp_lcd_panel_handle_t panel = nullptr;
    lv_display_t *display = start_brookesia_display(&panel);
    ESP_UTILS_CHECK_NULL_EXIT(display, "Start display failed");
    LvLock::registerCallbacks([](int timeout_ms) {
        // Keep the signed timeout intact: esp_lv_adapter_lock() treats every
        // negative value (Brookesia uses -1) as an infinite wait.
        return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
    }, []() {
        esp_lv_adapter_unlock();
        return true;
    });

    // Do not allow touches to reach the partially constructed Brookesia tree.
    // The loading root is also clickable, so it continues shielding the home
    // screen during the short Ready hold and fade after input is re-enabled.
    DisplayInputGuard input_guard(display);
    BootLoadingUi boot_loading;
    bool boot_loading_created = false;
    {
        LvLockGuard gui_guard;
        boot_loading_created = boot_loading.create();
        if (boot_loading_created) {
            lv_refr_now(display);
        }
    }
    if (!boot_loading_created) {
        ESP_UTILS_LOGW("P4-style boot loading UI is unavailable");
    } else {
        ESP_UTILS_LOGI("P4-style boot loading UI started");
    }

    // Give the SPI display one complete frame before revealing the AMOLED.
    vTaskDelay(pdMS_TO_TICKS(50));
    const esp_err_t backlight_result = bsp_display_backlight_on();
    if (backlight_result != ESP_OK) {
        ESP_UTILS_LOGW("Turn display on failed: %s", esp_err_to_name(backlight_result));
    }

    BootLoadingFailureGuard boot_failure_guard(boot_loading, display);

    /* Full clock and ~60 Hz timers while a finger or an animation moves the UI,
     * the 80 MHz sleeping default otherwise. Creates an LVGL timer and a
     * display event, so it runs under the LVGL lock. */
    {
        LvLockGuard gui_guard;
        ui_motion_boost_start(display);
        /* Fades each new screen in from black instead of a hard cut. */
        ui_screen_transition_start(display);
    }

#if CONFIG_BROOKESIA_DISPLAY_PERF_LOG
    const esp_err_t perf_result = display_perf_monitor_start(display);
    if (perf_result != ESP_OK) {
        ESP_UTILS_LOGW("Display performance monitor unavailable: %s", esp_err_to_name(perf_result));
    }
#endif

    refresh_boot_loading(boot_loading, "Initializing settings...", 14);
    ESP_UTILS_CHECK_ERROR_EXIT(init_nvs(), "Initialize NVS failed");

    // Apply the saved timezone and restore wall-clock time from the PCF85063
    // before anything reads the clock (status bar starts later).
    const esp_err_t time_result = brookesia::time_service::start();
    if (time_result != ESP_OK) {
        ESP_UTILS_LOGW("Time service unavailable: %s", esp_err_to_name(time_result));
    }

    // Own the board's single IMU before any app adopts it.
    const esp_err_t motion_result = brookesia::motion_service::start();
    if (motion_result != ESP_OK) {
        ESP_UTILS_LOGW("Motion service unavailable: %s", esp_err_to_name(motion_result));
    }

    // Bring up BLE before Wi-Fi initializes the shared radio: the NimBLE
    // controller must own the PHY first for Wi-Fi/BLE coexistence to work.
    const esp_err_t ble_time_result = ble_time_svc_start();
    if (ble_time_result != ESP_OK) {
        ESP_UTILS_LOGW("BLE time service unavailable: %s", esp_err_to_name(ble_time_result));
    }

    refresh_boot_loading(boot_loading, "Mounting SD card...", 22);
    ESP_UTILS_CHECK_ERROR_EXIT(storage_service_init(), "Initialize SD storage service failed");

    refresh_boot_loading(boot_loading, "Loading chat history...", 28);
    const esp_err_t chat_history_result = chat_history_init();
    if (chat_history_result != ESP_OK) {
        ESP_UTILS_LOGW(
            "AIChats SD history unavailable: %s", esp_err_to_name(chat_history_result)
        );
    }

    refresh_boot_loading(boot_loading, "Mounting internal storage...", 34);
    const esp_err_t storage_result = bsp_spiffs_mount();
    if (storage_result != ESP_OK && storage_result != ESP_ERR_INVALID_STATE) {
        ESP_UTILS_LOGW("SPIFFS mount skipped: %s", esp_err_to_name(storage_result));
    }

    // Settings exposes the target-board volume control.  Keep the shell usable
    // if an audio peripheral is unavailable during early hardware bring-up.
    refresh_boot_loading(boot_loading, "Starting audio...", 42);
    const esp_err_t audio_result = bsp_extra_codec_init();
    if (audio_result != ESP_OK) {
        ESP_UTILS_LOGW("Audio initialization skipped: %s", esp_err_to_name(audio_result));
    }

    refresh_boot_loading(boot_loading, "Building home screen...", 52);
    Phone *phone = new (std::nothrow) Phone();
    ESP_UTILS_CHECK_NULL_EXIT(phone, "Create phone failed");
    StatusBar *status_bar = nullptr;

    const Stylesheet round_stylesheet = make_round_display_stylesheet();
    {
        // Keep begin() atomic, then reparent the loading root because
        // Phone::begin() replaces LVGL's system layer.
        LvLockGuard gui_guard;
        ESP_UTILS_CHECK_FALSE_EXIT(
            phone->addStylesheet(round_stylesheet), "Add round display stylesheet failed"
        );
        ESP_UTILS_CHECK_FALSE_EXIT(
            phone->activateStylesheet(round_stylesheet),
            "Activate round display stylesheet failed"
        );
        ESP_UTILS_CHECK_FALSE_EXIT(phone->begin(), "Begin phone failed");
        boot_loading.attachToSystemLayer(display);
    }

    refresh_boot_loading(boot_loading, "Loading application registry...", 62);
    std::vector<systems::base::Manager::RegistryAppInfo> registry_apps;
    {
        LvLockGuard gui_guard;
        ESP_UTILS_CHECK_FALSE_EXIT(
            phone->initAppFromRegistry(registry_apps), "Initialize registry apps failed"
        );
        boot_loading.attachToSystemLayer(display);
    }

    auto install_app = [phone, display, &boot_loading](
                           systems::base::App *app, const char *name
                       ) {
        int app_id = systems::base::App::APP_ID_MIN - 1;
        ESP_UTILS_LOGI("Installing %s", name);
        {
            LvLockGuard gui_guard;
            // Registry entries are typed as base::App. Use the manager's base
            // install path; all registered products here are phone apps and the
            // phone display performs their normal phone-specific setup.
            app_id = phone->getManager().installApp(app);
            boot_loading.attachToSystemLayer(display);
        }
        if (app_id < systems::base::App::APP_ID_MIN) {
            ESP_UTILS_LOGE("Install %s failed", name);
            return false;
        }
        ESP_UTILS_LOGI("Installed %s (id: %d)", name, app_id);
        // Let the LVGL task animate the spinner and apply queued progress before
        // the next application obtains the recursive adapter lock.
        taskYIELD();
        return true;
    };

    // Hardware bring-up tools stay compiled but are kept off the launcher.
    // Set CONFIG_BROOKESIA_SHOW_DEV_APPS=y to bring them back.
    auto is_dev_app = [](const std::string &name) {
#if CONFIG_BROOKESIA_SHOW_DEV_APPS
        (void)name;
        return false;
#else
        return name == "Button Test" || name == "Crosshair";
#endif
    };

    for (auto &[name, app] : registry_apps) {
        if (is_dev_app(name)) {
            ESP_UTILS_LOGI("Hiding developer app %s", name.c_str());
            continue;
        }
        ESP_UTILS_CHECK_FALSE_EXIT(
            install_app(app.get(), name.c_str()), "Install registry app failed"
        );
    }

    // Remember the watch face's id so it can be the boot screen.
    int watch_face_id = systems::base::App::APP_ID_MIN - 1;
    for (auto &[name, app] : registry_apps) {
        if (name == "Clock" && app != nullptr) {
            watch_face_id = app->getId();
            break;
        }
    }

    refresh_boot_loading(boot_loading, "Loading tools...", 72);
#if CONFIG_BROOKESIA_SHOW_DEV_APPS
    ESP_UTILS_CHECK_FALSE_EXIT(
        install_app(apps::SpecAnalyzer::requestInstance(), "SpecAnalyzer"),
        "Install SpecAnalyzer failed"
    );
#endif

    refresh_boot_loading(boot_loading, "Loading media...", 82);
    ESP_UTILS_CHECK_FALSE_EXIT(
        install_app(apps::MusicPlayer::requestInstance(), "MusicPlayer"),
        "Install MusicPlayer failed"
    );
    ESP_UTILS_CHECK_FALSE_EXIT(
        install_app(apps::Recorder::requestInstance(), "Recorder"),
        "Install Recorder failed"
    );
    ESP_UTILS_CHECK_FALSE_EXIT(
        install_app(apps::Timer::requestInstance(), "Timer"),
        "Install Timer failed"
    );

    refresh_boot_loading(boot_loading, "Loading system apps...", 91);
    ESP_UTILS_CHECK_FALSE_EXIT(
        install_app(apps::Settings::requestInstance(), "Settings"),
        "Install Settings failed"
    );

    refresh_boot_loading(boot_loading, "Starting status services...", 96);
    {
        LvLockGuard gui_guard;
        /* A card swiped on the wrist is forwarded to the phone through FE14.
         * Registered once; the face calls it from its own dismiss path. */
        apps::SquarelineDemo::set_notify_dismiss_handler(&on_notification_dismissed);
        lv_timer_t *clock_timer = lv_timer_create(update_status_bar_clock, 1000, phone);
        // Same period lit or dark; registering it only phase-aligns it with the
        // other 1 s timers so it does not cost a separate wake while dark.
        brookesia::screen_wake::set_dark_timer(clock_timer, 1000, 1000);
        status_bar = phone->getDisplay().getStatusBar();

        if (auto *app_launcher = phone->getDisplay().getAppLauncher(); app_launcher != nullptr) {
            if (!app_launcher->applySavedOrder()) {
                ESP_UTILS_LOGW("Restore saved launcher icon order failed");
            }
        }

        // The adapter starts before Brookesia builds its object tree.  Invalidate
        // the completed screen once so the first frame is not dependent on the
        // collection of small dirty regions produced during app installation.
        lv_obj_invalidate(lv_display_get_screen_active(display));
        boot_loading.attachToSystemLayer(display);
    }

    // Start the monitor only after releasing the initialization lock.  Its
    // worker updates LVGL immediately and would otherwise time out waiting for
    // the main task's still-held recursive lock during the first sample.
    const esp_err_t status_result = brookesia::system_status::start(status_bar, 2000);
    if (status_result != ESP_OK) {
        ESP_UTILS_LOGW(
            "Battery/Wi-Fi status monitor unavailable: %s", esp_err_to_name(status_result)
        );
    }

    {
        LvLockGuard gui_guard;
        boot_loading.attachToSystemLayer(display);
        boot_loading.finish();
    }
    boot_failure_guard.dismiss();
    ESP_UTILS_CHECK_ERROR_EXIT(
        esp_lv_adapter_refresh_now(display), "Refresh initial Brookesia frame failed"
    );

    // Wi-Fi callbacks and the status bar service are now initialized, so user
    // interaction can safely enter Settings or launch an application.
    input_guard.enable();

    // Boot into the watch face; HOME / edge-swipe still reach the launcher.
    // startApp() is private to the manager, so go through the public app event.
    g_phone = phone;
    g_watch_face_id = watch_face_id;
    app_router_set_opener(open_app_by_name);
    app_router_set_home_handler(show_watch_face);
    if (watch_face_id >= systems::base::App::APP_ID_MIN) {
        LvLockGuard gui_guard;
        if (!show_watch_face()) {
            ESP_UTILS_LOGW("Start watch face failed; staying on the launcher");
        } else {
            auto *active = phone->getManager().getActiveApp();
            ESP_UTILS_LOGI("Watch face started: %s", active != nullptr ? active->getName() : "(none)");
        }
    }

    // The face is active; keep the AMOLED dark until a double-tap or shake.
    // Every gesture wake re-shows the face, so the panel always lights on the
    // clock even if a launcher page or an app was up when it went dark.
    {
        LvLockGuard gui_guard;
        brookesia::screen_wake::set_gesture_wake_handler(on_gesture_wake);
        brookesia::screen_wake::set_screen_state_handler(on_screen_state);
        brookesia::screen_wake::set_idle_dim_predicate(idle_dim_allowed);
        start_home_button();
        start_pairing_overlay();
        lv_timer_t *wifi_status_timer = lv_timer_create(poll_wifi_provision_status, 500, nullptr);
        // Provisioning status is polled from the BLE service; 1 s while dark is
        // plenty and matches the other phone-facing polls.
        brookesia::screen_wake::set_dark_timer(wifi_status_timer, 500, 1000);
        const esp_err_t wake_result = brookesia::screen_wake::start(display, panel);
        if (wake_result != ESP_OK) {
            ESP_UTILS_LOGW("Screen wake manager unavailable: %s", esp_err_to_name(wake_result));
            bsp_display_brightness_set(100);
        }
        /* start() comes up dark without firing the state handler, so the BLE
         * advertising cadence has to be told the real state once here. */
        ble_time_svc_set_screen_on(brookesia::screen_wake::is_screen_on());
        /* Map transfer listener: follows Wi-Fi and screen state itself. */
        if (file_server_start() != ESP_OK) {
            ESP_UTILS_LOGW("File upload server unavailable");
        }
        // Start the power diagnostics last, once every consumer exists.
        power_log_start(10000);
    }

    ESP_UTILS_LOGI("Brookesia firmware is ready");
    /* The draw buffer is internal RAM, so the amount left after every consumer
     * exists is the real margin for any future buffer or stack growth. Logged
     * once here rather than polled: it never changes meaning at steady state. */
    ESP_UTILS_LOGI("Internal RAM free: %u bytes, largest block %u bytes",
                   static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                   static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
}
