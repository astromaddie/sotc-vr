# OpenXR headers

`openxr.h`, `openxr_platform.h` and `openxr_platform_defines.h` from the Khronos OpenXR SDK, release 1.1.63
(`OpenXR-SDK-release-1.1.63.tar.gz`, SHA-256 5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f),
unchanged. Apache-2.0 (LICENSE).

Only the headers. The VR title (`src/lib/native/native_vr.cpp`) opens Khronos' loader, `lib/libopenxr_loader.so.1`
in the package (built from the same SDK by `tools/steam_frame/build.sh`), with dlopen at run time, so the flat title
never loads it.
