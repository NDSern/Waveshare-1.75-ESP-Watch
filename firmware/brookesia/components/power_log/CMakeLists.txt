idf_component_register(
    SRCS "power_log.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        system_status
        screen_wake
        storage_service
        esp_timer
        esp_wifi
        bsp_extra
        lwip
        esp_hw_support
)