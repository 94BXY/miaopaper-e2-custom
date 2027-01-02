# esp_tts — Espressif ESP Chinese TTS prebuilt component (ESP32-S3 target).
#
# 上游: https://github.com/espressif/esp-sr/tree/master/esp-tts (Apache-2.0)
#   lib/esp32s3/libesp_tts_chinese.a  — 合成器 / 解析器 / AMR-WB 解码 (~73 KB 链接后)
#   lib/esp32s3/libvoice_set_xiaole.a — 只取 esp_tts_voice_template 成员 (小，不含内嵌语音)；
#                                       真正的小乐语音数据放在 Flash 0x530000 mmap + SD 备份，
#                                       由 mp_tts.c 在运行时 esp_tts_voice_set_init() 装载。
if(NOT IDF_TARGET STREQUAL "esp32s3")
    message(FATAL_ERROR "esp_tts: prebuilt library only available for esp32s3")
endif()

idf_component_register(
    INCLUDE_DIRS "include"
    PRIV_REQUIRES spi_flash
)

add_prebuilt_library(esp_tts_chinese "${CMAKE_CURRENT_LIST_DIR}/lib/esp32s3/libesp_tts_chinese.a"
    PRIV_REQUIRES esp_timer)
add_prebuilt_library(esp_tts_voice_set "${CMAKE_CURRENT_LIST_DIR}/lib/esp32s3/libvoice_set_xiaole.a")

target_link_libraries(${COMPONENT_LIB} INTERFACE esp_tts_chinese esp_tts_voice_set)