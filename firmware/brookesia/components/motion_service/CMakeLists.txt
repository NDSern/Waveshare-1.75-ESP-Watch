idf_component_register(
    SRCS "motion_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        esp32_s3_touch_amoled_1_75
        esp_driver_i2c
        esp_driver_gpio
        freertos
        log
        qmi8658
)
