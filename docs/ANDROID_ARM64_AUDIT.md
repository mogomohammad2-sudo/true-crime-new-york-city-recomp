# Android ARM64 portability audit

This audit is based on the source currently present in this repository. It is not a claim that the game has been ported.

## Findings

### Encouraging: the guest instruction translation is C++-based

- `sdk/tools/recomp/codegen.cpp` emits C++ operations and calls into the guest runtime; it does not emit x86 machine-code blocks for execution on the host.
- `sdk/runtime/cpu/x86_context.h` models the Xbox guest registers in ordinary C++ data structures.
- `sdk/runtime/cpu/x86_ops.h` implements many guest operations using portable C++ and compiler builtins. The memory barrier is a generic Clang/GCC empty inline-assembly barrier.
- Therefore, the guest CPU model and representative generated C++ constructs are plausible candidates for ARM64 compilation. This is not yet proof that all generated functions compile or behave correctly.

### Confirmed blockers

1. `sdk/runtime/app/game_code.cpp` is Windows-only: it includes Windows/XInput headers, invokes `x86_64-pc-windows-msvc` Clang, uses `lld-link`, creates a DLL, and calls x86 CPUID/XGETBV intrinsics. Android needs a new build-at-first-launch path or build-time-generated ARM64 code.
2. `sdk/runtime/cpu/dispatch.cpp` included `<x86intrin.h>` on every non-Windows build even though the current dispatcher implements the guest RDTSC/CPUID responses in portable C++. The unused x86-only include has now been removed; the dispatcher itself is included in the NDK compile probe.
3. `sdk/cmake/XbeRecomp.cmake` and the root CMake project configure a Windows/MSVC-oriented toolchain and package compiler files such as `clang.exe` and `lld-link.exe`. This cannot be reused as an Android app build.
4. `platform/linux/CMakeLists.txt` explicitly applies `-march=x86-64-v2`; the Linux executable is not an ARM64 binary.
5. The Linux host includes desktop crash handling, settings, launcher, SDL windowing, and POSIX process assumptions. An Android SDL activity/lifecycle and storage integration are still required.
6. The Vulkan backend contains Linux/x86-specific sampling code (`REG_RIP`, `REG_RBP`, `ucontext`, `link.h`) and Windows-specific surface code. The sampling profiler is now disabled on Android and the x86-only headers are excluded there; Android surface creation and any remaining unsupported diagnostics must still be isolated.
7. The existing game-data validation and runtime compilation flow is tied to Windows DLLs. Android needs an ARM64 shared-library or static-link equivalent while preserving the exact XBE hash check.

## First automated milestone

`platform/android/arm64_probe.cpp` is a compile-only test of the guest CPU state, helpers, and representative generated-code style. The workflow `.github/workflows/android-arm64-probe.yml` builds it with the Android NDK for `arm64-v8a`.

The first GitHub Actions run passed: the NDK configured the `arm64-v8a` target, compiled both the guest CPU probe and `sdk/runtime/cpu/dispatch.cpp`, and verified that the ARM64 object file was produced. A passing probe proves only that this subset compiles for Android ARM64. It does not prove that the complete generated game code, runtime, SDL3/Vulkan renderer, or APK builds.

## Required next milestones

1. Make dispatch and runtime CPU helpers portable; remove unconditional x86 host intrinsics from Android builds.
2. Generate the matching Xbox guest C++ using the host-side recompiler, then compile every generated partition for `arm64-v8a` with the NDK. Add a link test for all runtime/game symbols.
3. Add an Android SDL3 activity and native CMake target; implement Android lifecycle, Vulkan surface, audio, input/controller and app-private paths.
4. Implement a Storage Access Framework picker for the user's own extracted game folder/disc image. Do not commit XBE, ISO, extracted game assets, saves, or signing keys.
5. Package a debug APK in GitHub Actions, then test on Android 11 and Vulkan 1.1 / Mali-G72 before describing it as playable.

## Current status

The ARM64 probe is an early portability check only. No Android game executable or playable APK is produced yet.
