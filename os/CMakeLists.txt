cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# ESP32 + ILI9341 (tools/esp32.sh): un file di lock suo, cosi' le build per l'S3 non cambiano
if(IDF_TARGET STREQUAL "esp32")
    idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_CURRENT_LIST_DIR}/dependencies.lock.esp32")
endif()
project(nucleo)
