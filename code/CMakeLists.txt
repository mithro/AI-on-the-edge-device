cmake_minimum_required(VERSION 3.16.0)

list(APPEND EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common components/esp-tflite-micro components/esp-protocols/components/mdns)

ADD_CUSTOM_COMMAND(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/version.cpp
           ${CMAKE_CURRENT_BINARY_DIR}/_version.cpp
    COMMAND ${CMAKE_COMMAND} -P
            ${CMAKE_CURRENT_SOURCE_DIR}/version.cmake)

if(EXISTS "${SDKCONFIG}.defaults")
    if(EXISTS "sdkconfig.defaults")
        set(SDKCONFIG_DEFAULTS "${SDKCONFIG}.defaults;sdkconfig.defaults")
        message(STATUS "-- Using defaults: ${SDKCONFIG_DEFAULTS} + sdkconfig.defaults")
    else()
        set(SDKCONFIG_DEFAULTS "${SDKCONFIG}.defaults")
    endif()
    message(STATUS "-- Using defaults: ${SDKCONFIG_DEFAULTS}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Plain idf.py builds (outside PlatformIO): same defines as [env:esp32cam] in platformio.ini.
if(DEFINED ENV{AIOTE_IDF_BUILD})
    idf_build_set_property(COMPILE_OPTIONS "-DUSE_ESP_IDF;-DUSE_ESP32;-DUSE_ESP32_FRAMEWORK_ESP_IDF;-DBOARD_ESP32CAM_AITHINKER;-DENABLE_MQTT;-DMQTT_ENABLE_SSL;-DMQTT_SUPPORTED_FEATURE_SKIP_CRT_CMN_NAME_CHECK;-DENABLE_INFLUXDB;-DENABLE_WEBHOOK;-DENABLE_SOFTAP;-Wno-nonnull-compare;-Wno-sign-compare;-Wno-unused-but-set-variable;-Wno-unused-variable" APPEND)
    # esp-tflite-micro gets esp-nn from the component manager; here it is a local submodule.
    idf_build_set_property(__COMPONENT_REQUIRES_COMMON esp-nn APPEND)
endif()
project(AI-on-the-edge)
