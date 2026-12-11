idf_component_register(
    SRCS "screen_wake.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        esp32_s3_touch_amoled_1_75
        lvgl__lvgl
        log
        motion_service
        esp_lcd
        driver
)
