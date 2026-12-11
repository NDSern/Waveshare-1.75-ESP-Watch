/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <stdint.h>

#include "lvgl.h"
#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

class Timer : public systems::phone::App {
public:
    static Timer *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);
    ~Timer();

protected:
    Timer(bool use_status_bar, bool use_navigation_bar);

    bool run() override;
    bool back() override;
    bool close() override;
    bool init() override;
    bool deinit() override;
    bool pause() override;
    bool resume() override;

private:
    enum class State : uint8_t {
        Idle,      /* presets visible, nothing counting */
        Editing,   /* manual rollers visible */
        Running,   /* countdown in progress */
        Alert,     /* countdown finished, dismissal pending */
    };

    static Timer *_instance;

    /* Countdown engine. The deadline is the source of truth so the display can
     * be rebuilt from any state and a backgrounded timer still finishes on
     * time. All arithmetic is in microseconds since boot. */
    std::atomic<int64_t> _deadline_us{0};
    std::atomic<int64_t> _duration_us{0};
    std::atomic<State> _state{State::Idle};

    /* One LVGL timer drives both the countdown and the alert check, so the
     * whole thing runs on the LVGL task and never needs a cross-task lock.
     * It is paused whenever nothing is counting. */
    lv_timer_t *_tick_timer = nullptr;

    /* The alert is the run view itself restyled (full red arc + 00:00), not a
     * separate overlay, so there is nothing to route taps through. */
    lv_timer_t *_blink_timer = nullptr;
    bool _alert_lit = false;
    /* True while this app owns the lit double-tap gesture. Tracked so the
     * handler is installed exactly once per mode change. */
    bool _handler_installed = false;

    bool _foreground = false;

    /* Widgets rebuilt by buildUi(), all children of the app screen. */
    lv_obj_t *_presets_view = nullptr;
    lv_obj_t *_editor_view = nullptr;
    lv_obj_t *_running_view = nullptr;
    lv_obj_t *_countdown_label = nullptr;
    lv_obj_t *_progress_arc = nullptr;
    lv_obj_t *_roller_min = nullptr;
    lv_obj_t *_roller_sec = nullptr;
    lv_obj_t *_start_button = nullptr;

    void buildUi();
    void destroyUi();
    void showPresets();
    void showEditor();
    void showRunning();
    void startCountdown(int64_t duration_us);
    void stopCountdown();
    void updateRunningView();

    void armTickTimer();
    void disarmTickTimer();
    void releaseKeepAwake();

    void enterAlert();
    void exitAlert();
    void applyAlertVisuals();
    void startAlertBlink();
    void updateAlertHandler();
    static void blinkTimerCb(lv_timer_t *timer);
    static void onDoubleTap();

    static void tickTimerCb(lv_timer_t *timer);
    static void presetEventCb(lv_event_t *event);
    static void customEventCb(lv_event_t *event);
    static void backToPresetsEventCb(lv_event_t *event);
    static void startEventCb(lv_event_t *event);
};

} // namespace esp_brookesia::apps
