idf_component_register(
    SRCS "ze_buddy_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES
        display_service
        esp_timer
        lvgl__lvgl
)
