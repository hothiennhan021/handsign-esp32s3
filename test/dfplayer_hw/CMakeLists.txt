# Standalone hardware test for the DFPlayer Mini (UART, BUSY pin, SD card, speaker).
# Build from this directory:  idf.py set-target esp32s3 build flash monitor
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../../components)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(dfplayer_hw_test)
