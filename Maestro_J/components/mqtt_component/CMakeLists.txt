idf_component_register(
    SRCS "mqtt_component.c"
    INCLUDE_DIRS "include"
    REQUIRES mqtt json esp_timer
)
