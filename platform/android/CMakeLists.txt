cmake_minimum_required(VERSION 3.22)
project(TrueCrimeNYCAndroidArm64Probe LANGUAGES CXX)

# This is intentionally a compile-only milestone. It checks that the Xbox guest
# CPU state/helpers and representative generated-code constructs compile for
# Android ARM64. It does NOT build the game runtime or package an APK.
add_library(tcnyc_android_arm64_probe OBJECT
    arm64_probe.cpp
    "${CMAKE_CURRENT_LIST_DIR}/../../sdk/runtime/cpu/dispatch.cpp")
target_include_directories(tcnyc_android_arm64_probe PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../sdk/runtime")
target_compile_features(tcnyc_android_arm64_probe PRIVATE cxx_std_20)
target_compile_options(tcnyc_android_arm64_probe PRIVATE
    -fno-strict-aliasing
    -Wall
    -Wextra)
