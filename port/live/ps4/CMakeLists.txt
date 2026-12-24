# FF Resonance live runtime, PS4 eboot (title FFRL00001). Configured and built by build.sh (WSL), which copies the
# sources into the kit's build tree first (the kit's flags break on a space in the project's path):
#   src/rt/       port/live/rt (with gfx/), src/ps4/ port/live/ps4, src/elf_loader.[ch], src/lifted/layout.h
# Sources: rt/*.c except *_linux.c (platform_ps4.c and the other *_ps4.c sinks included), ps4/*.c except *_linux.c,
# elf_loader.c. FFRL_GFX=ON adds rt/gfx/*.c and rt/gfx/platform/*_ps4.c with FF_GFX and links RADV; OFF is the
# "no gfx" variant that stops at nvnBootstrapLoader like build/live-linux/ffrs_live.
cmake_minimum_required(VERSION 3.20)
project(ffrl_live C CXX ASM)
include($ENV{HOME}/ps4-kit/ps4-kit.cmake)

option(FFRL_GFX "Link the graphics layer (port/live/rt/gfx) and RADV" OFF)
set(FFRL_VERSION "01.00" CACHE STRING "Version in the log")
set(S ${CMAKE_CURRENT_SOURCE_DIR})

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${S}/rt/*.c ${S}/rt/diag/*.c)   # diag/: diagnostics (diag/diag.h)
file(GLOB PS4_SOURCES CONFIGURE_DEPENDS ${S}/ps4/*.c)
set(SOURCES ${RT_SOURCES} ${PS4_SOURCES} ${S}/elf_loader.c)
if (FFRL_GFX)
    file(GLOB GFX_SOURCES CONFIGURE_DEPENDS ${S}/rt/gfx/*.c ${S}/rt/gfx/platform/*_ps4.c
        ${S}/rt/gfx/framegen/*.c)
    list(APPEND SOURCES ${GFX_SOURCES})
endif ()
list(FILTER SOURCES EXCLUDE REGEX "_linux\\.c$")

add_executable(ffrl_live ${SOURCES})
set_target_properties(ffrl_live PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_include_directories(ffrl_live PRIVATE ${S}/rt ${S}/ps4 ${S}/lifted ${S})
target_compile_definitions(ffrl_live PRIVATE FF_PS4=1 FF_FULL_LIBRARY=1 FFRL_VERSION="${FFRL_VERSION}")
target_compile_options(ffrl_live PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -g -fno-strict-aliasing -Wall -Wno-unused-function
    -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable -Wno-missing-braces -Wno-psabi>)
if (FFRL_GFX)
    target_include_directories(ffrl_live PRIVATE ${S}/rt/gfx ${S}/rt/gfx/third_party ${S}/rt/gfx/platform)
    target_compile_definitions(ffrl_live PRIVATE FF_GFX=1)
    ps4_kit_link_mesa(ffrl_live)
endif ()
# The movie decoder (rt/movie.c): libavcodec's VP9 decoder from the OpenOrbis pacbrew FFmpeg (static, FFmpeg 5.0 with
# its x86 SIMD). movie.c defines the codec-list functions of allcodecs.o so that the other codecs of that full build
# stay out of the eboot (+19 MiB otherwise); libswresample and zlib are listed for the day they come back in.
# Without the library movie.c is a stub and movies stay black.
set(FFRL_FFMPEG "${OPENORBIS}/usr" CACHE PATH "FFmpeg prefix with lib/libavcodec.a and lib/libavutil.a")
if (EXISTS "${FFRL_FFMPEG}/lib/libavcodec.a" AND EXISTS "${FFRL_FFMPEG}/lib/libavutil.a")
    set_source_files_properties(${S}/rt/movie.c PROPERTIES COMPILE_DEFINITIONS FF_MOVIE_AVCODEC=1
        COMPILE_OPTIONS "-isystem;${FFRL_FFMPEG}/include")
    set(FFRL_ZLIB "$ENV{PS4_SYSROOT}/lib/libz.a")
    if (NOT EXISTS "${FFRL_ZLIB}")
        set(FFRL_ZLIB "${FFRL_FFMPEG}/lib/libz.a")
    endif ()
    target_link_libraries(ffrl_live PRIVATE "${FFRL_FFMPEG}/lib/libavcodec.a" "${FFRL_FFMPEG}/lib/libswresample.a"
        "${FFRL_FFMPEG}/lib/libavutil.a" "${FFRL_ZLIB}")
    message(STATUS "movie: libavcodec from ${FFRL_FFMPEG}")
else ()
    message(STATUS "movie: no libavcodec at ${FFRL_FFMPEG}: movies without picture")
endif ()
# The controller and audio sinks (rt/host_input_ps4.c, rt/host_audio_ps4.c) and the kit's own needs.
target_link_libraries(ffrl_live PRIVATE -lScePad -lSceUserService -lSceAudioOut -lSceSystemService)
ps4_kit_app(ffrl_live)
# As vkprobe: ps4_kit_app wraps statvfs/fstatvfs; load the C library's definitions so no __real_ import is left.
target_link_options(ffrl_live PRIVATE --undefined=statvfs --undefined=fstatvfs)
