set(PROJ_SRC ${CMAKE_CURRENT_LIST_DIR})

file(GLOB_RECURSE PROJ_SRCS_CPP ${PROJ_SRC}/*.cpp)
file(GLOB_RECURSE PROJ_SRCS_C ${PROJ_SRC}/*.c)
# Exclude BookReader app to save RAM
list(FILTER PROJ_SRCS_CPP EXCLUDE REGEX ".*book_reader.*")
list(FILTER PROJ_SRCS_C EXCLUDE REGEX ".*book_reader.*")

idf_component_register(
    SRCS  ${PROJ_SRCS_CPP} ${PROJ_SRCS_C}
    INCLUDE_DIRS ${PROJ_SRC}
                  ${CMAKE_CURRENT_LIST_DIR}/../brookesia_core
                  ${CMAKE_CURRENT_LIST_DIR}/../brookesia_core/ai_framework/agent
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_core/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_core/data_bus/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_io/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_io/codec_dev_io
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_audio/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp_audio_codec/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp_codec_dev/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp_audio_simple_player/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp-lib-utils/src
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__gmf_ai_audio/include
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp-sr/include/esp32s3
                  /root/enseigne2-firmware/examples/ESP-IDF-v5.5/03_esp-brookesia/managed_components/espressif__esp-sr/src/include
    PRIV_REQUIRES lvgl__lvgl brookesia_core esp_http_client esp_codec_dev
                  esp_wifi nvs_flash esp_event esp_netif esp32_s3_touch_amoled_1_75c driver json
                  esp-sr
)

set_source_files_properties(
    ${PROJ_SRCS_CPP}
    PROPERTIES
        COMPILE_FLAGS "-Wno-missing-field-initializers -Wno-error"
)