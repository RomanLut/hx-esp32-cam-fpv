# Static libjpeg-turbo for the Android GS native library, built from the copy vendored
# with OpenCV (OpenCV/OpenCV/3rdparty/libjpeg-turbo, libjpeg-turbo 3.1.2).
#
# OpenCV's own CMakeLists for that directory depends on OpenCV build macros, so this file
# replicates the parts needed here: generated config headers, the 8/12/16-bit sample
# precision object sets (jdmaster.c references the 12/16-bit entry points), and the
# AArch64 Neon SIMD extensions. Every Android GS app is arm64-v8a only, and NDK clang has
# the full Neon intrinsic set, so the intrinsics implementation is used (no GAS sources).
#
# Defines the static library target gs_libjpeg_turbo; its public include directories
# provide jpeglib.h and the generated jconfig.h.

if(TARGET gs_libjpeg_turbo)
    return()
endif()

if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "gs_libjpeg_turbo: only arm64-v8a is configured (got ${ANDROID_ABI})")
endif()

get_filename_component(GS_LJT_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../OpenCV/OpenCV/3rdparty/libjpeg-turbo" ABSOLUTE)
# The sources come from the OpenCV git submodule; a checkout without submodules (for
# example a CI job without `submodules: true`) does not have them.
if(NOT EXISTS "${GS_LJT_DIR}/src/jpeglib.h")
    message(FATAL_ERROR "gs_libjpeg_turbo: ${GS_LJT_DIR} is missing; run `git submodule update --init OpenCV/OpenCV`")
endif()

# A function keeps the configure_file variables (VERSION, CMAKE_PROJECT_NAME, ...) out of
# the including app's scope.
function(gs_add_libjpeg_turbo)
set(GS_LJT_SRC ${GS_LJT_DIR}/src)
set(GS_LJT_GEN ${CMAKE_BINARY_DIR}/gs_libjpeg_turbo)

# --- generated headers (values match a default libjpeg-turbo 3.1.2 Linux/Android build) ---
set(VERSION 3.1.2)
set(COPYRIGHT_YEAR "1991-2025")
set(LIBJPEG_TURBO_VERSION_NUMBER 3001002)
set(JPEG_LIB_VERSION 62)
set(C_ARITH_CODING_SUPPORTED 1)
set(D_ARITH_CODING_SUPPORTED 1)
set(WITH_SIMD 1)
set(BUILD "gs-android")
set(HIDDEN "__attribute__((visibility(\"hidden\")))")
set(INLINE "__inline__ __attribute__((always_inline))")
set(THREAD_LOCAL "__thread")
set(CMAKE_PROJECT_NAME "libjpeg-turbo")
set(SIZE_T 8)
set(HAVE_BUILTIN_CTZL 1)
set(HAVE_VLD1_S16_X3 1)
set(HAVE_VLD1_U16_X2 1)
set(HAVE_VLD1Q_U8_X4 1)
configure_file(${GS_LJT_DIR}/jconfig.h.in ${GS_LJT_GEN}/jconfig.h)
configure_file(${GS_LJT_DIR}/jconfigint.h.in ${GS_LJT_GEN}/jconfigint.h)
configure_file(${GS_LJT_DIR}/jversion.h.in ${GS_LJT_GEN}/jversion.h)
configure_file(${GS_LJT_DIR}/simd/arm/neon-compat.h.in ${GS_LJT_GEN}/neon-compat.h @ONLY)

# --- source lists (same split as libjpeg-turbo's own CMakeLists) ---
set(GS_LJT_16_SOURCES jcapistd.c jccolor.c jcdiffct.c jclossls.c jcmainct.c
    jcprepct.c jcsample.c jdapistd.c jdcolor.c jddiffct.c jdlossls.c jdmainct.c
    jdpostct.c jdsample.c jutils.c)
set(GS_LJT_12_SOURCES ${GS_LJT_16_SOURCES} jccoefct.c jcdctmgr.c jdcoefct.c
    jddctmgr.c jdmerge.c jfdctfst.c jfdctint.c jidctflt.c jidctfst.c jidctint.c
    jidctred.c jquant1.c jquant2.c)
set(GS_LJT_8_SOURCES ${GS_LJT_12_SOURCES} jcapimin.c jchuff.c jcicc.c jcinit.c
    jclhuff.c jcmarker.c jcmaster.c jcomapi.c jcparam.c jcphuff.c jctrans.c
    jdapimin.c jdatadst.c jdatasrc.c jdhuff.c jdicc.c jdinput.c jdlhuff.c
    jdmarker.c jdmaster.c jdphuff.c jdtrans.c jerror.c jfdctflt.c jmemmgr.c
    jmemnobs.c jpeg_nbits.c jaricom.c jcarith.c jdarith.c)
list(TRANSFORM GS_LJT_16_SOURCES PREPEND ${GS_LJT_SRC}/)
list(TRANSFORM GS_LJT_12_SOURCES PREPEND ${GS_LJT_SRC}/)
list(TRANSFORM GS_LJT_8_SOURCES PREPEND ${GS_LJT_SRC}/)

set(GS_LJT_SIMD_SOURCES
    arm/jcgray-neon.c arm/jcphuff-neon.c arm/jcsample-neon.c arm/jdmerge-neon.c
    arm/jdsample-neon.c arm/jfdctfst-neon.c arm/jidctred-neon.c arm/jquanti-neon.c
    arm/jccolor-neon.c arm/jidctint-neon.c arm/jidctfst-neon.c
    arm/aarch64/jchuff-neon.c arm/jdcolor-neon.c arm/jfdctint-neon.c
    arm/aarch64/jsimd.c)
list(TRANSFORM GS_LJT_SIMD_SOURCES PREPEND ${GS_LJT_DIR}/simd/)

# The decoder is on the video latency path, so it is optimized even in debug APKs
# (which AGP builds as CMake Debug); warnings of the third-party code are silenced.
set(GS_LJT_OPTIONS -O3 -w)
set(GS_LJT_DEFINITIONS NO_GETENV NO_PUTENV NEON_INTRINSICS)
set(GS_LJT_INCLUDES ${GS_LJT_GEN} ${GS_LJT_SRC})

add_library(gs_libjpeg_turbo_12 OBJECT ${GS_LJT_12_SOURCES})
target_compile_definitions(gs_libjpeg_turbo_12 PRIVATE ${GS_LJT_DEFINITIONS} BITS_IN_JSAMPLE=12)
add_library(gs_libjpeg_turbo_16 OBJECT ${GS_LJT_16_SOURCES})
target_compile_definitions(gs_libjpeg_turbo_16 PRIVATE ${GS_LJT_DEFINITIONS} BITS_IN_JSAMPLE=16)
add_library(gs_libjpeg_turbo_simd OBJECT ${GS_LJT_SIMD_SOURCES})
target_compile_definitions(gs_libjpeg_turbo_simd PRIVATE ${GS_LJT_DEFINITIONS})

add_library(gs_libjpeg_turbo STATIC
    ${GS_LJT_8_SOURCES}
    $<TARGET_OBJECTS:gs_libjpeg_turbo_12>
    $<TARGET_OBJECTS:gs_libjpeg_turbo_16>
    $<TARGET_OBJECTS:gs_libjpeg_turbo_simd>)
target_compile_definitions(gs_libjpeg_turbo PRIVATE ${GS_LJT_DEFINITIONS})

foreach(GS_LJT_TARGET gs_libjpeg_turbo gs_libjpeg_turbo_12 gs_libjpeg_turbo_16 gs_libjpeg_turbo_simd)
    target_compile_options(${GS_LJT_TARGET} PRIVATE ${GS_LJT_OPTIONS})
    target_include_directories(${GS_LJT_TARGET} PRIVATE ${GS_LJT_INCLUDES})
    set_target_properties(${GS_LJT_TARGET} PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
endforeach()
target_include_directories(gs_libjpeg_turbo PUBLIC ${GS_LJT_GEN} ${GS_LJT_SRC})
endfunction()

gs_add_libjpeg_turbo()
