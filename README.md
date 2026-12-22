# Deadlock Frame Warp (AMD / Vulkan)

A late-latched, mouse-driven **Frame Warp** for **Deadlock** on Linux/Proton + Vulkan, built on top of [OptiScaler](https://github.com/optiscaler/OptiScaler)'s Vulkan Reprojection pipeline.

NVIDIA Reflex 2 Frame Warp is not usable on AMD and Deadlock's public build has no caller for the NGX Latewarp entry point. This project instead turns on OptiScaler's already-existing Vulkan late-latched reprojection output and fixes it for Deadlock with a small ASI plugin: the frame the game just rendered is warped at present time to match mouse input captured during rendering.

![Frame Warp test](assets/warp-test-before-after.png)

> Test-harness capture from the game at 1280x720. The large shift image uses a synthetic 100-count test delta with calibration bypassed so the warp is easy to see. An early calibrated path (half the correct strength, see [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md)) is shown in [`assets/warp-test-calibrated.png`](assets/warp-test-calibrated.png) and animated in [`assets/warp-test.gif`](assets/warp-test.gif).

## Status

Tested on:

- **GPU:** AMD Radeon RX 7800 XT (RDNA3, RADV)
- **OS:** CachyOS / Linux, Proton-CachyOS
- **API:** Deadlock `-vulkan`
- **OptiScaler:** `v10.0.0-dev (a1e0e193) (20261127_133104)` loaded as `winmm.dll`
- **Upscaler path:** OptiScaler `VulkanUpscaler=ffx` (FSR/FFX) + `FGInput=upscaler`

### Platform support

| Platform | Status | Notes |
|---|---|---|
| **Linux / Proton + Vulkan (AMD RDNA3)** | **Tested** | RX 7800 XT (RADV), CachyOS, Proton-CachyOS, OptiScaler `v10.0.0-dev (a1e0e193) (20261127_133104)`. |
| **Windows + Vulkan** | **Untested** | Expected to work with the **same OptiScaler build** and `-vulkan`. The plugin auto-detects whichever OptiScaler proxy DLL is loaded (`winmm.dll`, `dxgi.dll`, `d3d12.dll`, `version.dll`, ...) by code signature. The SDL3 `GetRawInputBuffer` fix is not Linux-specific and applies on Windows too. |
| **NVIDIA (Linux or Windows, Vulkan)** | **Untested** | There is no NVIDIA/NGX-specific path here; it uses OptiScaler's Vulkan Reprojection shader. Keep `VulkanUpscaler=ffx` + `FGInput=upscaler` + `FGOutput=Reprojection` as in the tested config. Native DLSS upscaling bypassing OptiScaler's FFX path may not feed Reprojection. |
| **DX11 / DX12 renderer** | **Not supported** | This project uses OptiScaler's **Vulkan** `Reprojection_Vk` output only. |
| **Other OptiScaler builds** | **Not supported** | The plugin validates the expected code bytes at every hook RVA and refuses to hook (logging an error) if the OptiScaler build differs, instead of crashing. |

If you are on a different OptiScaler build, you will need to update the RVAs and the 16-byte signatures in [`src/framewarp.cpp`](src/framewarp.cpp) and rebuild.

This is a **mouse warp**. It turns the image with the newest mouse input and, using the depth buffer, moves near and far things by different amounts, because Deadlock's camera orbits your hero (see [`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md)):

- Uses OptiScaler's `Reprojection_Vk` late-latched reprojection compute shaders.
- Uses the game's DLSS/FSR2 upscaler inputs (`Depth`, `MotionVectors`, `HudlessColor` via OptiScaler's HUDfix).
- Auto-detects your Deadlock `mouse_sensitivity` (and `mouse_sensitivity_y_scale`) from Steam's `citadel_hero_settings.lst`; override with `framewarp.ini` or env vars if needed.
- Matches Deadlock's real turn rate, `2 * m_yaw * sensitivity` degrees per count, including scoped and changed FOV.
- Works around OptiScaler's Vulkan `RawInputHook` breaking SDL3's `GetRawInputBuffer` path: the game keeps its own raw input registration, and the plugin feeds `InputCollection` from `GetRawInputBuffer` instead.
- Does not warp for the hero's own movement (walking, dashing), only for mouse turns. Not a full Reflex 2 camera integration.
- UI/HUD stability relies on OptiScaler's HUDfix path (`HUDFix*` options below).

