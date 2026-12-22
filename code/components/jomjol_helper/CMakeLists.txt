FILE(GLOB_RECURSE app_sources ${CMAKE_CURRENT_SOURCE_DIR}/*.*)
# Host tests (test/host) are built by test/host/build.sh, never into the firmware
FILE(GLOB_RECURSE test_sources ${CMAKE_CURRENT_SOURCE_DIR}/test/*.*)
if(test_sources)
    list(REMOVE_ITEM app_sources ${test_sources})
endif()

idf_component_register(SRCS ${app_sources}
                    INCLUDE_DIRS "."
                    REQUIRES esp_timer esp-tflite-micro jomjol_logfile fatfs sdmmc vfs jomjol_storage)
