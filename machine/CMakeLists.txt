# Portable PC/XT machine around the i8086 core: PIC, PIT, DMA, PPI/keyboard,
# CGA registers and the 765 floppy controller, plus term.c (a serial terminal
# as the keyboard). No platform code: the host (host/pcemu.c) or the firmware
# supplies RAM, BIOS, disks and the display.
add_library(machine STATIC pc.c pit.c fdc.c ega.c paging.c term.c pc.h devices.h term.h)
target_include_directories(machine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(machine PUBLIC i8086)
