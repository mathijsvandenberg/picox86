# Host (PC) build of the portable picox86 code: CPU core, test runner, and the
# PC/XT machine with a console front-end (pcemu).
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

add_executable(pcemu pcemu.c)
target_link_libraries(pcemu PRIVATE machine)

if(MSVC)
    foreach(t i8086 machine sst_runner pcemu)
        target_compile_options(${t} PRIVATE /W4)
    endforeach()
    target_compile_definitions(sst_runner PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(pcemu PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    foreach(t i8086 machine sst_runner pcemu)
        target_compile_options(${t} PRIVATE -Wall -Wextra)
    endforeach()
endif()

# ctest runs the suite when it has been downloaded (tests/fetch_sst.py).
enable_testing()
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
