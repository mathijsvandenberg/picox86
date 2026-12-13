# Portable 8086/8088 core. No Pico SDK dependency: used by the host build
# (host/) now and by the firmware later via add_subdirectory().
add_library(i8086 STATIC i8086.c i8086.h)
target_include_directories(i8086 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
