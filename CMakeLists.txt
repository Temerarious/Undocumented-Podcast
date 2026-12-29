cmake_minimum_required(VERSION 3.20)
project(UndocumentedBehaviorPodcast LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# MinHook (x64)
add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
set_target_properties(minhook PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")

# Embedded Undocumented Behavior profile picture (256x256 PNG RCDATA)
configure_file(src/channel_art.rc.in "${CMAKE_CURRENT_BINARY_DIR}/channel_art.rc" @ONLY)

# Main VISE + ViceHook compatible .asi plugin
add_library(undocumented-behavior-podcast MODULE
    src/plugin.cpp
    src/loader_bridge.cpp
    src/game_hooks.cpp
    src/channel_art.cpp
    src/podcast_player.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/channel_art.rc"
)

target_include_directories(undocumented-behavior-podcast PRIVATE
    src
    third_party/vise/include
)
target_link_libraries(undocumented-behavior-podcast PRIVATE
    minhook
    winmm
    winhttp
    ole32
    windowscodecs
    user32
)
target_compile_definitions(undocumented-behavior-podcast PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)
set_target_properties(undocumented-behavior-podcast PROPERTIES
    PREFIX ""
    SUFFIX ".asi"
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/out"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/out"
)
if(MSVC)
    target_compile_options(undocumented-behavior-podcast PRIVATE /W3 /permissive- /utf-8)
endif()

# Offline verification test executable
add_executable(podcast_mod_test
    tests/podcast_mod_test.cpp
    src/channel_art.cpp
    src/game_hooks.cpp
    src/loader_bridge.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/channel_art.rc"
)
target_include_directories(podcast_mod_test PRIVATE
    src
    third_party/vise/include
)
target_link_libraries(podcast_mod_test PRIVATE
    minhook
    ole32
    windowscodecs
    user32
)
target_compile_definitions(podcast_mod_test PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)
set_target_properties(podcast_mod_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
if(MSVC)
    target_compile_options(podcast_mod_test PRIVATE /W3 /permissive- /utf-8)
endif()
