cmake_minimum_required(VERSION 3.22)
project(voice_chat_mod LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Server address baked into the .so (change with -DVC_SERVER_HOST=... -DVC_SERVER_PORT=...)
set(VC_SERVER_HOST "127.0.0.1" CACHE STRING "Voice server host or IP")
set(VC_SERVER_PORT "24454" CACHE STRING "Voice server UDP port")

# Group room code: only people with the same room hear each other.
# Letters, numbers, "-" and "_" only. Can also be given via the VC_ROOM environment variable.
set(VC_ROOM "default" CACHE STRING "Voice chat room code")
if(DEFINED ENV{VC_ROOM} AND NOT "$ENV{VC_ROOM}" STREQUAL "")
    set(VC_ROOM "$ENV{VC_ROOM}")
endif()

# This folder must live at <LeviLauncher repo>/examples/voice-chat-mod
get_filename_component(LL_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(PRELOADER_ANDROID_ROOT
    "${LL_REPO_ROOT}/app/src/main/cpp/preloader"
    CACHE PATH "Path to LiteLDev/preloader-android checkout")

if(NOT EXISTS "${PRELOADER_ANDROID_ROOT}/include/pl/Mod.hpp")
    message(FATAL_ERROR
        "preloader-android checkout missing at ${PRELOADER_ANDROID_ROOT}. "
        "Clone https://github.com/LiteLDev/preloader-android into that folder.")
endif()

include(FetchContent)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2)
FetchContent_MakeAvailable(opus)

if(NOT TARGET preloader)
    add_subdirectory("${PRELOADER_ANDROID_ROOT}" "${CMAKE_BINARY_DIR}/_preloader_android")
endif()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out/${ANDROID_ABI}")

add_library(voice_chat_mod SHARED src/VoiceChatMod.cpp src/GameBridge.cpp)
target_include_directories(voice_chat_mod PRIVATE "${PRELOADER_ANDROID_ROOT}/include")
target_compile_definitions(voice_chat_mod PRIVATE
    VC_SERVER_HOST="${VC_SERVER_HOST}"
    VC_SERVER_PORT=${VC_SERVER_PORT}
    VC_ROOM="${VC_ROOM}")
target_compile_options(voice_chat_mod PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden)
target_link_libraries(voice_chat_mod PRIVATE preloader opus aaudio log)
