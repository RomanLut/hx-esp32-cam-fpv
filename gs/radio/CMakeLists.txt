cmake_minimum_required(VERSION 3.16)
project(gs_radio LANGUAGES C CXX)

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(GS ${ROOT}/components_gs)
set(GS_COMPONENTS_COMMON_DIR ${ROOT}/components/common)
set(USB ${GS}/android_shared)
set(DEVOURER_LIBRARY_ONLY ON)
set(BUILD_SHARED_LIBS OFF)
# Devourer builds every Realtek family by default, but the MediaTek MT7612U only on request.
set(DEVOURER_MT7612U ON CACHE BOOL "" FORCE)
# NEON on 32-bit ARM, and a pass of the compiler that makes wrong code there: see gs/Makefile.
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "armv7l")
    add_compile_options(-march=armv7-a -mfpu=neon-vfpv4 -fno-auto-inc-dec)
endif()
add_subdirectory(${USB}/devourer devourer EXCLUDE_FROM_ALL)

include(${GS}/openipc/cmake/openipc.cmake)
target_include_directories(openipc_pixelpilot PRIVATE ${GS} ${GS}/shared)
# Only claim USB IDs of the chip families enabled in this build (Realtek and MT7612U).
# Share the explicit product list with Android so unrelated USB devices are never probed.
set(allowlist ${USB}/java/com/esp32camfpv/gscommon/RtlUsbDeviceAllowlist.kt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${allowlist})
file(READ ${allowlist} devices)
function(gs_write_usb_ids text file)
    string(REGEX MATCHALL "0x[0-9A-Fa-f]+ to 0x[0-9A-Fa-f]+" ids "${text}")
    string(REPLACE " to 0x" "" ids "${ids}")
    string(REPLACE ";" ", " ids "${ids}")
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${file} CONTENT "${ids}\n")
endfunction()
gs_write_usb_ids("${devices}" rtl_usb_ids.inc)
# The adapters the Spectrum, Analog and Walksnail Avatar modes can use.
set(sampling_devices "")
foreach(chip RTL8822B RTL8812E)
    string(FIND "${devices}" "val ${chip}_DEVICE_IDS" begin)
    string(SUBSTRING "${devices}" ${begin} -1 chip_devices)
    string(FIND "${chip_devices}" "    )" end)
    string(SUBSTRING "${chip_devices}" 0 ${end} chip_devices)
    string(APPEND sampling_devices "${chip_devices}")
endforeach()
gs_write_usb_ids("${sampling_devices}" sampling_usb_ids.inc)
# The name of the chip for each ID, for the menu. The first one counts when two chips have the same ID.
set(chip_names "")
string(REGEX MATCHALL "\"[A-Z0-9]+\" to [A-Z0-9]+_DEVICE_IDS" chips "${devices}")
foreach(chip ${chips})
    string(REGEX MATCH "(\"[A-Z0-9]+\") to ([A-Z0-9]+_DEVICE_IDS)" chip "${chip}")
    set(name ${CMAKE_MATCH_1})
    string(FIND "${devices}" "val ${CMAKE_MATCH_2}" begin)
    string(SUBSTRING "${devices}" ${begin} -1 chip_devices)
    string(FIND "${chip_devices}" "    )" end)
    string(SUBSTRING "${chip_devices}" 0 ${end} chip_devices)
    string(REGEX MATCHALL "0x[0-9A-Fa-f]+ to 0x[0-9A-Fa-f]+" ids "${chip_devices}")
    foreach(id ${ids})
        string(REPLACE " to 0x" "" id "${id}")
        string(APPEND chip_names "{${id}, ${name}},\n")
    endforeach()
endforeach()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/usb_chip_names.inc CONTENT "${chip_names}")
configure_file(${GS_PIXELPILOT_DIR}/app/src/main/assets/gs.key ${CMAKE_CURRENT_BINARY_DIR}/gs.key COPYONLY)
# Devourer loads the MT7612U firmware from files when it opens the adapter. The copies in
# /lib/firmware/mediatek are compressed on most distributions, and Devourer cannot read those.
foreach(firmware mt7662.bin mt7662_rom_patch.bin)
    configure_file(${USB}/assets/mt7612u_firmware/${firmware}
                   ${CMAKE_CURRENT_BINARY_DIR}/mt7612u_firmware/${firmware} COPYONLY)
