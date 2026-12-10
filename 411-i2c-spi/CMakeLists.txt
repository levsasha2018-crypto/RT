cmake_minimum_required(VERSION 3.15)
set(CMAKE_OBJECT_PATH_MAX 230)
set(PICO_BOARD pico CACHE STRING "Pico board")
include(pico_sdk_import.cmake)
project(411_i2c_spi LANGUAGES C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()
add_compile_options(-Wall)

add_subdirectory(../libs ${CMAKE_BINARY_DIR}/libs)
add_library(platform STATIC platform/platform.c)
target_include_directories(platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(platform PRIVATE pico_stdlib hardware_i2c hardware_spi pico_i2c_slave pico_multicore)

add_library(logic STATIC
    logic/api/api.c
    logic/api/api-callbacks.c
    logic/slave/slave.c
)
target_include_directories(logic PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/logic)
target_link_libraries(logic PUBLIC stdio_text_protocol PRIVATE platform )
option(CORE1_BLINK_DEMO "Build the standalone core 1 LED demo from 4.1.3" OFF)
if(CORE1_BLINK_DEMO)
    target_compile_definitions(logic PRIVATE CORE1_BLINK_DEMO=1)
endif()

add_executable(${PROJECT_NAME} main.c)
target_link_libraries(${PROJECT_NAME} PRIVATE logic platform pico_stdlib)
pico_enable_stdio_usb(${PROJECT_NAME} 1)
pico_enable_stdio_uart(${PROJECT_NAME} 0)
pico_add_extra_outputs(${PROJECT_NAME})
