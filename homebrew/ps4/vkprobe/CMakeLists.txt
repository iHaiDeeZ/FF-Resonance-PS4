# FF Resonance vkprobe: RADV (ps4-kit's prebuilt static Mesa) + ps4-kit's VideoOut WSI and runtime.
# Built by build.sh (WSL); the kit is reached through ~/ps4-kit (no space in the path).
cmake_minimum_required(VERSION 3.20)
project(ffr_vkprobe C CXX ASM)
include($ENV{HOME}/ps4-kit/ps4-kit.cmake)

set(VKPROBE_VERSION "01.00" CACHE STRING "Version in the log")

add_executable(vkprobe main.cpp)
target_compile_features(vkprobe PRIVATE cxx_std_20)
target_compile_options(vkprobe PRIVATE -O2 -Wall -Wno-unused-function)
target_compile_definitions(vkprobe PRIVATE VKPROBE_VERSION="${VKPROBE_VERSION}")
ps4_kit_link_mesa(vkprobe)
ps4_kit_app(vkprobe)
# ps4_kit_app wraps statvfs/fstatvfs without --undefined: in an app that never calls them (kit-test gets them
# through libc++'s std::filesystem), __real_fstatvfs stays an import and create-fself refuses the eboot
# ("missing module for symbol (fstatvfs)"). Load the C library's definitions.
target_link_options(vkprobe PRIVATE --undefined=statvfs --undefined=fstatvfs)
