cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(vinyl_bridge VERSION "2.1.1")

# OTA custom target: idf.py ota builds + flashes via TCP in one step.
add_custom_target(ota
    COMMAND ${CMAKE_SOURCE_DIR}/tools/ota_flash.py
        ${CMAKE_BINARY_DIR}/vinyl_bridge.bin
    DEPENDS app
    COMMENT "Flash firmware via OTA push (TCP port 5001)"
)
