idf_component_register(
    SRCS "ble_time_svc.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        bt
        esp_timer
        time_service
        navwatch_link
        wifi_provision
        remote_input
        system_status
)