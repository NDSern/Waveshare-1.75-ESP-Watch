/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>

#include "systems/phone/esp_brookesia_phone_app.hpp"
#include "lvgl.h"

namespace esp_brookesia::apps {

/** Card cap. Matches the BLE queue depth, so the list never hides a pending one. */
constexpr size_t NOTIF_MAX = 8;
/** Icon mask side in pixels, matching NOTIFY_ICON (0xFE11) on the wire. */
constexpr int NOTIF_ICON_PX = 24;

/**
 * @brief Default watch face: black screen with the local time and date.
 *
 * The component/file name is kept from the original Squareline template so no
 * build wiring has to change, but the SquareLine UI has been removed.
 */
class SquarelineDemo: public systems::phone::App {
public:
    /**
     * @brief Get the singleton instance of the watch face
     *
     * @param use_status_bar Flag to show the status bar
     * @param use_navigation_bar Flag to show the navigation bar
     * @return Pointer to the singleton instance
     */
    static SquarelineDemo *requestInstance(bool use_status_bar = false, bool use_navigation_bar = false);

    ~SquarelineDemo();

    /** Refresh the displayed time and date immediately. */
    void refresh(void);

    /**
     * @brief Collapse the face to a small clock header, or restore it.
     *
     * Compact hides the date, battery, runtime and Wi-Fi dot and shrinks the time
     * so the lower two thirds of the circle are free. Used by the notification
     * list, which needs that space and must own the whole face while it is up.
     */
    void set_compact(bool compact);

    /**
     * @brief Post or replace a notification card.
     *
     * `key` is the phone's stable id for the notification. Posting the same key
     * again replaces that card in place, which is how a messaging app's edit or
     * a progress update does not stack a second card. A new key is inserted at
     * the top, evicting the oldest beyond NOTIF_MAX.
     *
     * The record is kept in the app singleton, so it survives leaving the face
     * and coming back; only the widgets are ephemeral.
     *
     * @param icon 72-byte 1-bit 24x24 mask, or nullptr for a card with no icon.
     * @param quiet Insert without the short look: for a card the user has
     *        already been told about (the re-sync after a reconnect).
     * @return true when `key` was not already showing (a new card), false when
     *         an existing card was updated in place.
     */
    bool upsert_notification(uint32_t key, const char *app, const char *title,
                             const char *text, const uint8_t *icon, bool quiet = false);

    /**
     * Copies the keys of the cards currently held, newest first.
     * @return the number of keys written, at most `cap`.
     */
    size_t notification_keys(uint32_t *out, size_t cap) const;

    /** Drop the card with this key, if present. */
    void remove_notification(uint32_t key);

    /** Drop every notification card and restore the full clock. */
    void clear_notifications(void);

    /**
     * @brief Show or hide the notification list.
     *
     * The face stays a full-size clock while notifications are waiting; an
     * unread badge at 12 o'clock says how many. The list (with the clock shrunk
     * to a header) is opened by tapping the badge or swiping left, and briefly
     * by itself when a new card arrives (a "short look"). It closes on a tap on
     * the small clock, a swipe right, the home key, or after
     * NOTIF_LIST_IDLE_MS without a touch.
     */
    void open_notification_list(bool short_look = false);
    void close_notification_list(void);
    /** Home key on the face: close the list and quick settings, back to the clock. */
    void return_to_clock(void);
    bool notification_list_open(void) const
    {
        return _list_open;
    }

    /** True while at least one card is showing. */
    bool has_notifications(void) const
    {
        return _notif_count_n > 0;
    }

    /**
     * @brief Callback for a card swiped away on the watch.
     *
     * Wired by main.cpp to forward the key to the phone so the shade loses it
     * too. Called with the key the card was posted under.
     */
    using NotifyDismissHandler = void (*)(uint32_t key);
    static void set_notify_dismiss_handler(NotifyDismissHandler handler);

protected:
    SquarelineDemo(bool use_status_bar, bool use_navigation_bar);

    bool run(void) override;
    bool back(void) override;
    bool pause(void) override;
    bool resume(void) override;
    bool close(void) override;

private:
    static SquarelineDemo *_instance;

    static void on_face_gesture(lv_event_t *event);
    static void on_panel_gesture(lv_event_t *event);
    static void on_wifi_switch(lv_event_t *event);
    static void on_ble_switch(lv_event_t *event);
    static void on_brightness_slider(lv_event_t *event);
    static void on_navwatch_click(lv_event_t *event);
    static void hide_panel(lv_obj_t *panel);

    void build_quick_settings(lv_obj_t *screen);
    void refresh_overlays(void);
    /* Quick settings slide in from the top and back out; instant when the
     * face cannot animate (dark panel, another app in front). */
    void show_quick_settings(void);
    void close_quick_settings(bool animated);
    static void on_qs_closed(lv_anim_t *anim);

