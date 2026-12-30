# NVIDIA Reflex in the Borderlands 3 DLSS mod: test report

Tests on 2026-12-30, mod BL3DLSS 0.4.0 (development builds of that day). All numbers come from the
mod's own log (`BL3DLSS\BL3DLSS.log`, one status line every 10 s) and from the test host in
`testhost\`.

## Summary

- Reflex works in Borderlands 3. When the GPU limits the frame rate (DLAA 100%), it lowers input to
  GPU done latency from **37.9-39.1 ms to 25.1-27.6 ms**, about 12 ms or 31% less, at the same
  frame rate.
- When the game holds its 60 FPS cap with GPU time to spare (Ultra Quality, Quality, Balanced, game
  TAA), Reflex changes nothing: off and on are within 1 ms. There is no render queue to remove.
- On + boost never beat plain on. At DLAA it ran 2-7 FPS lower than on. Use **on**.
- The first full integration hung the GPU (DXGI_ERROR_DEVICE_HUNG). The cause was found and fixed
  (see "Crash history"). The fixed build ran 21 minutes with many mode switches: no hang, no
  fallback.

## Test setup

| Item | Value |
|---|---|
| GPU | NVIDIA GeForce RTX 3050 Ti Laptop GPU, 4 GB (Optimus laptop, Intel UHD primary) |
| Output | 2560x1440, VRR on, game frame rate cap about 60 FPS |
| Game | Borderlands 3, DirectX 11, free roam in gameplay |
| DLSS | Preset K (11), output 2560x1440 |
| Mod settings | `ReflexBasic=0` (full integration), `ReflexSleep=1` (auto), `ReflexMarkers=1`, `ReflexMeasureWhenOff=1` |
| Windows | 11, Auto HDR on for the game (not changed) |

**What "Input to GPU" means.** The driver's own latency report (`NvAPI_D3D_GetLatency`, last 64
frames): time from the simulation start of a frame (where the game reads input) to the end of its
GPU work. It does not include the display scan-out or the mouse. With `ReflexMeasureWhenOff=1` the
mod sends the latency markers with Reflex off too (no low latency mode, no sleep), so off and on are
measured the same way.

**Method.** For each mode, about 30 s or more per Reflex setting, with at least 3 s between menu
changes. Each table row is the range of the 10 s status lines for that setting. Status lines that
contain a loading screen or pause menu (FPS 0-30) are left out.

## Results: full Reflex

### Input to GPU done latency by mode

| DLSS mode (render resolution) | Reflex off | Reflex on | On + boost |
|---|---|---|---|
| DLAA 100% (2560x1440) | 37.9-39.1 ms | **25.1-27.6 ms** | 24.6-29.0 ms |
| Ultra Quality 77% (1972x1109) | 25.5-27.9 ms | 26.0-27.4 ms | not tested |
| Quality 67% (1708x961) | 25.1-27.2 ms (one 33.3 ms spike) | 24.4-27.3 ms | 24.9-29.8 ms |
| Balanced 58% (1485x836) | 23.9-25.8 ms | 23.7-24.6 ms | 23.2-25.6 ms |
| Game TAA, DLSS off (67% scale) | 21.3-22.4 ms | 21.8-21.9 ms | 21.6-22.6 ms |

### Frame rate, GPU time and Reflex sleep

| Mode | Reflex | FPS | GPU per frame | Reflex sleep per frame |
|---|---|---|---|---|
| DLAA 100% | off | 53.9-54.3 | 17.5-18.0 ms | none |
| DLAA 100% | on | 54.7-57.9 | 16.3-18.6 ms | 5.8-7.9 ms |
| DLAA 100% | on + boost | 49.8-53.1 | 16.1-19.3 ms | 6.2-9.9 ms |
| Ultra Quality 77% | off | 56.8-60.0 | 11.2-14.4 ms | none |
| Ultra Quality 77% | on | 58.1-60.0 | 11.9-15.7 ms | 0.0-2.2 ms |
| Quality 67% | off | 58.6-60.1 | 10.8-16.8 ms | none |
| Quality 67% | on | 59.2-60.1 | 11.5-13.9 ms | 0.0-0.5 ms |
| Quality 67% | on + boost | 57.6-60.0 | 11.6-15.5 ms | 0.1-0.8 ms |
| Balanced 58% | off | 59.4-60.0 | 10.2-11.7 ms | none |
| Balanced 58% | on | 59.1-60.0 | 10.4-11.9 ms | 0.0-0.2 ms |
| Balanced 58% | on + boost | 58.2-59.9 | 9.9-13.0 ms | 0.1-0.2 ms |
| Game TAA (DLSS off) | off | 58.5-59.9 | 8.3-8.8 ms | none |
| Game TAA (DLSS off) | on | 59.7-59.9 | 8.5-8.9 ms | 0.0 ms |
| Game TAA (DLSS off) | on + boost | 59.6-60.0 | 8.4-9.2 ms | 0.1 ms |

### Reading the results

- **Reflex helps only when the GPU is the limit.** At DLAA the GPU needs 17-19 ms per frame, more
  than the 16.7 ms of 60 FPS. Without Reflex the CPU runs ahead and frames wait in the queue; with
  Reflex the driver holds the CPU 6-10 ms per frame so the game reads input later, close to when the
  GPU is ready. The latency drops by about the length of that queue.
- **At the 60 FPS cap there is nothing to remove.** In Ultra Quality, Quality, Balanced and game TAA
  the GPU is busy 8-14 ms of each 16.7 ms frame. The Reflex sleep is 0-2 ms and latency is the same
  with or without it.
- **Lower GPU time gives lower latency in every mode.** Latency follows GPU time per frame: game TAA
  (about 9 ms) 22 ms, Balanced (about 11 ms) 24 ms, Quality (about 12 ms) 25 ms, Ultra Quality (about
  13 ms) 26 ms. Reflex cannot go below what one frame takes.
- **Boost:** keeps GPU clocks at maximum. It gave no lower latency than on in any mode. At DLAA the
  frame rate was 2-7 FPS lower than with on. On a laptop this may be power or heat limits; the log
  cannot confirm that.
- **Sleep site:** the auto setting compares sleeping on the game thread with sleeping after Present.
  In this game it mostly chose after Present, because the input-read frame start (PeekMessageW) was
  not steady enough to keep. The gains above come mostly from the after-Present sleep.

## Results: basic Reflex

`ReflexBasic=1` (the default): only the driver's low latency mode and one `NvAPI_D3D_Sleep` per frame
after Present. No markers, so no latency number; the Reflex sleep per frame shows that it works.

| Mode | Reflex | FPS | Reflex sleep per frame |
|---|---|---|---|
| Quality 67% | off | 59.9 | none |
| Quality 67% | on | 58.0-59.7 | 0.63 ms |
| Quality 67% | on + boost | 57.1-59.7 | 0.05-0.23 ms |
| DLAA 100% | on + boost | 49.0 | 2.58 ms |
| Ultra Quality 77% | on + boost | 56.3 | 2.92 ms |

The basic mode ran 4+ minutes with mode switches and no hang. Its sleep is shorter than the full
integration's (2.6-2.9 ms against 6-10 ms at DLAA): without markers the driver paces less tightly.

## Test host

`testhost\host_reflex.cpp` loads the mod (`xinput1_3.dll`) in a small GPU-bound D3D11 program named
`Borderlands3.exe`, reading input with PeekMessageW like the game. Input to GPU done latency:

| Build | Sleep on the game thread | Sleep after Present |
|---|---|---|
| First port (before the fixes) | 49.0-50.8 ms | 85.7-123.7 ms |
| Final build | 45.9-46.5 ms | 76.0-112.4 ms |
| No Reflex (skill reference, NFS Heat host) | 182 ms | |

The watchdog was tested with the command `reflexteststuck` (render frames get no
RENDERSUBMIT_START): the mod switched to basic Reflex 7.7 s later, without a hang.

## Crash history and fixes

All crashes were `DXGI_ERROR_DEVICE_HUNG` (0x887A0006), Windows System log `nvlddmkm` event 153.
The mod's GPU breadcrumbs (event queries per stage, `GPU LOST` block in the log) showed every time
that the GPU stopped in the game's own work of the next frame, never in the DLSS pass.

| # | Situation | Finding | Fix |
|---|---|---|---|
| 1 | Home pressed with Reflex on | Hang 104 s after start | Reflex off by default and inert when off |
| 2 | Menu open, Reflex switched | The mod's own thread called `GetSleepStatus` / `GetLatency` while the render thread used the device | NVAPI only on the render thread (after Present) and the game thread; other threads read a copy |
| 3 | Upscaling off/on/off within 1.6 s | Render targets rebuilt twice in a row | 1.5 s cool-down between switches |
| 4 | Reflex on/off within 0.5 s | Hang 2.6 s later | Cool-down extended to the Reflex items |
| 5 | Render scale 100 -> 77 -> 67% within 2 s, Reflex on + boost | Three rebuilds within 2 s | Staged switches: applied 1 s after the last key press, 3 s apart, render-target changes as one, Reflex held off from 1 s before to 3 s after |
| 6 | Gameplay, no switch, Reflex on + boost | Latency report empty, render frame id stuck at 3093 for 100 s while simulation ids ran on | Basic Reflex made the default; root cause found (below) |

**Root cause of #6.** The mod stored the thread that presents frames once, at the first Present.
Borderlands 3 (Unreal Engine 4) presents from another thread after loading (log:
`frames now presented from thread 38720 (was 40260)` at 71.8 s). From then on the render-start code
returned on its first line every frame and its "frame valid" flag was never cleared, so
RENDERSUBMIT_END, PRESENT_START and PRESENT_END went to the driver for the same old frame id, frame
after frame, and RENDERSUBMIT_START never. With low latency mode on, the driver paced the game on
those broken markers.

**Fix (full integration, `ReflexBasic=0`).**

- The present thread is checked every frame and followed when it changes.
- "Frame valid" is cleared after PRESENT_END: every frame needs its own RENDERSUBMIT_START.
- Marker guard: per marker type, a frame id must be higher than the last one sent; repeats are
  dropped and counted.
- Watchdog: no complete frame in the driver's report for 3 s (10 s grace after switching on), or
  repeated ids, switches the session to basic Reflex and logs why.

The fixed build: 21 minutes, all modes, many switches, report complete in every status line, no hang,
no fallback.

## NVIDIA Reflex and this mod

The mod uses the driver's real Reflex functions through NVAPI, the same ones the Reflex SDK uses:
`NvAPI_D3D_SetSleepMode` (low latency, boost, markers optimization), `NvAPI_D3D_Sleep`,
`NvAPI_D3D_SetLatencyMarker` (simulation start/end, render submit start/end, present start/end,
input sample) and `NvAPI_D3D_GetLatency`. The difference from a game with built-in Reflex is where
the markers come from: the mod finds them from outside (input reads, D3D calls, Present) instead of
the game's own engine code. It is not certified by NVIDIA, and tools that rely on the game's own
Reflex support may not show it.

## Recommendations

- Reflex **on** for DLAA, or for any setting where the frame rate drops below the cap.
- Boost brings no benefit on this laptop.
- At the 60 FPS cap Reflex is harmless but changes nothing. A higher cap or no cap would show more
  gain in every mode, because the GPU would then be the limit more often.
- Keep `ReflexBasic=0` (full) only on builds with the present-thread fix; `ReflexBasic=1` remains the
  safe fallback.

## Not covered

- No end-to-end (click to photon) measurement: no LDAT or high-speed camera. The numbers are the
  driver's input-to-GPU-done time only.
- Performance 50% and Ultra Performance were not measured.
- Only one GPU (laptop RTX 3050 Ti) and one driver.
- Frame-time consistency (1% lows) was not logged.
