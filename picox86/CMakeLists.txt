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
# The code that runs for every instruction goes in RAM (copied there at boot,
# like __not_in_flash_func): from flash it would wait on the flash cache.
target_compile_definitions(i8086 PRIVATE "I8086_HOT_SECTION=\".time_critical.picox86\"")
target_compile_definitions(machine PRIVATE "I8086_HOT_SECTION=\".time_critical.picox86\"")

# ---- what the PC runs, and how the board is wired ---------------------------
#
# Set with -D on the cmake command line (or in build.ps1/build.sh's cache):
#   PICOX86_BIOS           BIOS ROM built into the firmware
#   PICOX86_FLOPPY         floppy image for drive A: (720K or 1.44M fit; empty: none)
#   PICOX86_CPU            8088 or 186
#   PICOX86_CPU_SPEED      CPU clock at power-on: 4.77, 8, 10, 16 (MHz) or max,
#                          as fast as the chip keeps up with (Ctrl-] t steps it)
#   PICOX86_DVI_CONFIG     DVI pin layout, a name from common_dvi_pin_configs.h
#                          (picodvi_picox86, pico_sock_cfg, pimoroni_demo_hdmi_cfg, ...)
#   PICOX86_SPEAKER_PIN    GPIO for the PC speaker as a PWM square wave, -1: none
#   PICOX86_FLOPPY_WRITES  save floppy writes in flash (else the disk is
#                          write-protected); not yet tried on hardware
#   PICOX86_STDIO_UART     also take the keyboard on UART0 (GPIO 0 TX, 1 RX).
#                          Off: on the picox86 board GPIO 0-3 go to the SPI
#                          flash. USB serial is always on.
get_filename_component(PICOX86_SW ${CMAKE_CURRENT_LIST_DIR}/../sw ABSOLUTE)
if(PICOX86_BIOS MATCHES "GLABIOS")            # a build folder from before bios/
	message(STATUS "picox86: GLaBIOS is no longer used; building in bios/picox86_bios.bin")
	unset(PICOX86_BIOS CACHE)
endif()
set(PICOX86_BIOS "${CMAKE_CURRENT_LIST_DIR}/../bios/picox86_bios.bin" CACHE FILEPATH "BIOS ROM built into the firmware")
set(PICOX86_FLOPPY "${PICOX86_SW}/freedos/720k/x86BOOT.img" CACHE FILEPATH "Floppy image for drive A:, empty for none")
set(PICOX86_CPU 186 CACHE STRING "Emulated CPU: 8088 or 186")
set_property(CACHE PICOX86_CPU PROPERTY STRINGS 8088 186)
set(PICOX86_CPU_SPEED max CACHE STRING "CPU clock at power-on: 4.77, 8, 10, 16 (MHz) or max")
set_property(CACHE PICOX86_CPU_SPEED PROPERTY STRINGS 4.77 8 10 16 max)
set(PICOX86_DVI_CONFIG picodvi_picox86 CACHE STRING "DVI pin layout from common_dvi_pin_configs.h")
set(PICOX86_SPEAKER_PIN -1 CACHE STRING "GPIO for the PC speaker, -1 for none")
option(PICOX86_FLOPPY_WRITES "Save floppy writes in flash" OFF)
option(PICOX86_STDIO_UART "Keyboard and console also on UART0 (GPIO 0/1)" OFF)

# The BIOS is bios/picox86_bios.bin, built from bios/xtbios_src.s by
# bios/build.sh. FreeDOS is not in the repository (GPL); tools/fetch_sw.py
# downloads it into sw/, checked against pinned hashes. Run it if needed.
if(PICOX86_FLOPPY AND NOT EXISTS "${PICOX86_FLOPPY}")
	find_package(Python3 COMPONENTS Interpreter)
	if(Python3_FOUND)
		message(STATUS "picox86: downloading FreeDOS into sw/ (tools/fetch_sw.py)")
		execute_process(COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_LIST_DIR}/../tools/fetch_sw.py)
	endif()
endif()
if(NOT EXISTS "${PICOX86_BIOS}")
	message(FATAL_ERROR "picox86: no BIOS at ${PICOX86_BIOS}. Run: wsl bash bios/build.sh (or set PICOX86_BIOS)")
endif()
if(PICOX86_FLOPPY AND NOT EXISTS "${PICOX86_FLOPPY}")
	message(FATAL_ERROR "picox86: no floppy image at ${PICOX86_FLOPPY}. Run: python tools/fetch_sw.py (or set PICOX86_FLOPPY)")
endif()

