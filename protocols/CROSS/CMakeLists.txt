cmake_minimum_required(VERSION 3.12)

find_package(PkgConfig REQUIRED)
pkg_check_modules(mariadb REQUIRED IMPORTED_TARGET "mariadb")

project(cross_gateway C)

add_executable(cross_gateway)

target_link_libraries(cross_gateway PUBLIC PkgConfig::mariadb)
target_link_libraries(cross_gateway PRIVATE m pthread)

target_sources(cross_gateway PRIVATE
    ./cross_gateway.c
    ./cross_func.c
    ../DMR/dmr_func.c
    ../NXDN/nxdn_func.c
    ../YSF/ysf_func.c
    ../../tools/fec_tools.c
    ../../tools/string_builder.c
    ../../tools/tools.c
)

target_include_directories(cross_gateway PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ../../tools
)

set_target_properties(cross_gateway PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
