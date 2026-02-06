# =============================================================================
# High-Precision Voltage Glitching Framework
# CMake Build Configuration for Raspberry Pi Pico (RP2040)
# =============================================================================

cmake_minimum_required(VERSION 3.13)

# Initialize the Pico SDK (must be before project())
# Set PICO_SDK_PATH environment variable or modify the path below
set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})

# Include the Pico SDK import
include(pico_sdk_import.cmake)

project(pico_glitcher C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Initialize the Pico SDK
pico_sdk_init()

# =============================================================================
# Main Glitcher Executable
# =============================================================================

add_executable(pico_glitcher
    main.c
)

# Generate PIO header from .pio file
pico_generate_pio_header(pico_glitcher ${CMAKE_CURRENT_LIST_DIR}/glitcher.pio)

# Link required libraries
target_link_libraries(pico_glitcher
    pico_stdlib
    pico_multicore
    pico_sync
    hardware_pio
    hardware_uart
    hardware_clocks
    hardware_irq
)

# Enable USB output, disable UART for stdio (UART1 used for target)
pico_enable_stdio_usb(pico_glitcher 1)
pico_enable_stdio_uart(pico_glitcher 0)

# Generate UF2 file for easy flashing
pico_add_extra_outputs(pico_glitcher)

# =============================================================================
# Compiler Optimization Flags
# =============================================================================

# Optimize for speed - critical for glitch timing
target_compile_options(pico_glitcher PRIVATE
    -O3
    -ffunction-sections
    -fdata-sections
    -Wall
    -Wextra
)

# Linker optimizations
target_link_options(pico_glitcher PRIVATE
    -Wl,--gc-sections
)

# =============================================================================
# Debug Build (optional)
# =============================================================================

# To build with debug symbols:
# cmake -DCMAKE_BUILD_TYPE=Debug ..

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(pico_glitcher PRIVATE -g -O0)
    message(STATUS "Building in DEBUG mode - timing may be affected!")
endif()

# =============================================================================
# Build Information
# =============================================================================

message(STATUS "=================================================")
message(STATUS "High-Precision Voltage Glitching Framework")
message(STATUS "Target: Raspberry Pi Pico (RP2040)")
message(STATUS "=================================================")
message(STATUS "PIO Program: glitcher.pio")
message(STATUS "Output: pico_glitcher.uf2")
message(STATUS "=================================================")
