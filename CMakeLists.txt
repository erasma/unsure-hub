cmake_minimum_required(VERSION 3.16)
set(PROJECT_VER "1.0.0")
# The firmware is in src/, the default of PlatformIO, instead of main/
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/src")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sureflap_hub)
