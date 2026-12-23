cmake_minimum_required(VERSION 3.21)
project(AudioRouterCore LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(MINIAUDIO_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "Path to miniaudio folder")

add_library(miniaudio INTERFACE)
target_include_directories(miniaudio INTERFACE ${MINIAUDIO_DIR})

add_library(AudioRouterCore STATIC
    audio_engine.cpp
    audio_inputs.cpp
    audio_mixer.cpp
    audio_network_server.cpp
    audio_platform.cpp
    network_sender.cpp
    source_watcher.cpp
    config_store.cpp
)

target_include_directories(AudioRouterCore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(AudioRouterCore PUBLIC miniaudio)

if(WIN32)
    target_compile_definitions(AudioRouterCore PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(MSVC)
    target_compile_options(AudioRouterCore PRIVATE /EHsc /W4)
else()
    target_compile_options(AudioRouterCore PRIVATE -Wall -Wextra)
endif()

if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(AudioRouterCore PUBLIC Threads::Threads dl m)
elseif(APPLE)
    target_link_libraries(AudioRouterCore PUBLIC
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework CoreFoundation"
    )
elseif(WIN32)
    target_link_libraries(AudioRouterCore PUBLIC ole32 winmm mmdevapi shell32 ws2_32 dwmapi avrt)
endif()

add_executable(AudioRouterTests
    tests/audio_router_tests.cpp
)
target_link_libraries(AudioRouterTests PRIVATE AudioRouterCore)
if(MSVC)
    target_compile_options(AudioRouterTests PRIVATE /EHsc /W4)
else()
    target_compile_options(AudioRouterTests PRIVATE -Wall -Wextra)
endif()
set_target_properties(AudioRouterTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
