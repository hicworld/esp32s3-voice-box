idf_component_register(
    SRCS "main.c" "voice_effect.c" "mic_processing.c" "mic_dc_filter.c" "natural_voice.c" "web_control.c" "settings_store.c" "wifi_provision.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_i2s esp_driver_uart esp_wifi esp_netif esp_event esp_http_server
                  esp_timer nvs_flash json
    EMBED_TXTFILES "index.html"
)

# Keep the per-sample audio loops within the 10 ms USB block budget.
set_source_files_properties(main.c voice_effect.c mic_processing.c mic_dc_filter.c natural_voice.c
    PROPERTIES COMPILE_OPTIONS "-O2")
