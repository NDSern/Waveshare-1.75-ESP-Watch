idf_component_register(
    SRCS "file_server.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_http_server
        esp_netif
        storage_service
        system_status
        screen_wake
)