endforeach()

# The Walksnail Avatar mode; the Spectrum mode finds its transmitters with the decoder of it. The flags as on Android.
set(avatar_signal
    ${GS}/avatar/avatar_beacon.cpp
    ${GS}/avatar/avatar_beacon_reader.cpp
    ${GS}/avatar/avatar_decoder.cpp
    ${GS}/avatar/avatar_fft.cpp
    ${GS}/avatar/avatar_finder.cpp
    ${GS}/avatar/avatar_half.cpp
    ${GS}/avatar/avatar_ldpc.cpp
    ${GS}/avatar/avatar_signal.cpp
    ${GS}/avatar/avatar_unfolder.cpp)
set_source_files_properties(${avatar_signal} PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math")
# Calculates with numbers of 16 bits, which the Cortex-A55 of the Radxa ZERO 3 can do. Only used on a processor that has them.
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set_source_files_properties(${GS}/avatar/avatar_half.cpp PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math;-march=armv8.2-a+fp16;-mtune=cortex-a55")
endif()

add_library(gs_radio STATIC
    ../src/gs_linux_transport_manager.cpp
    ../src/gs_linux_radio_slots.cpp
    ../src/linux_openipc_video_decoder.cpp
    ../src/linux_openipc_mp4_playback.cpp
    ../src/linux_rpi_frame_buffers.cpp
    ${USB}/cpp/android_raw_broadcast_transport.cpp
    ${USB}/cpp/android_wifi_scan_transport.cpp
    ${USB}/cpp/android_spectrum_transport.cpp
    ${USB}/cpp/android_analog_transport.cpp
    ${USB}/cpp/android_avatar_transport.cpp
    ${USB}/cpp/realtek_iq_capture.cpp
    ${USB}/cpp/realtek_iq_stream.cpp
    ${USB}/cpp/realtek_usb_speed.cpp
    ${avatar_signal}
    ${GS}/avatar/avatar_link.cpp
    ${GS}/avatar/avatar_receiver.cpp
    ${GS}/avatar/avatar_stream.cpp
    ../src/gs_linux_wfb_usb.cpp
    ${GS_OPENIPC_GLUE_SOURCES})
target_include_directories(gs_radio PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR} ../src ${GS} ${GS}/avatar ${GS}/shared ${GS}/utils ${GS}/imgui ${GS_COMPONENTS_COMMON_DIR}
    ${USB} ${USB}/cpp ${GS_OPENIPC_INCLUDE_DIRS})
target_compile_definitions(gs_radio PRIVATE GS_ENABLE_OPENIPC GS_ENABLE_SPECTRUM=1 GS_ENABLE_ANALOG=1 GS_ENABLE_AVATAR=1 IMGUI_IMPL_OPENGL_ES2
    # Without it recordings end at 2 GB on 32-bit systems.
    _FILE_OFFSET_BITS=64)
# The Makefile detects and links the libraries for Rockchip decoding and Analog recording.
option(GS_ROCKCHIP_ENCODER "Use Rockchip MPP for Analog recordings" OFF)
if(GS_ROCKCHIP_ENCODER)
    target_sources(gs_radio PRIVATE ../src/linux_h265_encoder.cpp)
    target_compile_definitions(gs_radio PRIVATE GS_HAVE_ROCKCHIP_ENCODER)
endif()
option(GS_ROCKCHIP_MPP "Use Rockchip MPP and RGA for playback and live video" OFF)
if(GS_ROCKCHIP_MPP)
    target_compile_definitions(gs_radio PRIVATE GS_HAVE_ROCKCHIP_MPP)
endif()
target_link_libraries(gs_radio PRIVATE openipc_pixelpilot)
