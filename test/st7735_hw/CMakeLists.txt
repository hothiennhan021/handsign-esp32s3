# Hardware test: 1.8" ST7735S 128x160 SPI TFT. Shows color fills, an orientation/offset frame and
# color bars, measures the frame rate, then lets you tune rotation/offset/colors from the monitor.
# Build from this directory:  idf.py set-target esp32s3 build flash monitor
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../../components/st7735)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(st7735_hw_test)
