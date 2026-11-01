# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.1.1)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.1.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico_w CACHE STRING "Board type")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(GPSClock C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# Add executable. Default name is the project name, version 0.1
add_executable(GPSClock)

pico_generate_pio_header(GPSClock ${CMAKE_CURRENT_LIST_DIR}/tlc5952.pio)

target_sources(GPSClock PRIVATE 
  main.cpp
  gps.cpp
  display.cpp
  ble.cpp
  config.cpp
  ntp_client.cpp
  ephemeris.cpp
  wifi.cpp
  time.cpp
)

pico_set_program_name(GPSClock "GPSClock")
pico_set_program_version(GPSClock "0.1")

# Modify the below lines to enable/disable output over UART/USB
pico_enable_stdio_uart(GPSClock 1)
pico_enable_stdio_usb(GPSClock 0)

target_link_libraries(GPSClock
  pico_stdlib
  hardware_pio
  hardware_i2c
  pico_btstack_ble
  pico_btstack_cyw43
  pico_cyw43_arch_lwip_threadsafe_background
)

# Add the standard include files to the build
target_include_directories(GPSClock PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}
)

pico_btstack_make_gatt_header(GPSClock PRIVATE "${CMAKE_CURRENT_LIST_DIR}/ble_config.gatt")

target_compile_definitions(GPSClock PRIVATE
  CYW43_LWIP=1
)

set(BTSTACK_ROOT ${PICO_SDK_PATH}/lib/btstack)

pico_add_extra_outputs(GPSClock)

