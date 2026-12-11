cmake_minimum_required(VERSION 3.22)

project(crowd_voice_bus_check LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

set(JUCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../")

add_library(crowd_voice_juce_support STATIC
    "${JUCE_ROOT}/modules/juce_core/juce_core.cpp"
    "${JUCE_ROOT}/modules/juce_core/juce_core_CompilationTime.cpp"
    "${JUCE_ROOT}/modules/juce_audio_basics/juce_audio_basics.cpp")

target_include_directories(crowd_voice_juce_support PRIVATE
    "${JUCE_ROOT}/modules")

target_compile_definitions(crowd_voice_juce_support PRIVATE
    JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1
    JUCE_USE_CURL=0)

target_link_libraries(crowd_voice_juce_support PUBLIC
    Threads::Threads
    ZLIB::ZLIB
    ${CMAKE_DL_LIBS})

add_executable(crowd_voice_bus_check check_crowd_voice_bus.cpp)

target_include_directories(crowd_voice_bus_check
    PRIVATE "${JUCE_ROOT}/modules")

target_compile_definitions(crowd_voice_bus_check
    PRIVATE JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1)

target_link_libraries(crowd_voice_bus_check PRIVATE crowd_voice_juce_support)

add_executable(crowd_voice_juce_unit_runner
    juce_unit_main.cpp
    "${JUCE_ROOT}/modules/juce_core/juce_core.cpp"
    "${JUCE_ROOT}/modules/juce_core/juce_core_CompilationTime.cpp"
    "${JUCE_ROOT}/modules/juce_audio_basics/juce_audio_basics.cpp")

target_include_directories(crowd_voice_juce_unit_runner
    PRIVATE "${JUCE_ROOT}/modules")

target_compile_definitions(crowd_voice_juce_unit_runner PRIVATE
    JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1
    JUCE_USE_CURL=0
    JUCE_UNIT_TESTS=1)

target_link_libraries(crowd_voice_juce_unit_runner PRIVATE
    Threads::Threads
    ZLIB::ZLIB
    ${CMAKE_DL_LIBS})

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(crowd_voice_bus_check
        PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(crowd_voice_juce_support
        PRIVATE -Wall -Wextra -Wno-unused-parameter)
    target_compile_options(crowd_voice_juce_unit_runner
        PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-array-bounds)
endif()
