# How it works

## Background

NVIDIA Reflex 2 Frame Warp reprojects the just-rendered frame at the last moment before present using the newest camera/input. On AMD, NVIDIA's NGX Feature 15 (`Latewarp`) is not usable. In the public Deadlock build, the engine also has no caller for `CNVReflexVulkan::LatewarpPrepare` (`rendersystemvulkan.dll + 0x3c6e0` / vtable slot `0x4d8`), so simply faking a Feature 15 provider does not make the game request a warp.

OptiScaler v10 already contains a Vulkan reprojection module (`Reprojection_Vk` + `Reproj_Vk`, branded as its "Reprojection" FG output). It records compute shaders in `vkQueuePresentKHR` that warp the presented frame using late-latched mouse input, depth, motion vectors, HUDless color and UI unblending. On Vulkan with the upscaler as input, three pieces were incomplete for Deadlock:

1. **No camera basis.** `Reproject::FilloutStruct` reads `FilloutData::cameraRight/Up/Forward` and calls `XMMatrixRotationAxis`. With no game-camera feed these vectors are zero and DirectXMath asserts (`!XMVector3Equal(Axis, XMVectorZero())`). The plugin writes an orthonormal Z-up frame in `IFGFeature::FilloutReprojectionData` (right `+Y`, up `+Z`, forward `+X`) before `FilloutStruct` runs. For rotation-only mouse warping, only orthonormality matters, not the world orientation.
2. **Mouse delta never resets per frame.** `InputCollection::addNewDelta` adds the mouse delta to all 8 `simToPresentDeltas` slots and to the `cumulativeX/Y` counters, and writes the cumulative total to the GPU-visible live sinks used for late latching. `InputCollection::startCollectingForFrame(frameId)` zeroes the slot for the frame and records `simStartCumulative[frameId & 7]`. In this OptiScaler build, that function is only called from `ReflexHooks::processGameMarker` (the D3D marker path); `hkNvAPI_Vulkan_SetLatencyMarker` does not call it. Result: the delta grows forever. The plugin hooks `IFGFeature::StartNewFrame`, which increments `_frameCount` and returns it, and calls `startCollectingForFrame(frameCount)` for that frame. `StartNewFrame` runs during the upscaler pass after the game's simulation tick/camera update, so the baseline excludes input already applied to the rendered camera (avoiding double rotation / perceived high sensitivity), while the GPU-visible live sink still accumulates mouse movement arriving during GPU execution until the warp shader runs.
3. **RawInputHook breaks Deadlock's mouse input.** Deadlock uses SDL3, whose raw input thread drains mouse events with `GetRawInputBuffer()`. OptiScaler's `RawInputHook` hijacks the mouse `RegisterRawInputDevices` registration to its own hidden window and forwards events only as fake `WM_INPUT` handles read through `GetRawInputData()`. SDL3 never calls `GetRawInputData` for those, so the game receives no mouse input at all (while OptiScaler's `InputCollection` still gets events and the warp keeps working). The plugin:
   - redirects OptiScaler's `hkRegisterRawInputDevices` entry to a pass-through that calls the Detours trampoline;
   - restores the game's mouse registration on the game window (window/flags read from the `RawInputHook` instance);
   - hooks `user32!GetRawInputBuffer` and feeds each relative mouse delta into `InputCollection` (updating both the delta slots and the GPU-visible live sinks) while forwarding the buffer unchanged to SDL3.

4. **Wrong mouse calibration.** `Reproject::FilloutStruct` normally learns `Calibration = {yawFromX, yawFromY, pitchFromX, pitchFromY}` by comparing mouse movement with the game camera rotation. Without a game camera feed, the synthetic basis stays fixed, so it either remains at the default `1.0` (one pixel-angle per mouse count) or gets zeroed after enough samples. Deadlock's actual per-count rotation is:

   ```
   yaw/pitch per count = m_yaw / m_pitch * sensitivity   (degrees)
                       = 0.022 * 0.4 * pi / 180          (radians)
                       = 0.000153589 rad/count
   ```

   The shader computes `pitch/yaw = MouseDelta * PixelAngle * Calibration`. `PixelAngle` is `2*atan(tanHalfFovY / screenHeight)` in `ReprojectionParams` at offset `0x90`. The plugin overrides `ReprojectionParams::Calibration` at offset `0x80` in `Reproject_Vk::Dispatch` with:

   ```
   k = (m_yaw * sensitivity * pi / 180) / PixelAngle
   Calibration = { +k, 0, 0, -k }
   ```

   `Calibration.w` is negated because Windows raw input `RAWMOUSE.lLastY` is positive when the mouse moves **down**, while the synthetic basis' pitch direction maps positive input to looking up.

## Hooks and offsets

Target module: OptiScaler build `v10.0.0-dev (a1e0e193) (20261127_133104)`. The plugin auto-detects the loaded proxy module by matching 16-byte signatures at the four hook RVAs (`winmm.dll`, `dxgi.dll`, `d3d12.dll`, `d3d11.dll`, `d3d9.dll`, `version.dll`, `wininet.dll`, `dinput8.dll`, then any loaded module via Toolhelp32; override with `FRAMEWARP_MODULE`). If no module matches, it logs an error and returns without hooking anything.

Other-user settings live in `framewarp.ini` next to the plugin (`Sensitivity`, `YSensitivityScale`, `MYaw`, `MPitch`, `Strength`), overridden by `FRAMEWARP_SENSITIVITY`, `FRAMEWARP_YSENSITIVITYSCALE`, `FRAMEWARP_MYAW`, `FRAMEWARP_MPITCH`, `FRAMEWARP_STRENGTH`.

By default (no override), the plugin reads Deadlock's `mouse_sensitivity` and `mouse_sensitivity_y_scale` from Steam userdata `userdata/<id>/1422450/remote/cfg/citadel_hero_settings.lst`. It searches Steam roots from `STEAM_COMPAT_CLIENT_INSTALL_PATH`, `SteamPath`, `HOME/.local/share/Steam`, `ProgramFiles(x86)\Steam`, `ProgramFiles\Steam`, and `HKCU\Software\Valve\Steam\SteamPath`; if multiple userdata folders exist it picks the newest settings file. If nothing is found it falls back to `0.4` / `1.0` and logs that.

| Hook | RVA | Purpose |
|---|---|---|
| `IFGFeature::FilloutReprojectionData` | `0x083d40` | After the original call, fill `FilloutData` camera basis / fallback VFOV, aspect, near, far. |
| `IFGFeature::StartNewFrame` | `0x0836d0` | Original increments `_frameCount` at `this+0x1f8`, returns it; call `InputCollection::startCollectingForFrame(ret)`. |
| `Reproject_Vk::Dispatch` | `0x175c80` | Before the original call, write `Calibration` at `params+0x80` using `PixelAngle` at `params+0x90`; on first call restore game raw input. |

Raw input related RVAs / globals in the same OptiScaler build:

| Item | RVA | Notes |
|---|---|---|
| `RawInputHook::hkRegisterRawInputDevices` | `0x11a270` | Entry patched with an absolute jmp to the pass-through. |
| `RawInputHook` singleton pointer | `0x1b06df0` | Points to the `RawInputHook` object; `+0x98` game window, `+0xa0` registered flag, `+0xa4` flags. |
| `RawInputHook::o_RegisterRawInputDevices` | `0x1b0cfc0` | After `RawInputHook::start()` this holds Detours' trampoline to the real `RegisterRawInputDevices`; used both to restore the game registration and by the pass-through. |
| `GetRawInputBuffer` | `user32.dll` export | MinHook'd; parses `RAWINPUT` array (aligned 8-byte blocks, `header.dwSize`) and sums relative mouse deltas. |

InputCollection helper RVAs used from the plugin:

| Helper | RVA |
|---|---|
| `InputCollection::getInstance` | `0x07a990` |
| mutex lock | `0x4ab920` |
| mutex unlock | `0x4ab930` |

### FilloutData layout (used fields)

```text
+0x04 u32 width
+0x08 u32 height
+0x18 f32 cameraVFov (radians)
+0x1c f32 cameraAspectRatio
+0x20 f32 cameraUp[3]
+0x2c f32 cameraRight[3]
+0x38 f32 cameraForward[3]
+0x44 f32 cameraPrevForward[3]
+0x50 f32 cameraPosition[3]
+0x60 f32 cameraPrevUp[3]
+0x6c f32 cameraPrevRight[3]
+0x78 f32 cameraPrevPosition[3]
+0x84 f32 cameraNear
+0x88 f32 cameraFar
```

### ReprojectionParams layout (used fields)

```text
+0x00 u32 ScreenWidth
+0x04 u32 ScreenHeight
+0x10 u32 DepthWidth
+0x14 u32 DepthHeight
+0x40 f32 TanHalfFovX
+0x44 f32 TanHalfFovY
+0x48 f32 InvTanHalfFovX
+0x4c f32 InvTanHalfFovY
+0x50 f32x4 CameraRight
+0x60 f32x4 CameraUp
+0x70 f32x4 CameraForward
+0x80 f32x4 Calibration { yawFromX, yawFromY, pitchFromX, pitchFromY }
+0x90 f32 PixelAngle
+0x94 f32 YawSign
+0x98 f32 PitchSign
+0x9c u32 LateLatch
+0xa0 i32x2 MouseDelta
+0xa8 i32x2 SimStartMouse
```

### InputCollection layout

```text
+0x000 mutex A
+0x008 mutex B
+0x010 InputDelta simToPresentDeltas[8]  (16 bytes each: x, y, timestampNs)
+0x090 InputDelta inProgressSimToSimDelta
+0x0a0 InputDelta simToSimDeltas[8]
+0x120 u32 cumulativeX
+0x124 u32 cumulativeY
+0x128 i32x2 simStartCumulative[8]
+0x168 u64 lastSimFrameId
+0x170 vector<volatile u64*> liveSinks (begin, end, cap)
```

## Test captures and measurements

Captures were read back from the reprojection output image (`VK_FORMAT_R16G16B16A16_SFLOAT`, 1280x720) via `vkCmdCopyImageToBuffer`.

- Control pair (0 delta): measured row shift 0–1 px, vertical 0 px between consecutive frames.
- Synthetic calibration-bypassed test: +50 mouse counts → ~56 px shift (just used to visualize the shader warp; see first README image).
- Final calibrated live-latch test: +100 mouse counts → ~7–8 px horizontal shift, −100 counts → opposite direction; vertical +100 counts → ~7–8 px upward (world moves up when the mouse moves down, i.e. camera pitches down). Theoretical center shift for 100 counts is `focal * tan(100 * 0.000153589) = 437.6 * 0.01536 ≈ 6.7 px`, matching within measurement noise.

`tests/` scripts are not included; captures were made with a temporary debug build of the plugin that exposed file-triggered synthetic deltas and an extra `vkCmdBlitImage` hook.

## Why not NGX Feature 15 / Latewarp?

Investigated before taking the OptiScaler route:

- `rendersystemvulkan.dll` contains `CNVReflexVulkan::LatewarpPrepare` at `+0x3c6e0`, a thunk at `CRenderContextVulkan_SoftwareCommandLists` vtable slot `0x4d8` (`+0x572a88 + 0x4d8`), and a packet handler at `+0x3ccb0` that fills `Latewarp.*` NGX params and calls NGX `EvaluateFeature`.
- No caller of that vtable slot or of `LatewarpPrepare` exists in the public build (checked all game DLLs; calls through slot `0x4d8` are on other rendering interfaces and test `AL`).
- Even if a fake NGX Feature 15 provider is injected, the game never calls it. Writing a complete warp pass inside a fake `EvaluateFeature(15)` would still require reconstructing the view/matrices and command stream; OptiScaler's existing Vulkan reprojection already does the heavy lifting.

## Known limitations

- Rotation-only mouse warp; no camera translation/parallax or orbit pivot.
- Relies on OptiScaler's HUDfix for HUD stability; UI texture unblending depends on the game's pass layout.
- The warp timing is tied to `IFGFeature::StartNewFrame` (at upscaler evaluate) rather than the game's simulation start marker, because the Vulkan marker path does not feed `InputCollection` in this OptiScaler build. Mouse movement between `StartNewFrame` and present is late-latched; earlier input in the frame is already reflected in the rendered camera.
- Fixed RVAs: only for the OptiScaler build listed above.
