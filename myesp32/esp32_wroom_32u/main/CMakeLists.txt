# Define source files — 网络收音机 only（无小智对话框架）
set(SOURCES "audio/audio_codec.cc"
            "audio/bt_audio_manager.cc"
            "audio/radio_player.cc"
            "audio/m3u8_player.cc"
            "audio/helix_aac_dec.cc"
            "audio/helix_mp3_dec.cc"
            "audio/mp3_player.cc"
            "audio/m4a_player.cc"
            "audio/flac_player.cc"
            "display/oled_display.cc"
            "wifi_setup.cc"
            "main.cc"
            )

set(INCLUDE_DIRS "." "audio" "display")

idf_component_register(SRCS ${SOURCES}
                    INCLUDE_DIRS ${INCLUDE_DIRS}
                    PRIV_REQUIRES
                        esp_pm
                        esp_timer
                        esp_netif
                        esp_driver_gpio
                        esp_driver_ledc
                        esp_driver_i2s
                        esp_driver_i2c
                        esp_lcd
                        mbedtls
                        esp_littlefs
                        esp_http_client
                        esp_http_server
                        wifi_config
                        esp_wifi
                        nvs_flash
                        bt
                        espressif__cjson
                        libhelix_aac
                        libhelix_mp3
                        espressif__esp_audio_codec
                        espressif__esp_audio_effects
                    )

target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
)
