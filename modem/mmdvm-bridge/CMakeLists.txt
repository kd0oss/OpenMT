cmake_minimum_required(VERSION 3.12)

find_package(PkgConfig REQUIRED)
pkg_check_modules(mariadb REQUIRED IMPORTED_TARGET "mariadb")

project(mmdvm_bridge C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra)
add_compile_definitions(_GNU_SOURCE)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(mmdvm_bridge)

target_link_libraries(mmdvm_bridge PUBLIC PkgConfig::mariadb)
target_link_libraries(mmdvm_bridge PRIVATE util pthread)

target_sources(mmdvm_bridge PRIVATE
    mmdvm_bridge.c
    ../../tools/bridge_common.c
    ../../tools/string_builder.c
    ../../tools/tools.c
    ../../tools/RingBuffer.c
    mmdvm_frames.c
    mode_space.c
)

target_include_directories(mmdvm_bridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ../../tools
)

set_target_properties(mmdvm_bridge PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# Finds the receive offset at which a hotspot board hears a P25 radio (see the start of the source)
add_executable(mmdvm_p25scan
    mmdvm_p25scan.c
    ../../tools/bridge_common.c
    ../../tools/string_builder.c
    ../../tools/tools.c
    ../../tools/RingBuffer.c
    ../../tools/fec_tools.c
    ../../protocols/P25/p25_func.c
)
target_link_libraries(mmdvm_p25scan PRIVATE PkgConfig::mariadb util pthread m)
target_include_directories(mmdvm_p25scan PRIVATE ../../tools ../../protocols/P25)
