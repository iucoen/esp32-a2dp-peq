idf_component_register(SRCS "audio_sink_service_i2s.c"
    INCLUDE_DIRS "." REQUIRES audio_dsp
    PRIV_REQUIRES esp_timer esp_driver_i2s esp_driver_gpio esp_ringbuf)
