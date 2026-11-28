# Minimum required CMake version
cmake_minimum_required(VERSION 3.12)

# Use PkgConfig to find the mariadb client library
find_package(PkgConfig REQUIRED)
pkg_check_modules(mariadb REQUIRED IMPORTED_TARGET "mariadb")

# Project name and language
project(m17_gateway CXX C)

# Define an executable target (sources will be added later)
add_executable(m17_gateway)

# Link the MariaDB library to your executable
target_link_libraries(m17_gateway PUBLIC PkgConfig::mariadb)

# libm17, the M17 Project's library (../libm17)
include(${CMAKE_CURRENT_SOURCE_DIR}/../libm17/libm17_sources.cmake)

# Link the source files from the src/ directory to the target
target_sources(m17_gateway PRIVATE
    ./m17gateway.cpp
    ../../../tools/tools.c
    ../../../tools/string_builder.c
    ../../../tools/RingBuffer.c
    ../m17wrap/M17Wrap.cpp
    ${LIBM17_SOURCES}
)
target_link_libraries(m17_gateway PUBLIC m)

# Specify the directory where header files are located
target_include_directories(m17_gateway PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ../../../tools
    ..
    ../m17wrap
    ../libm17
)

# Optional: Change the output directory for the executable
set_target_properties(m17_gateway PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
