# Standalone hardware test for the MAX98357A I2S amplifier + speaker.
# Build from this directory:  idf.py set-target esp32s3 build flash monitor
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(max98357a_hw_test)
