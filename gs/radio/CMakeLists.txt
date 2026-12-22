cmake_minimum_required(VERSION 3.16)
project(gs_radio LANGUAGES C CXX)

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(GS ${ROOT}/components_gs)
set(GS_COMPONENTS_COMMON_DIR ${ROOT}/components/common)
set(USB ${GS}/android_shared)
set(DEVOURER_LIBRARY_ONLY ON)
set(BUILD_SHARED_LIBS OFF)
add_subdirectory(${USB}/devourer devourer EXCLUDE_FROM_ALL)

include(${GS}/openipc/cmake/openipc.cmake)
target_include_directories(openipc_pixelpilot PRIVATE ${GS} ${GS}/shared)
# Only claim USB IDs for the RTL families enabled in this build. Share the
# explicit product list with Android so unrelated USB devices are never probed.
set(allowlist ${USB}/java/com/esp32camfpv/gscommon/RtlUsbDeviceAllowlist.kt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${allowlist})
file(READ ${allowlist} devices)
string(FIND "${devices}" "val MT7612U_DEVICE_IDS" end_rtl)
string(SUBSTRING "${devices}" 0 ${end_rtl} devices)
string(REGEX MATCHALL "0x[0-9A-Fa-f]+ to 0x[0-9A-Fa-f]+" ids "${devices}")
string(REPLACE " to 0x" "" ids "${ids}")
string(REPLACE ";" ", " ids "${ids}")
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/rtl_usb_ids.inc CONTENT "${ids}\n")
configure_file(${GS_PIXELPILOT_DIR}/app/src/main/assets/gs.key ${CMAKE_CURRENT_BINARY_DIR}/gs.key COPYONLY)

add_library(gs_radio STATIC
    ../src/gs_linux_transport_manager.cpp
    ../src/linux_openipc_video_decoder.cpp
    ${USB}/cpp/android_raw_broadcast_transport.cpp
    ${USB}/cpp/android_wifi_scan_transport.cpp
    ${GS_OPENIPC_GLUE_SOURCES})
target_include_directories(gs_radio PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} ../src ${GS} ${GS}/shared ${GS}/utils ${GS}/imgui ${GS_COMPONENTS_COMMON_DIR}
    ${USB} ${USB}/cpp ${GS_OPENIPC_INCLUDE_DIRS})
target_compile_definitions(gs_radio PRIVATE GS_ENABLE_OPENIPC IMGUI_IMPL_OPENGL_ES2)
# Rockchip boards decode OpenIPC H.265/H.264 in the MPP hardware decoder; FFmpeg's
# software decoder cannot keep up there. The Makefile decides (it also links the
# libraries) so both halves of the build agree.
option(GS_ROCKCHIP_MPP "Decode OpenIPC video with Rockchip MPP and RGA" OFF)
if(GS_ROCKCHIP_MPP)
    target_compile_definitions(gs_radio PRIVATE GS_HAVE_ROCKCHIP_MPP)
endif()
target_link_libraries(gs_radio PRIVATE openipc_pixelpilot)
