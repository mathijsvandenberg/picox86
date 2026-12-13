# picox86 firmware for the Raspberry Pi Pico (RP2040) and Pico 2 (RP2350).
#
# Easiest: run build.ps1 (Windows) or build.sh (Linux/macOS) in the repository
# root. By hand:
#   cmake -G Ninja -S picox86 -B picox86/build-pico2 -DPICO_BOARD=pico2
#   cmake --build picox86/build-pico2
# The SDK and tools are found by pico_env.cmake (see there); nothing needs to
# be set up beyond the Raspberry Pi Pico VS Code extension having been
# installed once, or arm-none-eabi-gcc + git on the PATH.

cmake_minimum_required(VERSION 3.21)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NEVER EDIT THE NEXT LINES for Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.0.0)
set(toolchainVersion 13_2_Rel1)
set(picotoolVersion 2.0.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico2 CACHE STRING "Board type")

# Find the SDK, toolchain, pioasm and picotool if nothing above did, then
# pull in the Raspberry Pi Pico SDK (must be before project)
include(pico_env.cmake)
include(pico_sdk_import.cmake)

project(picox86 C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# Replace TMDS with 10 bit UART (same baud rate):
# add_definitions(-DDVI_SERIAL_DEBUG=1)
# add_definitions(-DRUN_FROM_CRYSTAL)

add_subdirectory(libdvi)

# The portable 8086 core and PC/XT machine (also built and tested on a PC in
# host/). Built here too so the ARM compiler checks them.
add_subdirectory(../cpu cpu)
add_subdirectory(../machine machine)
target_compile_options(i8086 PRIVATE -Wall -Wextra)
target_compile_options(machine PRIVATE -Wall -Wextra)

# Add executable. Default name is the project name, version 0.1
add_executable(picox86
	main.c
	spiflash.c
	cpux86.c
	tmds_encode_font_2bpp.S
	tmds_encode_font_2bpp.h
	)

# TODO this should work ok with DVI_N_TMDS_BUFFERS=2 (perhaps need to
# rearrange some pushes/pops) and also as we are monochrome the buffers are 3x
# as big as they need to be 
#target_compile_definitions(picox86 PRIVATE DVI_VERTICAL_REPEAT=1 DVI_N_TMDS_BUFFERS=3 DVI_MONOCHROME_TMDS)
target_compile_definitions(picox86 PRIVATE DVI_VERTICAL_REPEAT=1)

# We have a lot in SRAM4 (particularly TMDS LUT) but don't need much stack on
# core 1. Probably even 256 bytes would be fine.
target_compile_definitions(picox86 PRIVATE PICO_CORE1_STACK_SIZE=0x200)


# pull in common dependencies
target_link_libraries(picox86
	pico_stdlib
	hardware_adc
	hardware_spi
	hardware_dma
	hardware_sync
	pico_multicore
	libdvi
	machine)

# create map/bin/hex file etc.
pico_add_extra_outputs(picox86)

# add url via pico_set_program_url