> **Offline / sandbox use only.** Do not use mods like this in online matchmaking. This repository contains no game binaries, no OptiScaler binaries, and no NVIDIA code.

## Requirements

- A working OptiScaler Vulkan setup for Deadlock (`LoadAsiPlugins=true`, `VulkanUpscaler=ffx`, Vulkan spoofing enabled).
- The **specific OptiScaler build** listed above. The plugin hooks internal OptiScaler functions at fixed RVAs and validates 16-byte code signatures before hooking; another OptiScaler build will be rejected with a log error until its RVAs/signatures are updated in [`src/framewarp.cpp`](src/framewarp.cpp).
- No extra runtime DLLs are needed by the plugin (the build statically links its runtime).

## Installation

1. **Get the plugin** by building it (see [Build from source](#build-from-source)), or use the `framewarp.asi` artifact from a release.

   On Windows the same steps apply: put `framewarp.asi` in `...\Deadlock\game\bin\win64\OptiScaler\plugins\framewarp.asi` and launch with `-vulkan`. The plugin finds whether OptiScaler is acting as `winmm.dll`, `dxgi.dll`, `d3d12.dll`, etc. by matching build signatures. You can force a module name with `FRAMEWARP_MODULE=dxgi.dll` if needed.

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

4. Launch Deadlock with `-vulkan`, and select **FSR3** as the upscaler in the game's video settings (`r_citadel_upscaling 3`). With FSR2 (`2`) OptiScaler gets no upscaler input and the warp never runs. DLSS (`4`) fell back to FSR3 on the tested AMD setup. Also keep low latency mode on (`r_low_latency 1`).

5. On the first frames, check `framewarp.log` next to `framewarp.asi` (or `FRAMEWARP_LOG`). A working setup logs:

   ```text
   auto sensitivity: 0.4000 (yScale 1.000) from ...\1422450\remote\cfg\citadel_hero_settings.lst
   anti-lag hook=1 earlyBaseline=1 timingLog=0 zoomScaling=1 orbitShaders=1 orbitCamera=1
   Deadlock Frame Warp 0.4.0: module=... hooks fillout=0 snf=0 dispatch=0 getrawinputbuffer=0 ...
   StartNewFrame -> frame 1 (prepared 1)
   FilloutReprojectionData #1 ...
   raw input fix: ... restored=1
   Dispatch calibration: pixelAngle=... yawPerPixel=... pitchPerPixel=...
   ```

   OptiScaler's log should contain `Reprojection_Vk::CreateSwapchain ... can reproject: true`.

### Disable / uninstall

- Set `[FrameGen] Enabled=false` (or `FGOutput=noFG`) in `OptiScaler.ini`, **or**
- delete `OptiScaler/plugins/framewarp.asi`.

Keep `[FrameGen] Enabled=false` while the plugin is missing: OptiScaler's Vulkan Reprojection will crash without the camera-basis fix on its upscaler-input path.

## Tuning

The plugin matches Deadlock's default mouse settings:

| Setting | Default | Override |
|---|---|---|
| `sensitivity` | **Auto** from Deadlock's `citadel_hero_settings.lst` (fallback `0.4`) | `framewarp.ini` `Sensitivity=` / `FRAMEWARP_SENSITIVITY` |
| `y sensitivity scale` | **Auto** from same file (fallback `1.0`) | `framewarp.ini` `YSensitivityScale=` / `FRAMEWARP_YSENSITIVITYSCALE` |
| `m_yaw` | `0.022` deg/count | `framewarp.ini` `MYaw=` / `FRAMEWARP_MYAW` |
| `m_pitch` | `0.022` deg/count | `framewarp.ini` `MPitch=` / `FRAMEWARP_MPITCH` |
| warp strength | `1.0` (0 = off, 0.5 = half rotation) | `framewarp.ini` `Strength=` / `FRAMEWARP_STRENGTH` |
| warp baseline | `EarlyBaseline=true`: from the game's input sample; `false`: from the upscaler pass | `framewarp.ini` / `FRAMEWARP_EARLY_BASELINE` |
| timing log | `TimingLog=false` | `framewarp.ini` / `FRAMEWARP_TIMING_LOG` |
| third person camera | `OrbitCamera=true`: warps by depth around your hero; off = plain rotation | `framewarp.ini` / `FRAMEWARP_ORBIT_CAMERA` |
| FOV scaling | `ZoomScaling=true`: follows how the game changes sensitivity when scoped or when the FOV changes | `framewarp.ini` / `FRAMEWARP_ZOOM_SCALING` |
| log path | `framewarp.log` beside plugin | `FRAMEWARP_LOG` |
| OptiScaler module | Auto-detected by build signature | `FRAMEWARP_MODULE` |

Sensitivity is read automatically from Steam userdata (`userdata/<id>/1422450/remote/cfg/citadel_hero_settings.lst`), searching Proton's Steam install and standard Windows Steam paths. You normally don't need to touch it; if the log says “Deadlock settings not found”, override it with [`config/framewarp.ini`](config/framewarp.ini) next to `framewarp.asi` or the env vars. Environment variables override `framewarp.ini`, which overrides values saved from the OptiScaler menu.

Everything except the log path and module name can also be changed live in the **Frame Warp** tab of the OptiScaler menu.

`Strength=0.5` halves the warp rotation; `Strength=0` keeps all other fixes (including raw input) but disables the warp rotation itself.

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
3. `framewarp.asi` hooks internal OptiScaler functions to supply an orthonormal camera basis, start each frame's mouse delta at the moment the game sampled input for it (from its `vkAntiLagUpdateAMD` markers, falling back to `StartNewFrame`), write Deadlock's mouse calibration into `ReprojectionParams`, and keep the game's SDL3 raw input working (feeding `InputCollection` from `GetRawInputBuffer`).

## Repository layout

```text
src/framewarp.cpp                  Plugin source
shaders/                           Replacement warp shaders, compiled by scripts/build_shaders.sh
include/optiscaler_plugin.h        OptiScaler plugin API header (MIT)
config/OptiScaler.framewarp.ini    Required OptiScaler settings
config/framewarp.ini               Optional plugin settings (sensitivity, strength)
scripts/build.sh                   Cross-build with mingw-w64
scripts/install.sh                 Copy plugin into OptiScaler/plugins
docs/HOW_IT_WORKS.md               Technical writeup and offsets
assets/                            Captured before/after test images
third_party/minhook/               MinHook source (BSD-2-Clause)
```

## Testing / reports

Want to test? See [`TESTING.md`](TESTING.md) and open a **Tester report / bug report** issue with your platform, logs, and settings.

Especially looking for testers on:

- **Windows + Vulkan**
- **NVIDIA (Linux or Windows) + Vulkan** with `VulkanUpscaler=ffx` + `FGInput=upscaler` + `FGOutput=Reprojection`
- **Steam Deck / SteamOS / RDNA2** and other AMD GPUs
- **Other OptiScaler builds** — the plugin rejects unknown builds safely; report the OptiScaler version string and proxy DLL hash if you want support added

**Offline / sandbox testing only — not for online matchmaking.**

## Credits

- [OptiScaler](https://github.com/optiscaler/OptiScaler) — Vulkan Reprojection, `Reprojection_Vk`, `Reproj_Vk`, `RawInputHook`, `InputCollection`.
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu — BSD-2-Clause.
- `include/optiscaler_plugin.h` — MIT, from OptiScaler's plugin SDK.

## License

MIT, see [`LICENSE`](LICENSE), except `shaders/` and the generated `src/orbit_shaders.h`: they are derived from OptiScaler's shaders and stay under OptiScaler's license (GPL-3.0, see [`shaders/LICENSE`](shaders/LICENSE)). A compiled `framewarp.asi` contains them, so distribute it under GPL-3.0 terms. Third-party licenses remain with their respective projects (`third_party/minhook/LICENSE.txt`, header notice in `include/optiscaler_plugin.h`).
