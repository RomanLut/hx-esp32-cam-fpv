# Standalone build of the bundled libjpeg-turbo for the Linux `gs` Makefile, which runs
#   cmake -S components_gs/libjpeg_turbo -B gs/build/libjpeg-turbo
# and links build/libjpeg-turbo/libgs_libjpeg_turbo.a (see gs_libjpeg_turbo.cmake).
cmake_minimum_required(VERSION 3.13)
project(gs_libjpeg_turbo C)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/gs_libjpeg_turbo.cmake)
