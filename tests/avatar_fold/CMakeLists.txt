cmake_minimum_required(VERSION 3.20)
project(avatar_fold CXX C)

find_package(Threads REQUIRED)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(GS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components_gs)

# The decoder of the ground station. MSVC does not know its vector types, but clang-cl does.
if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES Clang)
  set(UNIT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../unit)
  add_library(decoder STATIC ${UNIT_DIR}/avatar_test_signal.cpp
    ${GS_DIR}/avatar/avatar_decoder.cpp ${GS_DIR}/avatar/avatar_fft.cpp ${GS_DIR}/avatar/avatar_half.cpp ${GS_DIR}/avatar/avatar_ldpc.cpp ${GS_DIR}/avatar/avatar_signal.cpp
    ${GS_DIR}/avatar/avatar_unfolder.cpp)
  target_include_directories(decoder PUBLIC ${GS_DIR}/avatar ${UNIT_DIR})
  if(MSVC)
    target_compile_options(decoder PUBLIC /clang:-O3 /clang:-ffast-math)
  else()
    target_compile_options(decoder PUBLIC -O3 -ffast-math)
  endif()
  target_link_libraries(decoder PUBLIC Threads::Threads)
  foreach(tool blocks pieces)
    add_executable(${tool} ${tool}.cpp)
    target_link_libraries(${tool} PRIVATE decoder)
  endforeach()
endif()

if(WIN32 OR ANDROID)
  set(DEVOURER_DIR ${GS_DIR}/android_shared/devourer)
  set(DEVOURER_LIBRARY_ONLY ON)
  foreach(chip JAGUAR1 8814 JAGUAR2_8821C JAGUAR3_8822C 8733B KESTREL_8852B KESTREL_8852C)
    set(DEVOURER_${chip} OFF CACHE BOOL "" FORCE)
  endforeach()
  add_library(PkgConfig::libusb SHARED IMPORTED GLOBAL)
  if(WIN32)
    # Unpacked libusb release: LIBUSB_ROOT/include and LIBUSB_ROOT/VS2022/MS64/dll.
    set(LIBUSB_DLL ${LIBUSB_ROOT}/VS2022/MS64/dll)
    set_target_properties(PkgConfig::libusb PROPERTIES
      IMPORTED_IMPLIB ${LIBUSB_DLL}/libusb-1.0.lib
      IMPORTED_LOCATION ${LIBUSB_DLL}/libusb-1.0.dll
      INTERFACE_INCLUDE_DIRECTORIES "${LIBUSB_ROOT}/include;${LIBUSB_ROOT}/include/libusb-1.0")
    set(SYSTEM_LIBRARIES winmm)
  else()
    set(LIBUSB_DIR ${GS_DIR}/android_shared/third_party)
    set_target_properties(PkgConfig::libusb PROPERTIES
      IMPORTED_LOCATION ${LIBUSB_DIR}/prebuilt/${ANDROID_ABI}/libusb1.0.so
      INTERFACE_INCLUDE_DIRECTORIES ${LIBUSB_DIR}/include)
    set(SYSTEM_LIBRARIES log)
  endif()
  add_subdirectory(${DEVOURER_DIR} devourer)
  add_executable(record record.cpp ${GS_DIR}/android_shared/cpp/realtek_iq_stream.cpp)
  set(STREAM_DIR ${GS_DIR}/android_shared/cpp)
  target_include_directories(record PRIVATE ${DEVOURER_DIR}/hal ${STREAM_DIR})
  target_compile_definitions(record PRIVATE NOMINMAX)
  target_link_libraries(record PRIVATE devourer PkgConfig::libusb ${SYSTEM_LIBRARIES})

  # With the ground station's own link and receiver.
  if(TARGET decoder)
    set(AVATAR_DIR ${GS_DIR}/avatar)
    add_library(recorder STATIC recorder.cpp ${STREAM_DIR}/realtek_iq_stream.cpp
      ${AVATAR_DIR}/avatar_beacon.cpp ${AVATAR_DIR}/avatar_link.cpp ${AVATAR_DIR}/avatar_receiver.cpp ${AVATAR_DIR}/avatar_stream.cpp)
    target_include_directories(recorder PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${DEVOURER_DIR}/hal ${STREAM_DIR})
    target_compile_definitions(recorder PUBLIC NOMINMAX)
    target_link_libraries(recorder PUBLIC decoder devourer PkgConfig::libusb ${SYSTEM_LIBRARIES})
    foreach(tool full link)
      add_executable(${tool} ${tool}.cpp)
      target_link_libraries(${tool} PRIVATE recorder)
    endforeach()
  endif()
  foreach(tool record full link)
    if(WIN32 AND TARGET ${tool})
      add_custom_command(TARGET ${tool} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${LIBUSB_DLL}/libusb-1.0.dll $<TARGET_FILE_DIR:${tool}>)
    endif()
  endforeach()
endif()
