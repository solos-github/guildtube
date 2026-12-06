cmake_minimum_required(VERSION 3.25)
project(GuildTubePlayer LANGUAGES CXX)

# This helper MUST be configured with an x64 generator/platform.
# Example:
#   cmake -S . -B build -A x64
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "GuildTubePlayer must be built as x64. Reconfigure this helper with -A x64.")
endif()

add_executable(GuildTubePlayer
    GuildTubePlayer.cpp
    GuildTubeIpc.h
)

target_compile_features(GuildTubePlayer PRIVATE cxx_std_20)
target_compile_definitions(GuildTubePlayer PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(GuildTubePlayer PRIVATE /W4 /permissive- /EHsc /utf-8)

# Keep the output path predictable for the copy command in README/build-guildtube.ps1.
foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${cfg}" cfg_upper)
    set_target_properties(GuildTubePlayer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${cfg_upper} "${CMAKE_BINARY_DIR}/bin/${cfg}")
endforeach()
