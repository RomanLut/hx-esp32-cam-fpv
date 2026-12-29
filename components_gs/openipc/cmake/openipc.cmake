# OpenIPC (wfb-ng / PixelPilot) support for the Android and Linux ground stations.
#
# Included by components_gs/android_shared/cmake/gs_android_native.cmake when
# GS_ENABLE_OPENIPC is ON. Defines:
#   openipc_pixelpilot   static library: the PixelPilot / wfb-ng sources the GS reuses
#                        unmodified from the external/PixelPilot submodule
#   GS_OPENIPC_GLUE_SOURCES, GS_OPENIPC_INCLUDE_DIRS
#                        GS-side glue compiled into android_gs_core
#
# PixelPilot is never modified. Only these files are
# compiled from it (StaLink.cpp is the OpenIPC APFPV station); WfbngLink.cpp,
# VideoPlayer.cpp, VideoDecoder.cpp, RxFrame.cpp, the audio decoder and the mavlink module
# are replaced by GS glue.
# wfb-ng's radiotap.c is not compiled: the vendored devourer's Radiotap.c defines the
# same iterator symbols. libpcap is not linked: rx.cpp only calls it from wfb-ng's
# pcap Receiver, which the GS never constructs (cpp/pcap_stubs.c).

get_filename_component(GS_OPENIPC_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_filename_component(GS_OPENIPC_REPO_ROOT "${GS_OPENIPC_DIR}/../.." ABSOLUTE)
set(GS_PIXELPILOT_DIR ${GS_OPENIPC_REPO_ROOT}/external/PixelPilot)
set(GS_PP_WFB ${GS_PIXELPILOT_DIR}/app/wfbngrtl8812/src/main/cpp)
set(GS_PP_VIDEO ${GS_PIXELPILOT_DIR}/app/videonative/src/main/cpp)

if(NOT EXISTS ${GS_PP_WFB}/wfb-ng/src/rx.cpp)
    message(FATAL_ERROR
        "OpenIPC support needs the PixelPilot submodule and its wfb-ng submodule:\n"
        "  git submodule update --init external/PixelPilot\n"
        "  git -C external/PixelPilot submodule update --init app/wfbngrtl8812/src/main/cpp/wfb-ng\n"
        "or configure with -DGS_ENABLE_OPENIPC=OFF.")
endif()

# PixelPilot's sources include devourer by relative path ("devourer/src/IRtlDevice.h"),
# which a compiler resolves next to the including file first, i.e. in PixelPilot's own
# (pinned, older) devourer submodule when somebody checked it out. Build-tree copies
# in the build tree make those includes go through the include path, where compat/ maps
# the old names onto the vendored devourer. CONFIGURE_DEPENDS re-globs on every build, and
# configure_file only rewrites a copy whose source changed.
file(GLOB GS_PP_WFB_FILES CONFIGURE_DEPENDS ${GS_PP_WFB}/*.cpp ${GS_PP_WFB}/*.h ${GS_PP_WFB}/*.hpp)
set(GS_PP_COPY ${CMAKE_BINARY_DIR}/openipc_pixelpilot)
foreach(f ${GS_PP_WFB_FILES})
    get_filename_component(name ${f} NAME)
    if(NOT ANDROID AND name STREQUAL "TxFrame.cpp")
        # Bionic's internal headers redeclare glibc's pollfd, timeval and iovec.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${f}")
        file(READ "${f}" tx)
        string(REPLACE "<asm-generic/poll.h>" "<poll.h>" tx "${tx}")
        string(REPLACE "<bits/ioctl.h>" "<sys/ioctl.h>" tx "${tx}")
        string(REPLACE "<linux/time.h>" "<sys/time.h>" tx "${tx}")
        string(REPLACE "<linux/uio.h>" "<sys/uio.h>" tx "${tx}")
        string(REPLACE "<sys/endian.h>" "<endian.h>" tx "${tx}")
        file(GENERATE OUTPUT "${GS_PP_COPY}/${name}" CONTENT "${tx}")
    else()
        configure_file(${f} ${GS_PP_COPY}/${name} COPYONLY)
    endif()
endforeach()

add_library(openipc_pixelpilot STATIC
    ${GS_PP_WFB}/wfb-ng/src/zfex.c
    ${GS_PP_WFB}/wfb-ng/src/rx.cpp
    ${GS_PP_WFB}/wfb-ng/src/wifibroadcast.cpp
    ${GS_PP_COPY}/TxFrame.cpp
    ${GS_PP_COPY}/SignalQualityCalculator.cpp
    ${GS_PP_COPY}/StaLink.cpp
    ${GS_PP_VIDEO}/parser/H26XParser.cpp
    ${GS_PP_VIDEO}/parser/ParseRTP.cpp
    ${GS_OPENIPC_DIR}/cpp/pcap_stubs.c
)
# compat/ must come before the PixelPilot directory, which also holds PixelPilot's
# devourer/ submodule path.
target_include_directories(openipc_pixelpilot BEFORE PUBLIC
    ${GS_OPENIPC_DIR}/compat
    ${GS_PP_COPY}
    ${GS_PP_WFB}
    ${GS_PP_WFB}/wfb-ng
    ${GS_PP_WFB}/include
    ${GS_PP_VIDEO}
)
target_compile_definitions(openipc_pixelpilot PRIVATE
    __WFB_RX_SHARED_LIBRARY__
    PREINCLUDE_FILE=<${GS_PP_WFB}/wfb_log.h>
    ZFEX_UNROLL_ADDMUL_SIMD=8
    ZFEX_INLINE_ADDMUL
    ZFEX_INLINE_ADDMUL_SIMD
)
set_property(TARGET openipc_pixelpilot PROPERTY CXX_STANDARD 20)
if(ANDROID OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|armv7)")
    target_compile_definitions(openipc_pixelpilot PRIVATE ZFEX_USE_ARM_NEON)
endif()
if(ANDROID)
    target_compile_options(openipc_pixelpilot PRIVATE
        -fno-omit-frame-pointer
        $<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>
        -Wno-everything)

    add_library(openipc_sodium_prebuilt SHARED IMPORTED)
    set_target_properties(openipc_sodium_prebuilt PROPERTIES
        IMPORTED_LOCATION ${GS_PP_WFB}/libs/${ANDROID_ABI}/libsodium.so)

    find_library(openipc-log-lib log)
    target_link_libraries(openipc_pixelpilot PUBLIC devourer openipc_sodium_prebuilt ${openipc-log-lib})
else()
    # Select PixelPilot's quiet queue diagnostics and forward warnings to GS.
    # Its desktop fallback writes several lines to stderr per RTP packet.
    set(queue_header ${GS_PP_VIDEO}/BufferedPacketQueue.h)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${queue_header})
    file(READ ${queue_header} queue)
    string(REPLACE "defined(__ANDROID__) || defined(__ANDROID_API__)" "1" queue "${queue}")
    file(GENERATE OUTPUT ${GS_PP_COPY}/LinuxBufferedPacketQueue.h CONTENT "${queue}")
    target_include_directories(openipc_pixelpilot PUBLIC ${GS_OPENIPC_DIR}/compat/linux)
    target_link_libraries(openipc_pixelpilot PUBLIC devourer sodium)
endif()

set(GS_OPENIPC_INCLUDE_DIRS ${GS_OPENIPC_DIR}/cpp)
set(GS_OPENIPC_GLUE_SOURCES
    ${GS_OPENIPC_DIR}/cpp/openipc_wfb_frame.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_wfb_link.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_access_unit.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_h265_repair.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_sps.cpp
    $<$<BOOL:${ANDROID}>:${GS_OPENIPC_DIR}/cpp/openipc_video_decoder.cpp>
    ${GS_OPENIPC_DIR}/cpp/openipc_telemetry.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_mp4_recorder.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_stream_recorder.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_picture_recorder.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_fmp4_reader.cpp
    $<$<BOOL:${ANDROID}>:${GS_OPENIPC_DIR}/cpp/openipc_mp4_playback.cpp>
    ${GS_OPENIPC_DIR}/cpp/openipc_session.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_tunnel_tcp.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_camera_control.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_transport_base.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_wfb_transport.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_wfb_key.cpp
    ${GS_OPENIPC_DIR}/cpp/openipc_apfpv_transport.cpp
    ${GS_COMPONENTS_COMMON_DIR}/msp_stream_parser.cpp
    ${GS_COMPONENTS_COMMON_DIR}/msp_displayport.cpp
)

# The default gs.key pairs with OpenIPC's default drone.key. It is packaged from the
# submodule (not copied into this repository) by the Gradle script, see
# components_gs/android_shared/gradle/gs_android_app.gradle.