    /* ---- notification list ---- */
    void build_notification_list(lv_obj_t *screen);
    void build_notification_badge(lv_obj_t *screen);
    /* Forgets the list, count chip, badge and card widgets. With
     * delete_objects the widgets are deleted first (pause: the screen lives on);
     * without it only the pointers are dropped (close: the core deletes them). */
    void drop_notification_widgets(bool delete_objects);
    void relayout_notifications(void);
    void update_notif_count(void);
    void remove_record_at(size_t index);
    void render_model(void);
    void rebuild_cards(void);
    struct NotifRecord;
    lv_obj_t *build_notification_card(const NotifRecord &rec);
    void dismiss_card(lv_obj_t *card);
    /* Takes a card out of _notif_cards (and out of any drag/open state)
     * without deleting it, so it can animate out first. */
    lv_obj_t *detach_card(size_t at);
    /* Folds a detached card away (fading it if asked) and deletes it. */
    void retire_card(lv_obj_t *card, bool fade);
    /* Rebuilds one card in place after a phone-side edit. */
    void replace_card(size_t at);
    void enter_card(lv_obj_t *card);
    void set_card_expanded(lv_obj_t *card, bool expanded);
    void refresh_card_ages(void);

    /* ---- list open/close transition ---- */
    enum class ListPhase : uint8_t { NONE, OUT, IN };
    bool can_animate(void) const;
    void stop_transition(bool reset_styles);
    void transition_list(bool show);
    /* Puts the face in list or clock layout at once (no motion). */
    void apply_list_state(bool show);
    void fade_layout(bool compact, bool in);
    /* The objects that make up one layout; out must hold 8. */
    size_t layout_objects(bool compact, lv_obj_t **out) const;
    static void on_fade_out_done(lv_anim_t *anim);
    static void on_fade_in_done(lv_anim_t *anim);

    static void on_card_pressed(lv_event_t *event);
    static void on_card_pressing(lv_event_t *event);
    static void on_card_released(lv_event_t *event);
    static void on_card_clicked(lv_event_t *event);
    static void on_badge_clicked(lv_event_t *event);
    static void on_time_clicked(lv_event_t *event);
    void sync_badge(void);
    void touch_list(void);

    bool _compact = false;
    /* Re-applies the current mode to freshly built labels. */
    void apply_compact(void);

    lv_obj_t *_time_label = nullptr;
    lv_obj_t *_date_label = nullptr;
    lv_obj_t *_battery_label = nullptr;
    lv_obj_t *_runtime_label = nullptr;
    lv_obj_t *_wifi_dot = nullptr;

    lv_obj_t *_qs_panel = nullptr;
    lv_obj_t *_qs_column = nullptr;
    bool _qs_closing = false;
    lv_obj_t *_wifi_switch = nullptr;
    lv_obj_t *_ble_switch = nullptr;
    lv_obj_t *_wifi_icon = nullptr;
    lv_obj_t *_ble_icon = nullptr;
    lv_obj_t *_wifi_sub = nullptr;
    lv_obj_t *_ble_sub = nullptr;
    lv_obj_t *_brightness_slider = nullptr;

    /**
     * The notification model. Owned by the singleton and independent of any
     * screen, so a card keeps its text, icon and identity while the face is
     * closed. Newest first; the widgets in _notif_cards mirror this by index.
     */
    struct NotifRecord {
        bool used = false;
        uint32_t key = 0;
        char app[32] = {};
        char title[64] = {};
        char text[160] = {};
        uint8_t icon[NOTIF_ICON_PX * NOTIF_ICON_PX / 8] = {};
        bool has_icon = false;
        /* lv_tick when it arrived or last changed, for the "4m" age. */
        uint32_t posted_ms = 0;
    };
    NotifRecord _notif_records[NOTIF_MAX];
    /* Cards the model holds. Kept separate from the widget count so the model can
     * outlive the widgets without the two being confused. */
    size_t _notif_model_n = 0;

    lv_obj_t *_notif_list = nullptr;
    lv_obj_t *_notif_count = nullptr;
    /* Unread badge on the full face; opens the list. */
    lv_obj_t *_notif_badge = nullptr;
    lv_obj_t *_notif_badge_label = nullptr;
    /* List visibility is a user/short-look choice, not "any card exists". */
    bool _list_open = false;
    /* What the screen is showing (or moving to): the list, or the clock.
     * Trails _list_open while a transition runs. */
    bool _list_shown = false;
    ListPhase _phase = ListPhase::NONE;
    /* lv_tick of the last touch in the list, for the idle auto-close. */
    uint32_t _list_touch_ms = 0;
    uint32_t _list_idle_ms = 0;
    /* Widgets only; index 0 mirrors _notif_records[0]. */
    lv_obj_t *_notif_cards[NOTIF_MAX] = {};
    size_t _notif_count_n = 0;
    /* The one expanded card, or nullptr. */
    lv_obj_t *_notif_open = nullptr;

    static NotifyDismissHandler _dismiss_handler;
};

} // namespace esp_brookesia::apps
