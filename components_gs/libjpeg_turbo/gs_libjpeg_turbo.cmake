# Static libjpeg-turbo for the GS JPEG decoder (Android native library and Linux `gs`),
# built from the copy vendored with OpenCV (OpenCV/OpenCV/3rdparty/libjpeg-turbo,
# libjpeg-turbo 3.1.2).
#
# OpenCV's own CMakeLists for that directory depends on OpenCV build macros, so this file
# replicates the parts needed here: generated config headers, the 8/12/16-bit sample
# precision object sets (jdmaster.c references the 12/16-bit entry points), and the Arm
# Neon SIMD extensions:
# - Android: every GS app is arm64-v8a only and NDK clang has the full Neon intrinsic set,
#   so the intrinsics implementation is used (no GAS sources).
# - Linux aarch64 / 32-bit Arm: same selection as libjpeg-turbo's simd/CMakeLists.txt.
#   GCC < 12 lacks a full/optimal Neon intrinsic set, so the hybrid GAS + intrinsics
#   implementation is used there (Radxa ZERO 3 and Raspberry Pi OS ship GCC 10/12).
#   32-bit Arm compiles only the SIMD sources with -mfpu=neon; the AArch32 dispatcher
#   checks /proc/cpuinfo at run time, so a CPU without Neon falls back to C.
# - Other Linux CPUs (x86_64 WSL / CI builds): no SIMD. libjpeg-turbo's x86 SIMD needs
#   NASM, and those builds are not on a latency-critical display path.
#
# Defines the static library target gs_libjpeg_turbo; its public include directories
# provide jpeglib.h and the generated jconfig.h.

if(TARGET gs_libjpeg_turbo)
    return()
endif()

if(ANDROID AND NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "gs_libjpeg_turbo: only arm64-v8a is configured for Android (got ${ANDROID_ABI})")
endif()

get_filename_component(GS_LJT_DIR "${CMAKE_CURRENT_LIST_DIR}/../../OpenCV/OpenCV/3rdparty/libjpeg-turbo" ABSOLUTE)
# The sources come from the OpenCV git submodule; a checkout without submodules (for
# example a CI job without `submodules: true`) does not have them.
if(NOT EXISTS "${GS_LJT_DIR}/src/jpeglib.h")
    message(FATAL_ERROR "gs_libjpeg_turbo: ${GS_LJT_DIR} is missing; run `git submodule update --init OpenCV/OpenCV`")
endif()

include(CheckCSourceCompiles)

