# Deadlock Frame Warp (AMD / Vulkan)

A late-latched, mouse-driven **Frame Warp** for **Deadlock** on Linux/Proton + Vulkan, built on top of [OptiScaler](https://github.com/optiscaler/OptiScaler)'s Vulkan Reprojection pipeline.

NVIDIA Reflex 2 Frame Warp is not usable on AMD and Deadlock's public build has no caller for the NGX Latewarp entry point. This project instead turns on OptiScaler's already-existing Vulkan late-latched reprojection output and fixes it for Deadlock with a small ASI plugin: the frame the game just rendered is warped at present time to match mouse input captured during rendering.

![Frame Warp test](assets/warp-test-before-after.png)

> Test-harness capture from the game at 1280x720. The large shift image uses a synthetic 100-count test delta with calibration bypassed so the warp is easy to see. The real calibrated path (~6.8 px for 100 counts at Deadlock's default sensitivity) is shown in [`assets/warp-test-calibrated.png`](assets/warp-test-calibrated.png) and animated in [`assets/warp-test.gif`](assets/warp-test.gif).

## Status

Tested on:

- **GPU:** AMD Radeon RX 7800 XT (RDNA3, RADV)
- **OS:** CachyOS / Linux, Proton-CachyOS
- **API:** Deadlock `-vulkan`
- **OptiScaler:** `v10.0.0-dev (a1e0e193) (20261127_133104)` loaded as `winmm.dll`
- **Upscaler path:** OptiScaler `VulkanUpscaler=ffx` (FSR/FFX) + `FGInput=upscaler`

This is a **rotation-only mouse warp**:

- Uses OptiScaler's `Reprojection_Vk` late-latched reprojection compute shaders.
- Uses the game's DLSS/FSR2 upscaler inputs (`Depth`, `MotionVectors`, `HudlessColor` via OptiScaler's HUDfix).
- Corrects for Deadlock's `sensitivity` and `m_yaw` / `m_pitch` settings.
- Works around OptiScaler's Vulkan `RawInputHook` breaking SDL3's `GetRawInputBuffer` path: the game keeps its own raw input registration, and the plugin feeds `InputCollection` from `GetRawInputBuffer` instead.
- Does not implement depth/parallax camera translation, third-person orbit translation, or a full Reflex 2 camera integration.
- UI/HUD stability relies on OptiScaler's HUDfix path (`HUDFix*` options below).

> **Offline / sandbox use only.** Do not use mods like this in online matchmaking. This repository contains no game binaries, no OptiScaler binaries, and no NVIDIA code.

## Requirements

- A working OptiScaler Vulkan setup for Deadlock (`LoadAsiPlugins=true`, `VulkanUpscaler=ffx`, Vulkan spoofing enabled).
- The **specific OptiScaler build** listed above. The plugin hooks internal OptiScaler functions at fixed RVAs (`0x83d40`, `0x836d0`, `0x175c80`); another OptiScaler build will need its RVAs updated in [`src/framewarp.cpp`](src/framewarp.cpp).
- No extra runtime DLLs are needed by the plugin (the build statically links its runtime).

## Installation

1. **Get the plugin** by building it (see [Build from source](#build-from-source)), or use the `framewarp.asi` artifact from a release.

2. Copy `framewarp.asi` into Deadlock's OptiScaler plugins directory:

   ```bash
   ./scripts/install.sh "/path/to/Deadlock/game/bin/win64/OptiScaler/plugins"
   ```

   Typical Linux/Proton path:

   ```text
   .../steamapps/common/Deadlock/game/bin/win64/OptiScaler/plugins/framewarp.asi
   ```

3. Merge the keys from [`config/OptiScaler.framewarp.ini`](config/OptiScaler.framewarp.ini) into your `OptiScaler.ini` (next to `deadlock.exe` / `game/bin/win64`):

   ```ini
   [FrameGen]
   Enabled=true
   FGInput=upscaler
   FGOutput=Reprojection

   [OptiFG]
   DisableHUDFix=false
   HUDFix=true
   HUDLimit=1
   HUDFixExtended=true
   HUDFixUITexture=true
   HUDFixUIUnblend=true

   [Reprojection]
   FillMode=image
   EdgeBlend=dithering
   DepthCutoff=0.1
   CutoffExpand=1
   LateLatch=true
   DirectionCache=true
   ParallaxAuto=true
   ParallaxScale=0.0
   ThirdPersonDetection=false
   Source=mouse
   CameraTranslation=full

   [Plugins]
   LoadAsiPlugins=true

   [Spoofing]
   Vulkan=true

   [Log]
   LogToFile=true
   LogLevel=2
   ```

   `ThirdPersonDetection=false` + `Source=mouse` keeps the warp in mouse-rotation mode, since this plugin does not feed the game camera.

4. Launch Deadlock with `-vulkan`.

5. On the first frames, check `framewarp.log` next to `framewarp.asi` (or `FRAMEWARP_LOG`). A working setup logs:

   ```text
   Deadlock Frame Warp 0.1.0: winmm=... hooks fillout=0 snf=0 dispatch=0 ...
   StartNewFrame -> frame 1
   FilloutReprojectionData #1 ...
   Dispatch calibration: pixelAngle=0.002285 yawPerPixel=0.067212 pitchPerPixel=0.067212
   ```

   OptiScaler's log should contain `Reprojection_Vk::CreateSwapchain ... can reproject: true`.

### Disable / uninstall

- Set `[FrameGen] Enabled=false` (or `FGOutput=noFG`) in `OptiScaler.ini`, **or**
- delete `OptiScaler/plugins/framewarp.asi`.

Keep `[FrameGen] Enabled=false` while the plugin is missing: OptiScaler's Vulkan Reprojection will crash without the camera-basis fix on its upscaler-input path.

## Tuning

The plugin matches Deadlock's default mouse settings:

| Setting | Default | Env override |
|---|---|---|
| `sensitivity` | `0.4` | `FRAMEWARP_SENSITIVITY` |
| `m_yaw` | `0.022` deg/count | `FRAMEWARP_MYAW` |
| `m_pitch` | `0.022` deg/count | `FRAMEWARP_MPITCH` |
| warp strength | `1.0` (0 = off, 0.5 = half rotation) | `FRAMEWARP_STRENGTH` |
| log path | `framewarp.log` beside plugin | `FRAMEWARP_LOG` |

If you change your in-game sensitivity, set `FRAMEWARP_SENSITIVITY` in the game's environment (for example in Steam launch options or your launcher script) so the warp rotation matches what the game camera will actually do.

Reprojection-related OptiScaler options you can experiment with:

- `[Reprojection] FillMode=image|soft|strech|debug` — edge fill mode.
- `[Reprojection] EdgeBlend=dithering|noise|crossfade|none`.
- `[Reprojection] DepthCutoff` / `CutoffExpand` — motion-vector cutoff mask.

## Build from source

On Arch/CachyOS or Debian/Ubuntu, install the mingw-w64 cross compiler:

```bash
# Arch / CachyOS
sudo pacman -S mingw-w64-gcc

# Debian / Ubuntu
sudo apt install g++-mingw-w64-x86-64
```

Then:

```bash
./scripts/build.sh
# -> dist/framewarp.asi
./scripts/install.sh "/path/to/Deadlock/game/bin/win64/OptiScaler/plugins"
```

The build vendors MinHook (BSD-2-Clause) in `third_party/minhook` and the OptiScaler plugin API header (MIT) in `include/`.

## How it works

See [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md) for the reverse-engineering details and field layouts. Short version:

1. OptiScaler's `Reprojection_Vk` already implements a late-latched reprojection pass around Vulkan present, driven by mouse deltas from `RawInputHook` / `InputCollection`.
2. On Vulkan, its upscaler-input path was missing a camera basis, never reset the mouse delta slots, and left mouse calibration at 1 pixel-angle per count.
3. `framewarp.asi` hooks four internal OptiScaler functions to supply an orthonormal camera basis, reset the mouse-delta baseline at `StartNewFrame` (so only post-render input is warped; no double rotation), write Deadlock's mouse calibration into `ReprojectionParams`, and keep the game's SDL3 raw input working (feeding `InputCollection` from `GetRawInputBuffer`).

## Repository layout

```text
src/framewarp.cpp                  Plugin source
include/optiscaler_plugin.h        OptiScaler plugin API header (MIT)
config/OptiScaler.framewarp.ini    Required OptiScaler settings
scripts/build.sh                   Cross-build with mingw-w64
scripts/install.sh                 Copy plugin into OptiScaler/plugins
docs/HOW_IT_WORKS.md               Technical writeup and offsets
assets/                            Captured before/after test images
third_party/minhook/               MinHook source (BSD-2-Clause)
```

## Credits

- [OptiScaler](https://github.com/optiscaler/OptiScaler) — Vulkan Reprojection, `Reprojection_Vk`, `Reproj_Vk`, `RawInputHook`, `InputCollection`.
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu — BSD-2-Clause.
- `include/optiscaler_plugin.h` — MIT, from OptiScaler's plugin SDK.

## License

MIT — see [`LICENSE`](LICENSE). Third-party licenses remain with their respective projects (`third_party/minhook/LICENSE.txt`, header notice in `include/optiscaler_plugin.h`).
