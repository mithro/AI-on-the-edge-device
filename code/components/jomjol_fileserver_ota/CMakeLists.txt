FILE(GLOB_RECURSE app_sources ${CMAKE_CURRENT_SOURCE_DIR}/*.*)
# Host tests (test/host) are built by test/host/build.sh, never into the firmware
FILE(GLOB_RECURSE test_sources ${CMAKE_CURRENT_SOURCE_DIR}/test/*.*)
if(test_sources)
    list(REMOVE_ITEM app_sources ${test_sources})
endif()

idf_component_register(SRCS ${app_sources}
                    INCLUDE_DIRS "." "../../include" "miniz"
                    REQUIRES vfs esp_http_server app_update esp_http_client nvs_flash jomjol_tfliteclass jomjol_flowcontroll spiffs jomjol_helper jomjol_controlGPIO jomjol_storage)


