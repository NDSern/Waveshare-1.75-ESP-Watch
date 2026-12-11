set(PROJ_SRC ${CMAKE_CURRENT_LIST_DIR})

idf_component_register(
    SRCS
        "NavWatch.cpp"
        "map_store.c"
        "map_tiles.c"
        "nav_camera.c"
        "nav_model.c"
        "renderer.c"
        "route_progress.c"
        "ui.c"
        "assets/img_app_navwatch.c"
        "fonts/font_nav_name_24.c"
    INCLUDE_DIRS "." "include"
    REQUIRES brookesia_core esp_timer navwatch_link screen_wake storage_service time_service app_router nvs_flash
    WHOLE_ARCHIVE
)

set_source_files_properties(
    "${PROJ_SRC}/NavWatch.cpp"
    PROPERTIES COMPILE_FLAGS "-Wno-missing-field-initializers"
)
