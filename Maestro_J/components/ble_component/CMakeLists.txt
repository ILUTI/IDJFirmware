idf_component_register(
    SRCS "ble_component.c"
    INCLUDE_DIRS "include"
    REQUIRES bt nvs_component esp_timer idj_restart)
