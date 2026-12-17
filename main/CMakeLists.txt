idf_component_register(
    SRCS "main.cpp" "a2dp_sink.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES bt nvs_flash esp_timer esp_driver_i2s
)
