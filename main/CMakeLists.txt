idf_component_register(SRCS "main.c" "audio_eq.c"
    PRIV_REQUIRES heap esp_timer bt nvs_flash bt_app_core_utils bredr_app_common_utils
        a2dp_sink_common_utils a2dp_sink_ext_codec_utils audio_dsp audio_output
    INCLUDE_DIRS ".")
