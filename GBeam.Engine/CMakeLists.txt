cmake_minimum_required(VERSION 3.20)
project(gbeam_engine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(BUILD_SHARED_LIBS OFF)

# mbedTLS: crypto only, no programs, no tests, no code generation (the tag ships generated files).
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
add_subdirectory(../third_party/mbedtls ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)

# moonlight-common-c: the GameStream/Sunshine protocol (GPLv3), linked statically, on mbedTLS.
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
add_subdirectory(../third_party/moonlight-common-c ${CMAKE_BINARY_DIR}/common-c EXCLUDE_FROM_ALL)
# Their /WX turns warnings from a newer MSVC into build breaks; that is not ours to fix here.
target_compile_options(moonlight-common-c PRIVATE /WX-)
target_compile_options(enet PRIVATE /WX-)

# Opus: the audio codec of the stream.
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory(../third_party/opus ${CMAKE_BINARY_DIR}/opus EXCLUDE_FROM_ALL)

add_library(gbeam_engine SHARED engine.cpp engine.h)
target_compile_definitions(gbeam_engine PRIVATE GBEAM_ENGINE_BUILD UNICODE _UNICODE)
target_compile_options(gbeam_engine PRIVATE /W3 /permissive- /utf-8)
target_link_libraries(gbeam_engine PRIVATE
    moonlight-common-c opus
    d3d11 dxgi dxguid d2d1 dwrite mfplat mf mfuuid ole32 windowscodecs user32 xinput ws2_32 winmm)

# Built only when asked for (scripts\Test-Engine.ps1); the app never needs it.
add_executable(gbeam_engine_tests EXCLUDE_FROM_ALL tests/engine_tests.cpp)
target_compile_definitions(gbeam_engine_tests PRIVATE GBEAM_ENGINE_BUILD UNICODE _UNICODE)
target_compile_options(gbeam_engine_tests PRIVATE /W3 /permissive- /utf-8)
target_link_libraries(gbeam_engine_tests PRIVATE
    moonlight-common-c opus
    d3d11 dxgi dxguid d2d1 dwrite mfplat mf mfuuid ole32 windowscodecs user32 xinput ws2_32 winmm)
