FILE(GLOB_RECURSE app_sources ${CMAKE_CURRENT_SOURCE_DIR}/*.*)
# Host tests (test/host) are built by test/host/build.sh, never into the firmware
FILE(GLOB_RECURSE test_sources ${CMAKE_CURRENT_SOURCE_DIR}/test/*.*)
if(test_sources)
    list(REMOVE_ITEM app_sources ${test_sources})
endif()

list(APPEND EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common)

idf_component_register(SRCS ${app_sources}
                    INCLUDE_DIRS "."
                    REQUIRES esp_timer esp32-camera esp_http_server jomjol_logfile jomjol_image_proc nvs_flash jomjol_fileserver_ota jomjol_controlGPIO)

# esp32-camera (a git submodule) wrapped at link time, see ClassControllCamera.cpp "__wrap_ll_cam_deinit": the camera's
# power-down must not uninstall the shared GPIO ISR service, and its I2S0 module enable is paired with a disable.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=ll_cam_deinit" "-Wl,--wrap=gpio_uninstall_isr_service")
