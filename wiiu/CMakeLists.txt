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

add_executable(virtualjaguar_wiiu main.c platform_wiiu.c ${COMMON_SOURCES})
target_include_directories(virtualjaguar_wiiu PRIVATE
  ${COMM}/include ${SDL_INCLUDE_DIRS})
target_compile_options(virtualjaguar_wiiu PRIVATE -O2 -Wall ${SDL_CFLAGS_OTHER})
target_link_libraries(virtualjaguar_wiiu
  ${ROOT}/virtualjaguar_libretro_wiiu.a ${SDL_STATIC_LDFLAGS} m)

wut_create_rpx(virtualjaguar_wiiu)
wut_create_wuhb(virtualjaguar_wiiu
  NAME "Virtual Jaguar"
  SHORTNAME "Virtual Jaguar"
  AUTHOR "libretro, Virtual Jaguar contributors")
