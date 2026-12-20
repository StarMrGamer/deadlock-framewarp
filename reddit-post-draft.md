<!--
Reddit post draft — save for later editing.
Recommended order:
  1) r/linux_gaming (most receptive to technical/AMD/Linux work)
  2) r/SteamDeck / r/SteamPlay if relevant
  3) r/Amd or r/radeon
  4) Deadlock Discord modding/tech channel — ask mods before posting
  5) r/DeadlockTheGame — CHECK SUBREDDIT RULES / ask mods first (mod/anti-cheat topics can be sensitive)
Do not spam the same post everywhere at once. Attach assets/warp-test-calibrated.png
(or a real screen recording with Strength=0 vs Strength=1) and link the GitHub release.
Keep the offline/sandbox warning prominent.
-->

# Title options

1. Late-latched mouse Frame Warp for Deadlock on Linux/AMD Vulkan (free/open-source, offline testing only)
2. Frame Warp for Deadlock on AMD/Linux via OptiScaler — ~1 frame less mouse-look latency (needs testers)
3. I fixed OptiScaler's Vulkan reprojection path to get late-latched mouse prediction working in Deadlock (RDNA3, Vulkan)

# Body

Hey all — I’ve been working on a **late-latched mouse Frame Warp for Deadlock on Vulkan/AMD**. It’s open source, and I’m looking for testers (especially on other GPUs/platforms).

**Repo / release:** https://github.com/StarMrGamer/deadlock-framewarp (v0.3.0)

## What it actually is

- It uses OptiScaler’s existing Vulkan **Reprojection** compute pass around `vkQueuePresentKHR`.
- When the finished frame is presented, a compute shader rotates it using mouse input accumulated since the upscaler pass, so some mouse-look input that would normally appear next frame shows up in the current frame.
- **Rotation-only, mouse-look only.** This is not “real” Reflex 2 and not NGX Feature 15 / Latewarp. No camera translation/parallax, no physics/server latency, no fake frames, no FPS increase.
- Roughly **up to ~1 frame of mouse-look latency reduction**: at 2560×1440 I measured ~135 fps / 7.4 ms per frame (~5.6 ms GPU work), so the realistic gain is roughly a few ms.

## Why it needed a plugin

OptiScaler’s Vulkan Reprojection path had a few blockers for Deadlock:

1. No camera basis on the upscaler-input path → `XMMatrixRotationAxis` assertion.
2. `InputCollection::startCollectingForFrame` is never called on Vulkan → mouse delta accumulates forever.
3. Mouse calibration stayed at 1 pixel-angle/count instead of Deadlock’s sensitivity/m_yaw values.
4. OptiScaler’s `RawInputHook` steals raw input and only forwards `GetRawInputData`; Deadlock uses SDL3, which drains input with `GetRawInputBuffer`, so the in-game mouse/camera stopped working. The plugin restores the game’s raw input registration and feeds `InputCollection` from `GetRawInputBuffer`.

The ASI plugin fixes all four at runtime, with Deadlock-specific offsets for the OptiScaler build `v10.0.0-dev (a1e0e193) (20261127_133104)`.

## Tested / untested

**Tested:** RX 7800 XT (RDNA3/RADV), CachyOS, Proton-CachyOS, 2560×1440, `-vulkan`, OptiScaler `v10.0.0-dev (a1e0e193) (20261127_133104)`.

**Untested — need testers:**
- Windows + Vulkan (AMD / NVIDIA / Intel)
- NVIDIA Linux/Windows + Vulkan (use `VulkanUpscaler=ffx` + `FGInput=upscaler` + `FGOutput=Reprojection`; native DLSS bypassing OptiScaler probably won’t feed Reprojection)
- Steam Deck / RDNA2
- Other resolutions, sensitivities, focus/alt-tab behavior, HUD behavior
- Other OptiScaler builds: the plugin validates build signatures and **refuses to hook safely** if the build differs. If you want your build supported, send the OptiScaler version string and proxy DLL name/size/SHA256 (no need to upload game DLLs).

## Requirements / install

- Deadlock running with **`-vulkan`** (DX11/DX12 renderer is not supported)
- The plugin auto-detects your in-game `mouse_sensitivity` from Steam userdata; no manual sensitivity config needed unless detection fails
- OptiScaler configured as in `config/OptiScaler.framewarp.ini` (`LoadAsiPlugins=true`, `VulkanUpscaler=ffx`, `FGInput=upscaler`, `FGOutput=Reprojection`, HUDfix options, `Source=mouse`, `ThirdPersonDetection=false`)
- Copy `framewarp.asi` from the release into `.../game/bin/win64/OptiScaler/plugins/`
- Optional `framewarp.ini` next to it if your in-game sensitivity isn’t 0.4 (`Sensitivity`, `MYaw`, `MPitch`, `Strength`)
- I also kept your usual `low_latency_layer` / Anti-Lag setup separate; this is an additional pass.

## Important warning

**Offline / sandbox testing only — do not use this in online matchmaking.** It’s a native DLL/ASI hook into the game process; use `-insecure` or offline/local bot matches, and understand the anti-cheat/ToS risk. It does not contain game or OptiScaler binaries and is not intended as a cheat — it only reprojects the finished frame with late mouse input.

## If you test it

Please report back (or open a GitHub issue using the tester template):
- OS, GPU/driver, Proton/Wine or Windows version
- Resolution + in-game sensitivity + Strength setting
- OptiScaler version string + proxy DLL name
- `framewarp.log` and relevant `OptiScaler.log` lines
- Whether the mouse/camera works normally, whether the warp is visible, and whether it feels too fast / too weak / jittery

`TESTING.md` in the repo has the full checklist and log locations:
https://github.com/StarMrGamer/deadlock-framewarp/blob/main/TESTING.md

Thanks — especially interested in Windows/NVIDIA/Steam Deck reports, and in whether the Strength A/B test (0 vs 1) feels neutral for normal sensitivity.
