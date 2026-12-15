# Host (PC) build of the portable picox86 code: CPU core, test runner, the
# PC/XT machine with a console front-end (pcemu), and tests of the code the
# Pico firmware shares with it (the DVI screen renderer, terminal keyboard).
#
#   cmake -S host -B host/build
#   cmake --build host/build --config Release
#   python tests/fetch_sst.py              (downloads the test suite)
#   ctest --test-dir host/build -C Release (or run sst_runner directly)
cmake_minimum_required(VERSION 3.16)
project(picox86_host C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_subdirectory(../cpu ${CMAKE_BINARY_DIR}/cpu)
add_subdirectory(../machine ${CMAKE_BINARY_DIR}/machine)

add_executable(sst_runner sst_runner.c json.c gunzip.c)
target_link_libraries(sst_runner PRIVATE i8086)

# The firmware's screen renderer (core 1 on the Pico), with a C model of its
# TMDS encoder: pcemu --png and cga_test show what the Pico puts out.
add_library(screenshot STATIC screenshot.c ../picox86/cga_render.c)
target_include_directories(screenshot PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ../picox86)
target_link_libraries(screenshot PUBLIC machine)

add_executable(pcemu pcemu.c)
target_link_libraries(pcemu PRIVATE machine screenshot)
# The BIOS pcemu boots unless --bios says otherwise: picox86's own.
get_filename_component(pcemu_bios ${CMAKE_CURRENT_SOURCE_DIR}/../bios/picox86_bios.bin ABSOLUTE)
target_compile_definitions(pcemu PRIVATE PCEMU_BIOS="${pcemu_bios}")

add_executable(cga_test cga_test.c)
target_link_libraries(cga_test PRIVATE screenshot)

add_executable(term_test term_test.c)
target_link_libraries(term_test PRIVATE machine)

add_executable(clock_test clock_test.c)
target_link_libraries(clock_test PRIVATE machine)

add_executable(ega_test ega_test.c)
target_link_libraries(ega_test PRIVATE screenshot)

set(warn_targets i8086 machine screenshot sst_runner pcemu cga_test term_test clock_test ega_test)
if(MSVC)
    foreach(t ${warn_targets})
        target_compile_options(${t} PRIVATE /W4)
        target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endforeach()
else()
    foreach(t ${warn_targets})
        target_compile_options(${t} PRIVATE -Wall -Wextra)
    endforeach()
endif()

enable_testing()
add_test(NAME cga_render COMMAND cga_test)
add_test(NAME term_keys COMMAND term_test)
add_test(NAME cpu_clock COMMAND clock_test)
add_test(NAME ega_render COMMAND ega_test)

# ctest runs the CPU suites when they have been downloaded (tests/fetch_*.py).
set(SST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tests/sst/v2" CACHE PATH "SingleStepTests 8088 v2 folder")
if(EXISTS "${SST_DIR}/metadata.json")
    add_test(NAME sst_8088 COMMAND sst_runner "${SST_DIR}")
else()
    message(STATUS "SingleStepTests not found in ${SST_DIR}: run tests/fetch_sst.py, then re-run cmake")
endif()
set(SST186_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tests/sst/186" CACHE PATH "80186 vectors (tests/fetch_186.py)")
if(EXISTS "${SST186_DIR}/metadata.json")
    add_test(NAME sst_80186 COMMAND sst_runner --cpu 186 "${SST186_DIR}")
else()
    message(STATUS "80186 vectors not found in ${SST186_DIR}: run tests/fetch_186.py, then re-run cmake")
endif()
