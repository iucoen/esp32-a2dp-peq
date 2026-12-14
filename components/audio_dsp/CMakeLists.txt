idf_component_register(SRCS "audio_dsp.c" "audio_dsp_profiles.c" "fft.c" "resample_48k.c"
                       INCLUDE_DIRS ".")
option(AUDIO_DSP_USE_SIMD "Use compiler integer vectors for stereo DSP" OFF)
target_compile_definitions(${COMPONENT_LIB} PRIVATE AUDIO_DSP_USE_SIMD=$<BOOL:${AUDIO_DSP_USE_SIMD}>)
