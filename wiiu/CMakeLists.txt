# Build the core first, from the repository root:  make platform=wiiu
# Then:  powerpc-eabi-cmake -S wiiu -B build-wiiu && cmake --build build-wiiu
cmake_minimum_required(VERSION 3.13)
project(virtualjaguar_wiiu C CXX)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL REQUIRED sdl2 SDL2_ttf)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(COMM ${ROOT}/libretro-common)

# RetroArch normally provides these to a static core.
set(COMMON_SOURCES
  ${COMM}/compat/compat_strcasestr.c
  ${COMM}/encodings/encoding_utf.c
  ${COMM}/compat/compat_snprintf.c
  ${COMM}/compat/compat_strl.c
  ${COMM}/compat/compat_posix_string.c
  ${COMM}/compat/fopen_utf8.c
  ${COMM}/streams/file_stream.c
  ${COMM}/streams/file_stream_transforms.c
  ${COMM}/string/stdstring.c
  ${COMM}/vfs/vfs_implementation.c
  ${COMM}/file/file_path.c
  ${COMM}/file/file_path_io.c
  ${COMM}/time/rtime.c)

# The core's DSPInit, DSPReset and vs are also names in the Wii U's sound
# library (sndcore2), so link against a copy with those renamed.
set(CORE_LIB ${CMAKE_CURRENT_BINARY_DIR}/libvirtualjaguar_core.a)
add_custom_command(OUTPUT ${CORE_LIB}
  COMMAND ${CMAKE_OBJCOPY}
    --redefine-sym DSPInit=vj_DSPInit
    --redefine-sym DSPReset=vj_DSPReset
    --redefine-sym vs=vj_vs
    ${ROOT}/virtualjaguar_libretro_wiiu.a ${CORE_LIB}
  DEPENDS ${ROOT}/virtualjaguar_libretro_wiiu.a
  VERBATIM)
add_custom_target(core_lib DEPENDS ${CORE_LIB})

add_executable(virtualjaguar_wiiu main.c logger.c platform_wiiu.c ui.c
  covers.c games_db.c menu.c settings.c crt.c ${COMMON_SOURCES})
set_source_files_properties(ui.c PROPERTIES COMPILE_DEFINITIONS
  "FONT_FILE=\"${CMAKE_CURRENT_SOURCE_DIR}/assets/PressStart2P-Regular.ttf\""
  OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/PressStart2P-Regular.ttf)
add_dependencies(virtualjaguar_wiiu core_lib)
target_include_directories(virtualjaguar_wiiu PRIVATE
  ${COMM}/include ${ROOT}/src/core ${ROOT}/src/tom ${ROOT}/src/jerry ${ROOT}/src
  ${SDL_INCLUDE_DIRS})
target_compile_options(virtualjaguar_wiiu PRIVATE -O2 -Wall ${SDL_CFLAGS_OTHER})
# See plat_gamepad_gets().
target_link_options(virtualjaguar_wiiu PRIVATE
  -Wl,--wrap=GX2CopyColorBufferToScanBuffer)
target_link_libraries(virtualjaguar_wiiu
  ${CORE_LIB} ${SDL_STATIC_LDFLAGS} m)

wut_create_rpx(virtualjaguar_wiiu)
wut_create_wuhb(virtualjaguar_wiiu
  NAME "Virtual Jaguar"
  SHORTNAME "Virtual Jaguar"
  AUTHOR "libretro, Virtual Jaguar contributors")
