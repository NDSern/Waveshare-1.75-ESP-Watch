idf_component_register(
    SRCS "wifi_provision.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        system_status
        esp_wifi
        freertos
)
