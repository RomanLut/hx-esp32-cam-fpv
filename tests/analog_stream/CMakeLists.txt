cmake_minimum_required(VERSION 3.20)
project(analog_stream CXX C)

find_package(Threads REQUIRED)
set(CMAKE_CXX_STANDARD 20)

set(DEVOURER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components_gs/android_shared/devourer)
set(DEVOURER_LIBRARY_ONLY ON)
foreach(chip JAGUAR1 8814 JAGUAR2_8821C JAGUAR3_8822C 8733B KESTREL_8852B KESTREL_8852C)
  set(DEVOURER_${chip} OFF CACHE BOOL "" FORCE)
endforeach()
# It was off before the RTL8812EU, and older build folders remember that.
set(DEVOURER_JAGUAR3_8822E ON CACHE BOOL "" FORCE)
if(WIN32)
  # Unpacked libusb release: LIBUSB_ROOT/include and LIBUSB_ROOT/VS2022/MS64/dll.
  set(LIBUSB_DLL ${LIBUSB_ROOT}/VS2022/MS64/dll)
  add_library(PkgConfig::libusb SHARED IMPORTED GLOBAL)
  set_target_properties(PkgConfig::libusb PROPERTIES
    IMPORTED_IMPLIB ${LIBUSB_DLL}/libusb-1.0.lib
    IMPORTED_LOCATION ${LIBUSB_DLL}/libusb-1.0.dll
    INTERFACE_INCLUDE_DIRECTORIES "${LIBUSB_ROOT}/include;${LIBUSB_ROOT}/include/libusb-1.0")
elseif(ANDROID)
  set(SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components_gs/android_shared/third_party)
  add_library(PkgConfig::libusb SHARED IMPORTED GLOBAL)
  set_target_properties(PkgConfig::libusb PROPERTIES
    IMPORTED_LOCATION ${SHARED_DIR}/prebuilt/${ANDROID_ABI}/libusb1.0.so
    INTERFACE_INCLUDE_DIRECTORIES ${SHARED_DIR}/include)
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(libusb REQUIRED IMPORTED_TARGET GLOBAL libusb-1.0)
endif()
add_subdirectory(${DEVOURER_DIR} devourer)

set(GS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components_gs)
set(DECODER ${GS_DIR}/shared/gs_analog_decoder.cpp)
if(NOT MSVC)
  set_source_files_properties(${DECODER} PROPERTIES COMPILE_OPTIONS "-O3;-Wall;-Wextra")
endif()
add_executable(analog_stream main.cpp ${DECODER} ${GS_DIR}/android_shared/cpp/realtek_iq_stream.cpp
  ${GS_DIR}/android_shared/cpp/realtek_usb_speed.cpp)
target_include_directories(analog_stream PRIVATE ${DEVOURER_DIR}/hal ${GS_DIR}/shared ${GS_DIR}/android_shared/cpp)
target_link_libraries(analog_stream PRIVATE devourer PkgConfig::libusb)
if(ANDROID)
  target_link_libraries(analog_stream PRIVATE log)
endif()
if(WIN32)
  target_compile_definitions(analog_stream PRIVATE NOMINMAX)
  target_link_libraries(analog_stream PRIVATE winmm)
  add_custom_command(TARGET analog_stream POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${LIBUSB_DLL}/libusb-1.0.dll $<TARGET_FILE_DIR:analog_stream>)
endif()

add_executable(decoder_bench decoder_bench.cpp ${DECODER})
target_include_directories(decoder_bench PRIVATE ${GS_DIR}/shared)

# The decoder can use a second thread.
target_link_libraries(analog_stream PRIVATE Threads::Threads)
target_link_libraries(decoder_bench PRIVATE Threads::Threads)
