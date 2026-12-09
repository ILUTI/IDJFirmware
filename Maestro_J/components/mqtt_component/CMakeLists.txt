idf_component_register(
    SRCS "mqtt_component.c" "mqtt_log.c"
    INCLUDE_DIRS "include"
    REQUIRES mqtt json esp_timer idj_restart
)
