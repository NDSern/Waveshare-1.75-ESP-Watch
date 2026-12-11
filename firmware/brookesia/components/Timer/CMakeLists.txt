idf_component_register(
    SRCS
        "Timer.cpp"
        "TimerIcon.cpp"
    INCLUDE_DIRS ${CMAKE_CURRENT_LIST_DIR}
    REQUIRES brookesia_core screen_wake system_status esp_timer
)

set_source_files_properties(
    "Timer.cpp"
    "TimerIcon.cpp"
    PROPERTIES COMPILE_FLAGS "-Wno-missing-field-initializers"
)
