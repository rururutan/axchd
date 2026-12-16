cmake_minimum_required(VERSION 3.20)
project(axchd LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

set(LIBCHDR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr")
if(NOT EXISTS "${LIBCHDR_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "Initialize libchdr with: git submodule update --init --recursive")
endif()
add_subdirectory(${LIBCHDR_DIR}/deps/lzma-26.02 ${CMAKE_BINARY_DIR}/deps/lzma EXCLUDE_FROM_ALL)
add_subdirectory(${LIBCHDR_DIR}/deps/miniz-3.1.2 ${CMAKE_BINARY_DIR}/deps/miniz EXCLUDE_FROM_ALL)
add_subdirectory(${LIBCHDR_DIR}/deps/zstd-1.6.0 ${CMAKE_BINARY_DIR}/deps/zstd EXCLUDE_FROM_ALL)

set(LIBCHDR_SOURCES
  ${LIBCHDR_DIR}/src/libchdr_bitstream.c ${LIBCHDR_DIR}/src/libchdr_cdrom.c
  ${LIBCHDR_DIR}/src/libchdr_chd.c ${LIBCHDR_DIR}/src/libchdr_codec_avhuff.c
  ${LIBCHDR_DIR}/src/libchdr_codec_cdfl.c ${LIBCHDR_DIR}/src/libchdr_codec_cdlz.c
  ${LIBCHDR_DIR}/src/libchdr_codec_cdzl.c ${LIBCHDR_DIR}/src/libchdr_codec_cdzs.c
  ${LIBCHDR_DIR}/src/libchdr_codec_flac.c ${LIBCHDR_DIR}/src/libchdr_codec_huff.c
  ${LIBCHDR_DIR}/src/libchdr_codec_lzma.c ${LIBCHDR_DIR}/src/libchdr_codec_zlib.c
  ${LIBCHDR_DIR}/src/libchdr_codec_zstd.c ${LIBCHDR_DIR}/src/libchdr_flac.c
  ${LIBCHDR_DIR}/src/libchdr_huffman.c)

add_library(axchd SHARED src/axchd.cpp src/chddecode.cpp src/chddecode.h src/axchd.def ${LIBCHDR_SOURCES})
target_include_directories(axchd PRIVATE ${LIBCHDR_DIR}/include ${LIBCHDR_DIR}/src)
target_link_libraries(axchd PRIVATE chdr-lzma miniz zstd)
target_compile_definitions(axchd PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN WANT_RAW_DATA_SECTOR=1 WANT_SUBCODE=1 VERIFY_BLOCK_CRC=1 LOWRAM_TARGET=0 _CRT_SECURE_NO_WARNINGS)
if(MSVC)
  target_compile_options(axchd PRIVATE /W4 /utf-8)
endif()
set_target_properties(axchd PROPERTIES PREFIX "" SUFFIX ".sph" OUTPUT_NAME "axchd")
