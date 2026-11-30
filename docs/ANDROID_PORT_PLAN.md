# Android ARM64 port investigation

Status: investigation only. No Android APK is produced by this document or by the current upstream build.

## Goal

Create an Android ARM64 application for the existing Xbox static recompilation. The first target device is a Samsung Galaxy A50 (Android 11, Mali-G72 MP3, Vulkan 1.1, 6 GB RAM). Keep game data outside the repository and let the user select their own legally obtained game files.

## What is already reusable

- The game code is already statically recompiled from the original Xbox XBE into C++ by Xbox XBE Recomp.
- The Linux host already provides an SDL3 application shell, audio, input, settings, and a Vulkan backend.
- The Linux README documents Vulkan 1.1 as the baseline GPU/driver requirement. Optional MSAA needs Vulkan 1.2.
- The Linux renderer uses SDL3's Vulkan integration, shaderc, Dear ImGui, and the shared GPU/runtime code.
- The current Linux build is explicitly a 64-bit x86 Linux target (glibc 2.38+), not an Android/ARM64 build.

## Confirmed Android blockers

1. There is no `platform/android` target, Gradle project, Android manifest, or Android CI workflow in the current source tree.
2. The Linux host entry point is desktop-oriented: POSIX signals, desktop window sizing, desktop file paths, and a desktop launcher flow must not be assumed to work unchanged in Android.
3. The Vulkan runtime includes Linux-specific headers and crash/diagnostic facilities (`ucontext`, `link.h`, `sys/resource.h`, `sys/syscall.h`) as well as SDL3/Vulkan integration. These need Android/Bionic guards or Android equivalents.
4. The Linux build expects pre-generated guest C++ and a matching `assets/default.xbe` to calculate the XBE SHA-1. The Android packaging/build flow must preserve this exact game-version check without bundling copyrighted game data.
5. ARM64 compatibility of the generated guest C++ and the recompiler/runtime must be verified. A desktop x86-64 binary cannot be repackaged as an APK.

## Proposed implementation sequence

### Phase 1 — prove the ARM64 code-generation path

- Build the existing recompiler tools for the build host.
- Use a legally obtained, matching Xbox XBE as a local input to generate guest C++.
- Cross-compile the generated C++ plus the shared runtime with the Android NDK for `arm64-v8a`.
- Audit architecture-sensitive code, atomics, exception handling, memory mapping, guest calling-convention helpers, and generated function trampolines.
- Do not proceed to UI work until a minimal ARM64 executable links successfully.

### Phase 2 — Android platform shell

- Add a separate `platform/android` Gradle/NDK project rather than trying to configure the Windows root CMake target.
- Use SDL3's Android activity integration and Android lifecycle callbacks.
- Reuse the Vulkan renderer where portable; use Android's Vulkan loader and NDK headers.
- Replace Linux crash handling and desktop process assumptions with Android-safe implementations.
- Add Android storage selection using the Storage Access Framework, then copy/read the selected user's game data in app-private storage.
- Add touch controls and controller support; keep the first milestone focused on booting and rendering, not a polished launcher.

### Phase 3 — build and device validation

- Add a reproducible GitHub Actions build for the APK. The workflow must not contain game assets or signing secrets.
- Install and test on Android 11 / ARM64 first, then validate Vulkan 1.1 on Mali-G72.
- Collect logcat output, Vulkan device capabilities, startup stability, frame pacing, and thermal behaviour.
- Only publish an APK after the app builds and a real device test confirms that it starts with user-provided matching assets.

## Current decision

The Xbox recompilation is the best available starting point because it already has the game code and a Vulkan 1.1 Linux renderer. However, Android support is a real porting task, not a manifest-only change. The highest-risk unknown is whether the recompiler's generated guest code and runtime can be compiled and run correctly for Android ARM64. This must be proved before claiming an APK is feasible.

## User data and privacy

Do not commit ISO files, extracted game assets, XBE files, saves, or private signing keys. The user's game data should remain local and be selected from the Android app at runtime wherever possible.
