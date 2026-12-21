FILE(GLOB_RECURSE app_sources ${CMAKE_CURRENT_SOURCE_DIR}/*.*)
# Host tests (test/host) are built by test/host/build.sh, never into the firmware
FILE(GLOB_RECURSE test_sources ${CMAKE_CURRENT_SOURCE_DIR}/test/*.*)
if(test_sources)
    list(REMOVE_ITEM app_sources ${test_sources})
endif()

idf_component_register(SRCS ${app_sources}
                    INCLUDE_DIRS "."
                    REQUIRES esp_wifi esp_pm esp_timer nvs_flash jomjol_helper jomjol_mqtt wpa_supplicant jomjol_storage mbedtls)
