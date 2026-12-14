idf_component_register(
    SRCS "combustion.c"
    INCLUDE_DIRS "include"
    REQUIRES bt esp_timer grill_state cooklog nvs_flash
)
