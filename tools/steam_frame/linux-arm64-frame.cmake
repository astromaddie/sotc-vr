# The Steam Frame build: ps2EntryRunner for AArch64 Linux (SteamOS on the Frame's Snapdragon), cross-built from an
# x86-64 Linux host. zig's clang against glibc 2.31 with a static libc++, so the binary needs nothing from the device
# but glibc, libGL and the X11 / sound libraries GLFW and miniaudio open, which SteamOS and Steam Linux Runtime 4 have.
# tools/steam_frame/build.sh fetches the sniper ARM64 sysroot and sets SOTC_FRAME_SYSROOT (headers and link stubs).
if(NOT DEFINED ENV{SOTC_FRAME_SYSROOT} OR NOT IS_DIRECTORY "$ENV{SOTC_FRAME_SYSROOT}/usr/include")
    message(FATAL_ERROR "Set SOTC_FRAME_SYSROOT to the extracted sniper ARM64 sysroot (tools/steam_frame/build.sh)")
endif()
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cc")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-c++")
set(CMAKE_AR "${CMAKE_CURRENT_LIST_DIR}/zig-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${CMAKE_CURRENT_LIST_DIR}/zig-ranlib" CACHE FILEPATH "" FORCE)

set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH "$ENV{SOTC_FRAME_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
# libc, libm, librt and libpthread by name (zig's glibc 2.31 stubs), never the sysroot's own: its libm.so needs glibc
# private symbols zig doesn't have. GLFW's CMake asks for these.
set(RT_LIBRARY rt CACHE STRING "" FORCE)
set(MATH_LIBRARY m CACHE STRING "" FORCE)
set(pthread pthread CACHE STRING "" FORCE)
# No GLU (raylib doesn't use it, and the sysroot's libGLU needs libstdc++).
set(OPENGL_glu_LIBRARY "" CACHE FILEPATH "" FORCE)
set(ENV{PKG_CONFIG_SYSROOT_DIR} "$ENV{SOTC_FRAME_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR} "$ENV{SOTC_FRAME_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:$ENV{SOTC_FRAME_SYSROOT}/usr/share/pkgconfig")

# clang fuses a*b+c into FMA on AArch64 by default; the x86-64 build (and the PS2's own float unit) never does.
set(CMAKE_C_FLAGS_INIT "-ffp-contract=off")
set(CMAKE_CXX_FLAGS_INIT "-ffp-contract=off")

set(PS2X_STEAM_FRAME ON CACHE BOOL "The Steam Frame build (AArch64 Linux)" FORCE)
