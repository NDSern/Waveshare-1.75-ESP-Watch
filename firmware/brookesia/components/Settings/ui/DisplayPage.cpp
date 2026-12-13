#include "DisplayPage.hpp"
#include "SettingsUI.hpp"
#include "esp_log.h"
#include "../Settings.hpp"
#include "screen_wake.hpp"

#define ESP_UTILS_LOG_TAG "BS:DisplayPage"
#include "esp_lib_utils.h"

namespace esp_brookesia::apps
{
    DisplayPage *DisplayPage::_instance = nullptr;

    DisplayPage *DisplayPage::requestInstance(bool use_status_bar, bool use_navigation_bar)
    {
        if (_instance == nullptr)
        {
            _instance = new DisplayPage(use_status_bar, use_navigation_bar);
        }
        return _instance;
    }

    namespace
    {
        /* Choices for the "Screen off after" row. Short by design: the panel is
         * the largest single power draw while lit. */
        constexpr uint32_t TIMEOUT_CHOICES_MS[] = {5000, 10000, 15000, 30000};

        void set_timeout_text(lv_obj_t *value_label, uint32_t timeout_ms)
        {
            if (value_label != nullptr) {
                lv_label_set_text_fmt(value_label, "%lu s", static_cast<unsigned long>(timeout_ms / 1000));
            }
        }
    }

    DisplayPage::DisplayPage(bool use_status_bar, bool use_navigation_bar)
        : App("Display", nullptr, true, use_status_bar, use_navigation_bar),
          page_root(nullptr), label(nullptr), timeout_label(nullptr), list1(nullptr)
    {
    }

    DisplayPage::~DisplayPage()
    {
    }

    bool DisplayPage::run()
    {
        ESP_UTILS_LOGD("DisplayPage Run");
        lv_obj_clean(lv_scr_act());

        page_root = settings_ui::create_page(lv_scr_act());
        settings_ui::create_header(page_root, "Display", [](lv_event_t *e) {
            (void)e;
            lv_async_call([](void *param) {
                (void)param;
                Settings::requestInstance()->showRootPage();
            }, nullptr);
        });

        settings_ui::init_list_styles(style_list, style_list_btn, style_list_text, style_list_btn_pressed);
        list1 = settings_ui::create_content_list(page_root);
        lv_obj_add_style(list1, &style_list, LV_PART_MAIN);

        settings_ui::add_section(list1, "Screen", style_list_text);

        lv_obj_t *slider_container = lv_obj_create(list1);
        lv_obj_add_style(slider_container, &style_list_btn, LV_PART_MAIN);
        lv_obj_set_size(slider_container, lv_pct(100), settings_ui::CONTROL_PANEL_HEIGHT);
        lv_obj_set_style_pad_all(slider_container, 20, LV_PART_MAIN);
        lv_obj_clear_flag(slider_container, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(slider_container, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(slider_container);
        lv_label_set_text(title, "Brightness");
        lv_obj_set_style_text_font(title, &lv_font_montserrat_24, LV_PART_MAIN);
        lv_obj_set_style_text_color(title, lv_color_hex(settings_ui::COLOR_PRIMARY_TEXT), LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

        /* The saved level, not the panel's current one, which reads low while
         * the idle dim or a battery cap is in effect. */
        int32_t value = brookesia::screen_wake::user_brightness();
        if (value < 20) {
            value = 20;
        } else if (value > 100) {
            value = 100;
        }

        label = lv_label_create(slider_container);
        lv_label_set_text_fmt(label, "%ld%%", static_cast<long>(value));
        lv_obj_set_style_text_font(label, &lv_font_montserrat_20, LV_PART_MAIN);
        lv_obj_set_style_text_color(label, lv_color_hex(settings_ui::COLOR_ACCENT), LV_PART_MAIN);
        lv_obj_align(label, LV_ALIGN_TOP_RIGHT, 0, 1);

        lv_obj_t *brightness_slider = lv_slider_create(slider_container);
        lv_obj_set_width(brightness_slider, lv_pct(100));
        lv_obj_align(brightness_slider, LV_ALIGN_BOTTOM_MID, 0, -5);
        lv_slider_set_range(brightness_slider, 20, 100);
        lv_slider_set_value(brightness_slider, value, LV_ANIM_OFF);

        settings_ui::style_slider(brightness_slider);
        lv_obj_add_event_cb(brightness_slider, event_handler_cb, LV_EVENT_VALUE_CHANGED, this);

        /* Tap to cycle through the choices; saved across reboots. Apps get a
         * longer timeout of their own (Kconfig) or whichever is longer. */
        lv_obj_t *timeout_row = settings_ui::add_info_row(list1, nullptr, "Screen off after", "", style_list_btn);
        lv_obj_add_flag(timeout_row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_style(timeout_row, &style_list_btn_pressed, LV_STATE_PRESSED);
        timeout_label = lv_obj_get_child(timeout_row, -1);
        set_timeout_text(timeout_label, brookesia::screen_wake::idle_timeout_ms());
        lv_obj_add_event_cb(timeout_row, timeout_click_cb, LV_EVENT_CLICKED, this);
        return true;
    }

    void DisplayPage::event_handler_cb(lv_event_t *e)
    {
        DisplayPage *instance = static_cast<DisplayPage *>(lv_event_get_user_data(e));
        lv_obj_t *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (instance == nullptr || slider == nullptr || !lv_obj_has_class(slider, &lv_slider_class)) {
            return;
        }

        const int32_t value = lv_slider_get_value(slider);
        if (instance->label != nullptr) {
            lv_label_set_text_fmt(instance->label, "%ld%%", static_cast<long>(value));
        }
        /* Through screen_wake, so the dim and wake fades use this level and it
         * is kept across reboots. */
        brookesia::screen_wake::set_user_brightness(static_cast<int>(value));
    }

    void DisplayPage::timeout_click_cb(lv_event_t *e)
    {
        DisplayPage *instance = static_cast<DisplayPage *>(lv_event_get_user_data(e));
        if (instance == nullptr) {
            return;
        }
        const uint32_t current = brookesia::screen_wake::idle_timeout_ms();
        uint32_t next = TIMEOUT_CHOICES_MS[0];
        for (uint32_t choice : TIMEOUT_CHOICES_MS) {
            if (choice > current) {
                next = choice;
                break;
            }
        }
        brookesia::screen_wake::set_idle_timeout_ms(next);
        set_timeout_text(instance->timeout_label, brookesia::screen_wake::idle_timeout_ms());
    }

    bool DisplayPage::back()
    {
        ESP_UTILS_LOGD("DisplayPage Back");
        Settings::requestInstance()->showRootPage();
        return true;
    }

    bool DisplayPage::close()
    {
        ESP_UTILS_LOGD("DisplayPage Close");
        if (page_root != nullptr)
        {
            lv_obj_del(page_root);
            page_root = nullptr;
            label = nullptr;
            timeout_label = nullptr;
            list1 = nullptr;
            settings_ui::reset_list_styles(style_list, style_list_btn, style_list_text, style_list_btn_pressed);
        }
        return true;
    }

} // namespace esp_brookesia::apps
