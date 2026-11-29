# True Crime: New York City - native Linux / SteamOS

This is the native SDL3 + Vulkan build. It does not use Proton.

## Requirements

- 64-bit x86 Linux with glibc 2.38 or newer (SteamOS 3.6+, current Arch, Ubuntu 24.04+).
- A Vulkan 1.1 GPU and driver (Mesa RADV/Intel, current NVIDIA). MSAA needs a
  Vulkan 1.2 driver; without it the other options still work and MSAA falls back
  to one sample.
- Your own copy of the matching Xbox release: extracted files or the `.iso`.
  No game assets are included.

## Install

1. Extract the tarball into a folder you can write to.
2. Run `./TrueCrimeNYC` to open the launcher.
3. Select your Xbox ISO and choose **Launch game**. The ISO stays in its original
   location. If you already have a disc image or extracted files in `assets/`
   beside the executable, choose **Use local assets**.
4. Use the **Graphics** tab to change display and rendering settings before launching.
   **Save graphics** also saves changes without starting the game.

Pass a folder or image on the command line to start directly. Use
`--skip-launcher` for direct startup with local assets:

```sh
./TrueCrimeNYC --skip-launcher
./TrueCrimeNYC --assets /path/to/game
./TrueCrimeNYC --iso "/path/to/True Crime - New York City (USA).iso"
```

The launcher detects the US NTSC and both supported European PAL discs by their XBE.
Each region has its own saves and settings.

The launcher's **Audio** tab sets Mono, Stereo or Dolby Pro Logic II output and an optional
master/music/SFX/ambient/voice/cinema volume mix. Linux always opens a stereo 48 kHz stream, so the
Windows-only **Force stereo output** option is not shown.

The package also contains:

- `TrueCrimeNYC`: the launcher and NTSC executable.
- `regions/TrueCrimeNYCPAL` and `regions/TrueCrimeNYCPALEU`: the two PAL game executables. Always start
  `TrueCrimeNYC`; it starts the one that matches your disc.
- `lib/libshaderc.so.1`: the bundled shader compiler, loaded from beside the
  executable.
- SDL3: either linked into the executables (the normal release, so no system
  SDL3 is required) or bundled as `lib/libSDL3.so.0`. Its 2D renderer is
  enabled, which the launcher needs.
- `README.md`, `README-LINUX.md`, `BUILD.txt` and `THIRD_PARTY.txt`.
- `SHA256SUMS` and `UPDATE-PROTOCOL` for verifying update packages.
- `LICENSES/XboxXBE-Recomp-LICENSE.txt` for the SDK, plus `LICENSES/imgui-LICENSE.txt`
  and the shaderc/glslang copyright files when the build host provides them.
- The FidelityFX 1.1.4 licence. Packages built with the optional DLSS SDK also
  include the Linux DLSS runtime and NVIDIA RTX SDK licence.
- `assets/PUT-THE-GAME-HERE.txt`; no game files are included.

## Steam and SteamOS handhelds

The same steps apply to Steam Deck and other SteamOS handhelds.

1. Steam -> Games -> **Add a Non-Steam Game** -> **Browse** -> select `TrueCrimeNYC`.
2. Properties -> Compatibility: leave Proton **off**. This is a native build.
3. Optionally set **Start In** to the folder that contains `TrueCrimeNYC`.
4. Launch from Desktop Mode or Game Mode.

In Game Mode, leave the in-game display mode on **Borderless**; the window fills
gamescope's output.

## Controls

See `README.md`. **F10**, or **Back + Start** on controller 1, opens the Graphics
menu. The menu works with keyboard, mouse and controller.

TAA and FSR 3.1 use the Vulkan motion target and require independent blending.
FSR 3.1 supports Performance (50%), Balanced (58%), Quality (67%) and Native AA
(100%). It restores marked HUD pixels after upscaling and uses a reactive mask
for translucent effects. Supported GPUs use the FP16 and wave64 shader variants.

Experimental Vulkan DLSS is available in builds configured with
`-DTCNYC_DLSS_SDK=/path/to/NVIDIA/DLSS`. It uses the same render scales and
requires an NVIDIA RTX GPU and the NGX runtime. Native RTX rendering still
needs validation.

Button prompts follow the controller in use: Steam Deck prompts for the Deck's own controller,
PlayStation prompts for a PlayStation pad (also behind Steam Input), and Xbox prompts for an Xbox pad
or another handheld's built-in controller (ROG Ally, Legion Go). If the guess is
wrong, for example an Xbox pad used through Steam Input on a Deck, set `prompt_style` in
`settings.toml`: 0 automatic, 1 original, 2 Xbox, 3 PlayStation, 4 Steam Deck.

## Paths

- Logs: `logs/` beside the executable.
- Game data and saves: `hdd/` beside the executable.
- Texture packs: `textures/replacement/` beside the executable.
- Texture dumps: `textures/dumps/` beside the executable.
- Settings: `$XDG_CONFIG_HOME/TrueCrimeNYC/settings.toml`
  (normally `~/.config/TrueCrimeNYC/settings.toml`).
