# Hardware test: read the character clips from the on-board microSD slot and play them on the
# MAX98357A. Build from this directory:  idf.py set-target esp32s3 build flash monitor
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/../../components/sd_audio
    ${CMAKE_CURRENT_LIST_DIR}/../../components/audio_tracks)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(sd_audio_hw_test)