file(TO_CMAKE_PATH "${PICOX86_BIOS}" PICOX86_BIOS_FILE)
if(PICOX86_FLOPPY)
	file(TO_CMAKE_PATH "${PICOX86_FLOPPY}" floppy_file)
	set(PICOX86_FLOPPY_INCBIN ".incbin \"${floppy_file}\"")
else()
	set(PICOX86_FLOPPY_INCBIN "")
endif()
configure_file(blobs.S.in ${CMAKE_CURRENT_BINARY_DIR}/blobs.S @ONLY)
set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/blobs.S PROPERTIES
	OBJECT_DEPENDS "${PICOX86_BIOS};${PICOX86_FLOPPY}")

if(PICOX86_CPU STREQUAL "8088")
	set(picox86_cpu_model I8086_MODEL_8088)
else()
	set(picox86_cpu_model I8086_MODEL_80186)
endif()
if(PICOX86_CPU_SPEED STREQUAL "max")
	set(picox86_cpu_khz 0)
elseif(PICOX86_CPU_SPEED STREQUAL "4.77")
	set(picox86_cpu_khz 4773)
elseif(PICOX86_CPU_SPEED MATCHES "^[0-9]+$" AND PICOX86_CPU_SPEED GREATER 0)
	math(EXPR picox86_cpu_khz "${PICOX86_CPU_SPEED} * 1000")
else()
	message(FATAL_ERROR "PICOX86_CPU_SPEED: 4.77, a whole number of MHz or max, not '${PICOX86_CPU_SPEED}'")
endif()

# ---- the firmware -------------------------------------------------------------
#
# firmware.c runs the PC on core 0; cga_render.c draws it on core 1 with the
# font encoder from PicoDVI's colour terminal. (main.c, cpux86.c and
# spiflash.c are the earlier emulator, no longer built.)
add_executable(picox86
	firmware.c
	cga_render.c
	link.c
	psram.c
	usb_descriptors.c
	tmds_encode_font_2bpp.S
	${CMAKE_CURRENT_BINARY_DIR}/blobs.S
	)
target_include_directories(picox86 PRIVATE ${CMAKE_CURRENT_LIST_DIR})
set_source_files_properties(firmware.c link.c psram.c usb_descriptors.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
pico_generate_pio_header(picox86 ${CMAKE_CURRENT_LIST_DIR}/psram.pio)
# Core 1 must not reach flash: keep GCC from turning copy loops into memcpy.
set_source_files_properties(cga_render.c PROPERTIES
	COMPILE_OPTIONS "-Wall;-Wextra;-fno-tree-loop-distribute-patterns")

target_compile_definitions(picox86 PRIVATE
	PICOX86_FIRMWARE=1
	PICOX86_CPU_MODEL=${picox86_cpu_model}
	PICOX86_CPU_KHZ=${picox86_cpu_khz}
	PICOX86_SPEAKER_PIN=${PICOX86_SPEAKER_PIN}
	PICOX86_FLOPPY_WRITES=$<BOOL:${PICOX86_FLOPPY_WRITES}>
	DVI_DEFAULT_SERIAL_CONFIG=${PICOX86_DVI_CONFIG}
	# full-resolution scanlines, encoded one by one
	DVI_VERTICAL_REPEAT=1
	# core 1 needs little stack; scratch X also holds the TMDS tables
	PICO_CORE1_STACK_SIZE=0x400
	# firmware.c sizes the PC's RAM by trying malloc
	PICO_MALLOC_PANIC=0
	# usb_descriptors.c owns TinyUSB (two serial ports); keep the SDK's reset
	# interface and 1200-baud reset, which it only enables for its own
	PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=1
	PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=1
	)

target_link_libraries(picox86
	pico_stdlib
	pico_multicore
	hardware_dma
	hardware_flash
	hardware_pwm
	hardware_sync
	hardware_pio
	tinyusb_device
	libdvi
	machine)

# Keyboard and console: USB serial port 1 (the SDK's stdio, on our TinyUSB
# setup: tusb_config.h, usb_descriptors.c), and UART0 on GPIO 0/1 if asked
# for. USB serial port 2 is the GertieBoardLoader link (link.c).
pico_enable_stdio_usb(picox86 1)
if(PICOX86_STDIO_UART)
	pico_enable_stdio_uart(picox86 1)
else()
	pico_enable_stdio_uart(picox86 0)
endif()

pico_set_program_name(picox86 "picox86")
pico_set_program_description(picox86 "IBM PC/XT emulator with DVI output")
pico_set_program_url(picox86 "https://github.com/mathijsvandenberg/picox86")

# create map/bin/hex/uf2 files
pico_add_extra_outputs(picox86)