- Shader cache: `$XDG_CACHE_HOME/TrueCrimeNYC/shaders`
  (normally `~/.cache/TrueCrimeNYC/shaders`).

## Texture packs

The Graphics menu has **Custom textures** and **Dump textures**. Dumps go to
`textures/dumps/` (PNG by default, or DDS from the menu) with names such as
`256x256_0123456789abcdef_DXT1.png`. To replace a texture, put an image with the
same name in `textures/replacement/`; PNG of any resolution and DDS are read.
The key in the name is a hash of the texture's bytes, so names match the Windows
build and packs can be shared. Replacement images get a mip chain automatically
when the file has a single level. Turning **Custom textures** off ignores the
pack without deleting it.

Keep the package in a writable folder: logs, saves and the shader cache must be
written. The first frames compile shaders; later runs reuse the cache. Deleting the
cache is safe and only costs one slower start.

## Troubleshooting

- `TCNYC_PERF=1 ./TrueCrimeNYC` logs a per-frame CPU breakdown every 60 frames:
  draw, texture/upload, descriptor, overlay and present wait. Include those lines
  when reporting performance.
- `TCNYC_TRACE=1 ./TrueCrimeNYC`, then press **F3** when a visual problem is on
  screen: `logs/trace_<frame>.tga` (the guest front buffer),
  `logs/trace_<frame>_present.tga` (the finished swapchain image, after gamma,
  contrast and the overlay) and `.txt` (the complete draw list with targets,
  textures, blend, depth and cull) are saved. Include all three when reporting.
  `TCNYC_TRACE_AT=<frame>` captures that frame without pressing F3;
  `TCNYC_DUMP_TARGETS=1` also writes every live render target, and
  `TCNYC_DUMP_TEX=<hex,hex>` writes named source textures.
- `TCNYC_AO_PROBE=1 ./TrueCrimeNYC` writes the first AO distance and occlusion images to
  `logs/ao_dist.pgm` and `logs/ao_probe.pgm` for comparing against Windows.
- `TCNYC_RENDERER=software ./TrueCrimeNYC` selects the CPU reference renderer
  (very slow). It is useful to check whether a problem is GPU-specific.
- `SDL_VIDEODRIVER=wayland` or `SDL_VIDEODRIVER=x11` forces a video backend.
  Game Mode uses Wayland/gamescope.
- "SDL not built with rendering support" means the launcher's SDL3 was built
  with `SDL_RENDER=OFF`. Use the official package (SDL3 is linked or bundled
  there with the renderer on), or rebuild with an SDL3 that has its renderer.
- The log is the first place to look. Include `logs/tcnyc.log` when reporting a
  problem. The `vulkan:` lines name the GPU and the present mode.
- "another release" means the game files do not match this build's XBE. There is no
  dialog on Linux; set `TCNYC_ALLOW_OTHER_RELEASE=1` only if you deliberately want to
  run a mismatched release.
- On a system without a Vulkan driver, install the distribution's Mesa Vulkan
  package (`mesa-vulkan-drivers`, `vulkan-radeon`, `vulkan-intel`, ...).

### If the game crashes or freezes

The game writes what it knows to its log and saves a dedicated report under
`CrashDumps/` before it closes, so please attach both to the bug report, not
only a description.

1. Reproduce the crash or freeze once more.
   - **Crash:** the log ends with `linux crash:` lines (the signal, registers,
     host backtrace and the game's own call stack) and writes a timestamped
     `CrashDumps/crash-*.txt` file.
   - **Freeze:** leave the game frozen for **at least 15 seconds** before closing
     it. After 10 seconds without a new frame it writes `linux threads:` lines
     with every thread's call stack and saves `CrashDumps/hang-*.txt`. On a
     desktop you can also ask for that report at any time from a terminal with
     `pkill -QUIT TrueCrimeNYC`; the game keeps running.
2. Close the game (on Steam Deck, press the **Steam** button and choose **Exit
   game** if it is frozen).
3. Find the game's folder: the one with the `TrueCrimeNYC` file in it. On Steam
   Deck, switch to **Desktop Mode** (Steam button > Power > Switch to Desktop) and
   open it in the Dolphin file manager.
4. Attach to the report:
   - `logs/tcnyc.log` (the log of the last run; start the game again only after
     you have copied it, because the next run replaces it);
   - the `CrashDumps` folder (`crash-*.txt` / `hang-*.txt` reports — these survive
     restarting the game — plus any small `.bin` files with the game memory
     around the crash);
   - which release you run (the version in the launcher, e.g. `0.9.2-beta.5.1`),
     and what you were doing (mission, race, menu).

## Licenses

The executable links SDL3 (statically when the SDL3 package provides the static
target, otherwise the shared SDL3 library) and statically links Dear ImGui.
shaderc is loaded at run time from the bundled `lib/libshaderc.so.1`. See
`THIRD_PARTY.txt` and `LICENSES/`.
