idf_component_register(SRCS "main.c"
                    PRIV_REQUIRES heap esp_timer bt bt_app_core_utils bredr_app_common_utils a2dp_sink_common_utils audio_dsp
                    PRIV_REQUIRES a2dp_sink_ext_codec_utils a2dp_sink_int_codec_utils
                    INCLUDE_DIRS ".")
