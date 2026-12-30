cmake_minimum_required(VERSION 3.22)

set(IDF_TARGET "esp32s3" CACHE STRING "reTerminal Sticky target")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sticky_boy)
