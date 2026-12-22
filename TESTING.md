# Testing / tester reports

**Offline / sandbox testing only.** Do not use this in online matchmaking. Prefer `-insecure` or an offline/local bot match when testing. Modifying a Valve game process may violate rules or trigger anti-cheat; test at your own risk.

## Current status

| Platform | Status |
|---|---|
| Linux/Proton + Vulkan + AMD RDNA3 | Tested (RX 7800 XT, CachyOS, Proton-CachyOS, 2560×1440) |
| Windows + Vulkan | Untested |
| NVIDIA (Linux or Windows) + Vulkan | Untested |
| Steam Deck / SteamOS (RDNA2, gamescope) | Untested |
| Intel Arc + Vulkan | Untested |
| DX11/DX12 Deadlock renderer | Not supported |
| OptiScaler builds other than `v10.0.0-dev (a1e0e193) (20261127_133104)` | Not supported (plugin rejects the build safely) |

## Hard requirements

- Deadlock running with **Vulkan** (`-vulkan`)
- OptiScaler loaded as a proxy DLL with `LoadAsiPlugins=true`
- OptiScaler build **`v10.0.0-dev (a1e0e193) (20261127_133104)`**
- `VulkanUpscaler=ffx`, `FGInput=upscaler`, `FGOutput=Reprojection` (see `config/OptiScaler.framewarp.ini`)
- **FSR3** selected in the game's video settings (not FSR2). If the log never shows `StartNewFrame`, this is the usual reason
- `framewarp.asi` in `.../game/bin/win64/OptiScaler/plugins/`

If `framewarp.log` says `no matching OptiScaler build found`, the plugin refused to hook because the loaded OptiScaler does not match the supported build. That is intentional (it avoids crashing an unknown build). Please still report it with the info below.

## What we want tested

1. **Linux/Proton:** RDNA2 (RX 6000 / Steam Deck), RDNA3, RDNA4, Intel Arc, different Proton versions, gamescope vs desktop, 1280×720 / 1440p / 4K.
2. **Windows + Vulkan:** Windows 10/11, AMD/NVIDIA/Intel, `-vulkan`, different OptiScaler proxy names (`winmm.dll`, `dxgi.dll`, etc.). Confirm mouse movement works and the warp responds.
3. **NVIDIA + Vulkan:** please use `VulkanUpscaler=ffx` + `FGInput=upscaler` + `FGOutput=Reprojection`. Native DLSS bypassing OptiScaler's FFX path may not feed Reprojection.
4. **Sensitivity / calibration:** check the `auto sensitivity` line in `framewarp.log`. A/B test `Strength=0` vs `Strength=1` via `framewarp.ini` or `FRAMEWARP_STRENGTH`. `Strength=0` keeps your normal mouse input and disables only the warp rotation. If `Strength=1` feels too fast/overshoots or too weak, report your in-game sensitivity and the values you used.
   Also A/B `EarlyBaseline` in the Frame Warp tab, and include a few `Timing:` lines (`TimingLog=true`).
5. **Stability:** alt-tab / focus loss and regain, clicking the window, resolution changes, 10+ minutes of play, map transitions, screenshot/recording software.
6. **HUD/UI:** whether the HUD moves with the warp or stays static (OptiScaler HUDfix is used).
7. **Performance:** compare frame time/FPS with `Strength=0` vs `Strength=1` if you can.

## How to report

Open a **Tester report / bug report** issue using the GitHub issue template and include:

- OS + version (`/etc/os-release` on Linux; Windows version on Windows)
- GPU + driver (`vulkaninfo --summary` or `glxinfo -B` on Linux; driver version on Windows)
- Proton/Wine version (Linux) or Windows version
- Deadlock launch options and renderer (`-vulkan`)
- Resolution + in-game FOV/sensitivity
- OptiScaler version string (from `OptiScaler.log`, line starting `OptiScaler v...`)
- Proxy DLL name and size/hash, e.g. `winmm.dll` (Linux: `sha256sum .../game/bin/win64/winmm.dll`; Windows: `certutil -hashfile winmm.dll SHA256`)
- `framewarp.log` (next to `framewarp.asi`, or at `FRAMEWARP_LOG`)
- Relevant lines from `OptiScaler.log` (next to `deadlock.exe` / `game/bin/win64`)
- Whether the game's camera/mouse itself works, whether the warp effect is visible, and whether it feels too fast / too slow / jittery
- `framewarp.ini` / env values if you changed them
- Whether `auto sensitivity` found the right value (compare against in-game sensitivity)

Do **not** upload game DLLs or other copyrighted binaries — just version strings, hashes, and logs.

### Log locations

Typical Linux/Proton paths under the Deadlock install directory:

```text
.../game/bin/win64/OptiScaler/plugins/framewarp.log
.../game/bin/win64/OptiScaler.log
```

If `FRAMEWARP_LOG` is set, `framewarp.log` is written there instead. The plugin's log path is also shown in the `module=...` line at startup.

Expected startup lines:

```text
auto sensitivity: 0.4000 (yScale 1.000) from ...\1422450\remote\cfg\citadel_hero_settings.lst
anti-lag hook=1 earlyBaseline=1 timingLog=0 zoomScaling=1 orbitShaders=1 orbitCamera=1
Deadlock Frame Warp 0.4.0: module=... hooks fillout=0 snf=0 dispatch=0 getrawinputbuffer=0 ...
StartNewFrame -> frame 1 (prepared 1)
FilloutReprojectionData #1 ... 2560x1440 vfov=...
raw input fix: ... restored=1
Dispatch calibration: pixelAngle=... yawPerPixel=... pitchPerPixel=...
```

Also check `OptiScaler.log` for:

```text
Reprojection_Vk::CreateSwapchain Format: ... can reproject: true
```

## Known limitations (not bugs)

- Rotation-only warp: no camera translation/parallax, third-person orbit pivot, or full Reflex 2 camera reconstruction.
- Approximately up to ~1 frame of mouse-look latency reduction; not faster rendering/FPS or simulation.
- Only Vulkan Renderer; DX11/DX12 is unsupported.
- Fixed to one OptiScaler build; other builds require updating RVAs/signatures in `src/framewarp.cpp` and rebuilding.
- HUD stability depends on OptiScaler HUDfix; UI may still be imperfect in some scenes.