#===================================================================================
#===================================================================================
# Selects the Arm Neon SIMD configuration of a Linux build (libjpeg-turbo's own checks):
# sets GS_LJT_SIMD_BITS (0 = no SIMD, 32, 64), GS_LJT_NEON_FLAGS (compile flags of the
# SIMD sources), the HAVE_VLD1* results and GS_LJT_NEON_INTRINSICS in the caller's scope.
function(gs_libjpeg_turbo_detect_linux_simd)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" processor)
    set(bits 0)
    set(neon_flags "")
    if(processor MATCHES "^(aarch64|arm64)$")
        set(bits 64)
    elseif(processor MATCHES "^arm")
        # Compile the intrinsics with softfp when the scalar code uses the soft-float
        # ABI and Neon is detected at run time (libjpeg-turbo NEED_SOFTFP_FOR_INTRINSICS).
        check_c_source_compiles("
            #if defined(__ARM_NEON__) || !defined(__linux__)
            #error \"Neon run-time auto-detection will not be used\"
            #endif
            #if __ARM_PCS_VFP == 1
            #error \"float ABI = hard\"
            #endif
            #if __SOFTFP__ != 1
            #error \"float ABI = softfp\"
            #endif
            int main(void) { return 0; }" GS_LJT_NEED_SOFTFP)
        set(neon_flags -mfpu=neon)
        if(GS_LJT_NEED_SOFTFP)
            list(APPEND neon_flags -mfloat-abi=softfp)
        endif()
        string(REPLACE ";" " " CMAKE_REQUIRED_FLAGS "${neon_flags}")
        check_c_source_compiles("
            #include <arm_neon.h>
            int main(int argc, char **argv) {
              uint16x8_t input = vdupq_n_u16((uint16_t)argc);
              uint8x8_t output = vmovn_u16(input);
              return (int)output[0];
            }" GS_LJT_HAVE_NEON)
        if(GS_LJT_HAVE_NEON)
            set(bits 32)
        endif()
    endif()

    set(intrinsics 0)
    if(bits GREATER 0)
        string(REPLACE ";" " " CMAKE_REQUIRED_FLAGS "${neon_flags}")
        check_c_source_compiles("
            #include <arm_neon.h>
            int main(int argc, char **argv) {
              int16_t input[12]; int16x4x3_t output; int i;
              for (i = 0; i < 12; i++) input[i] = (int16_t)argc;
              output = vld1_s16_x3(input); vst3_s16(input, output);
              return (int)input[0];
            }" GS_LJT_HAVE_VLD1_S16_X3)
        check_c_source_compiles("
            #include <arm_neon.h>
            int main(int argc, char **argv) {
              uint16_t input[8]; uint16x4x2_t output; int i;
              for (i = 0; i < 8; i++) input[i] = (uint16_t)argc;
              output = vld1_u16_x2(input); vst2_u16(input, output);
              return (int)input[0];
            }" GS_LJT_HAVE_VLD1_U16_X2)
        check_c_source_compiles("
            #include <arm_neon.h>
            int main(int argc, char **argv) {
              uint8_t input[64]; uint8x16x4_t output; int i;
              for (i = 0; i < 64; i++) input[i] = (uint8_t)argc;
              output = vld1q_u8_x4(input); vst4q_u8(input, output);
              return (int)input[0];
            }" GS_LJT_HAVE_VLD1Q_U8_X4)
        if(GS_LJT_HAVE_VLD1_S16_X3 AND GS_LJT_HAVE_VLD1_U16_X2 AND GS_LJT_HAVE_VLD1Q_U8_X4 AND
           (NOT CMAKE_COMPILER_IS_GNUCC OR NOT CMAKE_C_COMPILER_VERSION VERSION_LESS 12.0.0))
            set(intrinsics 1)
        endif()
    endif()

    set(GS_LJT_SIMD_BITS ${bits} PARENT_SCOPE)
    set(GS_LJT_NEON_FLAGS "${neon_flags}" PARENT_SCOPE)
    set(GS_LJT_NEON_INTRINSICS ${intrinsics} PARENT_SCOPE)
    set(HAVE_VLD1_S16_X3 ${GS_LJT_HAVE_VLD1_S16_X3} PARENT_SCOPE)
    set(HAVE_VLD1_U16_X2 ${GS_LJT_HAVE_VLD1_U16_X2} PARENT_SCOPE)
    set(HAVE_VLD1Q_U8_X4 ${GS_LJT_HAVE_VLD1Q_U8_X4} PARENT_SCOPE)
endfunction()

# A function keeps the configure_file variables (VERSION, CMAKE_PROJECT_NAME, ...) out of
# the including project's scope.
function(gs_add_libjpeg_turbo)
set(GS_LJT_SRC ${GS_LJT_DIR}/src)
set(GS_LJT_GEN ${CMAKE_BINARY_DIR}/gs_libjpeg_turbo)

if(ANDROID)
    set(BUILD "gs-android")
else()
    set(BUILD "gs-linux")
endif()

# --- generated headers (values match a default libjpeg-turbo 3.1.2 Linux/Android build) ---
set(VERSION 3.1.2)
set(COPYRIGHT_YEAR "1991-2025")
set(LIBJPEG_TURBO_VERSION_NUMBER 3001002)
set(JPEG_LIB_VERSION 62)
set(C_ARITH_CODING_SUPPORTED 1)
set(D_ARITH_CODING_SUPPORTED 1)
if(GS_LJT_SIMD_BITS GREATER 0)
    set(WITH_SIMD 1)
else()
    set(WITH_SIMD 0)
endif()
set(HIDDEN "__attribute__((visibility(\"hidden\")))")
set(INLINE "__inline__ __attribute__((always_inline))")
set(THREAD_LOCAL "__thread")
set(CMAKE_PROJECT_NAME "libjpeg-turbo")
set(SIZE_T ${CMAKE_SIZEOF_VOID_P})
set(HAVE_BUILTIN_CTZL 1)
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

# Arm SIMD sources, selected like libjpeg-turbo's simd/CMakeLists.txt.
set(GS_LJT_SIMD_SOURCES "")
set(GS_LJT_SIMD_ASM_SOURCES "")
if(GS_LJT_SIMD_BITS GREATER 0)
    set(GS_LJT_SIMD_SOURCES arm/jcgray-neon.c arm/jcphuff-neon.c arm/jcsample-neon.c
        arm/jdmerge-neon.c arm/jdsample-neon.c arm/jfdctfst-neon.c
        arm/jidctred-neon.c arm/jquanti-neon.c)
    if(GS_LJT_NEON_INTRINSICS)
        list(APPEND GS_LJT_SIMD_SOURCES arm/jccolor-neon.c arm/jidctint-neon.c)
    endif()
    if(GS_LJT_NEON_INTRINSICS OR GS_LJT_SIMD_BITS EQUAL 64)
        list(APPEND GS_LJT_SIMD_SOURCES arm/jidctfst-neon.c)
    endif()
    if(GS_LJT_NEON_INTRINSICS OR GS_LJT_SIMD_BITS EQUAL 32)
        list(APPEND GS_LJT_SIMD_SOURCES arm/aarch${GS_LJT_SIMD_BITS}/jchuff-neon.c
            arm/jdcolor-neon.c arm/jfdctint-neon.c)
    endif()
    list(APPEND GS_LJT_SIMD_SOURCES arm/aarch${GS_LJT_SIMD_BITS}/jsimd.c)
    list(TRANSFORM GS_LJT_SIMD_SOURCES PREPEND ${GS_LJT_DIR}/simd/)
    if(NOT GS_LJT_NEON_INTRINSICS)
        set(GS_LJT_SIMD_ASM_SOURCES ${GS_LJT_DIR}/simd/arm/aarch${GS_LJT_SIMD_BITS}/jsimd_neon.S)
    endif()
endif()

# The decoder is on the video latency path, so it is optimized even in debug builds
# (AGP builds debug APKs as CMake Debug); warnings of the third-party code are silenced.
set(GS_LJT_OPTIONS -O3 -w)
set(GS_LJT_DEFINITIONS NO_GETENV NO_PUTENV)
if(GS_LJT_NEON_INTRINSICS)
    list(APPEND GS_LJT_DEFINITIONS NEON_INTRINSICS)
endif()
set(GS_LJT_INCLUDES ${GS_LJT_GEN} ${GS_LJT_SRC})

add_library(gs_libjpeg_turbo_12 OBJECT ${GS_LJT_12_SOURCES})
target_compile_definitions(gs_libjpeg_turbo_12 PRIVATE ${GS_LJT_DEFINITIONS} BITS_IN_JSAMPLE=12)
add_library(gs_libjpeg_turbo_16 OBJECT ${GS_LJT_16_SOURCES})
target_compile_definitions(gs_libjpeg_turbo_16 PRIVATE ${GS_LJT_DEFINITIONS} BITS_IN_JSAMPLE=16)
set(GS_LJT_TARGETS gs_libjpeg_turbo gs_libjpeg_turbo_12 gs_libjpeg_turbo_16)
set(GS_LJT_SIMD_OBJECTS "")
if(GS_LJT_SIMD_SOURCES)
    add_library(gs_libjpeg_turbo_simd OBJECT ${GS_LJT_SIMD_SOURCES} ${GS_LJT_SIMD_ASM_SOURCES})
    target_compile_definitions(gs_libjpeg_turbo_simd PRIVATE ${GS_LJT_DEFINITIONS})
    if(GS_LJT_NEON_FLAGS)
        target_compile_options(gs_libjpeg_turbo_simd PRIVATE ${GS_LJT_NEON_FLAGS})
    endif()
    list(APPEND GS_LJT_TARGETS gs_libjpeg_turbo_simd)
    set(GS_LJT_SIMD_OBJECTS $<TARGET_OBJECTS:gs_libjpeg_turbo_simd>)
endif()

add_library(gs_libjpeg_turbo STATIC
    ${GS_LJT_8_SOURCES}
    $<TARGET_OBJECTS:gs_libjpeg_turbo_12>
    $<TARGET_OBJECTS:gs_libjpeg_turbo_16>
    ${GS_LJT_SIMD_OBJECTS})
target_compile_definitions(gs_libjpeg_turbo PRIVATE ${GS_LJT_DEFINITIONS})

foreach(GS_LJT_TARGET ${GS_LJT_TARGETS})
    target_compile_options(${GS_LJT_TARGET} PRIVATE ${GS_LJT_OPTIONS})
    target_include_directories(${GS_LJT_TARGET} PRIVATE ${GS_LJT_INCLUDES})
    set_target_properties(${GS_LJT_TARGET} PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
endforeach()
target_include_directories(gs_libjpeg_turbo PUBLIC ${GS_LJT_GEN} ${GS_LJT_SRC})
message(STATUS "gs_libjpeg_turbo: SIMD bits=${GS_LJT_SIMD_BITS} Neon intrinsics=${GS_LJT_NEON_INTRINSICS}")
endfunction()

# SIMD selection runs at file scope: enable_language() inside a function loses the
# language's internal variables (CMake "CMAKE_ASM_COMPILE_OBJECT" not set).
if(ANDROID)
    set(GS_LJT_SIMD_BITS 64)
    set(GS_LJT_NEON_FLAGS "")
    set(GS_LJT_NEON_INTRINSICS 1)
    set(HAVE_VLD1_S16_X3 1)
    set(HAVE_VLD1_U16_X2 1)
    set(HAVE_VLD1Q_U8_X4 1)
else()
    gs_libjpeg_turbo_detect_linux_simd()
endif()
if(GS_LJT_SIMD_BITS GREATER 0 AND NOT GS_LJT_NEON_INTRINSICS)
    enable_language(ASM)
endif()

gs_add_libjpeg_turbo()
