# Borderlands 3 DLSS

**NVIDIA DLSS, DLAA and NVIDIA Reflex for Borderlands 3 (DirectX 11).** By **mirb-404**.

<p align="center">
  <img src="https://img.shields.io/badge/NVIDIA-DLSS-76B900?style=for-the-badge&logo=nvidia&logoColor=white" alt="NVIDIA DLSS" />
  <img src="https://img.shields.io/badge/NVIDIA-DLAA-76B900?style=for-the-badge&logo=nvidia&logoColor=white" alt="NVIDIA DLAA" />
  <img src="https://img.shields.io/badge/NVIDIA-Reflex-76B900?style=for-the-badge&logo=nvidia&logoColor=white" alt="NVIDIA Reflex" />
</p>

<img width="2560" height="1440" alt="BL3Wide_2560x1440-2560x1440-462318f36bee20de4412e111ef72dc62" src="https://github.com/user-attachments/assets/c519e4cd-fbf2-4cb0-8cf1-aef3f717b33c" />

Borderlands 3 only comes with its own anti-aliasing (TAA), which can look soft and smeary in motion.
This mod swaps it for NVIDIA DLSS. You can run the game at a lower resolution and let DLSS bring it
back up to your screen for more FPS, or keep full resolution and use DLAA for the cleanest picture.
NVIDIA Reflex is built in too, so the game reacts faster to your mouse when your graphics card is
working hard. The HUD, menus and effects stay exactly as the game draws them.

## Features

- **DLSS and DLAA** in place of the game's TAA, with presets F, J, K, L and M.
- **Render resolution** from 100% down to 33%, picked in the mod's menu (or keep the game's own
  Resolution Scale; the mod follows it).
- **NVIDIA Reflex** (off / on / on + boost). Off by default; switch it on in the menu. In our tests it
  cut the input delay at DLAA from 38-39 ms to 25-27 ms
  ([full report](docs/REFLEX_REPORT.md)).
- **An in-game menu** on the **Home** key with live FPS, frame time and input delay, so you can compare
  settings on the spot.
- **F10** flips between DLSS and the game's own TAA, to see the difference.
- An optional small status box that stays on screen while you play, and a log with your FPS, video
  memory use and Reflex numbers.

## The in-game menu

<p align="center">
  <img src="docs/images/menu.png" width="800" alt="The mod menu in game, opened with the Home key" /><br />
  <em>Press <b>Home</b> during gameplay to open the menu.</em>
</p>

The top lines show what DLSS is doing right now (render size, output size, mode and FPS), your frame
time and the input delay Reflex measures. Below that are the settings: render resolution, DLSS on/off,
upscaling, preset, NVIDIA Reflex, Reflex sleep (leave it on auto), keep status on, and Save.

| Key | Action |
|---|---|
| Home | Open or close the menu (with "Keep status on", it switches between the menu and the small status box) |
| Up / Down | Select an item |
| Left / Right | Change the setting |
| Enter | Save your settings |
| Esc | Close the menu |
| F10 | DLSS on/off (applies after about a second) |

While the menu is open your keys only steer the menu, not the game. It closes by itself during
loading screens and pause menus, or after a minute without a key press.

Changes apply about a second after your last key press, one at a time, and the menu shows
"Applying..." until they are in. Switching settings too quickly in a row could hang the graphics
card on the test laptop, so the mod spaces them out.

### DLSS and Upscaling: what each switch does

They are two different switches:

- **DLSS** decides who does the anti-aliasing: DLSS (on) or the game's own TAA (off).
- **Upscaling** decides who brings the render resolution up to your screen resolution: DLSS (on) or
  the game (off, "game stretches").

| DLSS | Upscaling | Render resolution | Result |
|---|---|---|---|
| on | on | below 100% | DLSS Super Resolution: renders smaller, DLSS outputs full resolution. Best for frame rate |
| on | any | 100% | **DLAA**: no upscaling, DLSS only cleans and sharpens the full-resolution image. Best image |
| on | off | below 100% | DLSS anti-aliasing at the lower resolution, then the game's own stretch: softer, rarely useful |
| off | any | any | The game's own TAA (as without the mod) |

**Want no upscaling, just a sharper image than the game's TAA?** Set Render resolution to
**100% DLAA**. Turning Upscaling off at a lower resolution does not do that: the image is still
rendered smaller, only stretched by the game instead of DLSS. DLAA costs more GPU time than the
game's TAA (on a laptop RTX 3050 Ti at 2560x1440: about 54 FPS in Borderlands 3, against 60 FPS
at 67%).

## Requirements

- An NVIDIA RTX graphics card with an up-to-date driver.
- `nvngx_dlss.dll` (310.x or newer) in the game folder. It is not included: take it from NVIDIA's
  [DLSS SDK](https://github.com/NVIDIA/DLSS) (`lib/Windows_x86_64/rel/nvngx_dlss.dll`).
- The `nvngx_dlss.dll` is usually located in the `bin` folder of the extracted zip file in DLSS SDK
- The game set to DirectX 11 (DirectX 12 is not supported for this mod, hasn't been tested).
- Anti-Aliasing set to TAA.

## Install

1. Download `BL3DLSS-v0.4.0.zip` from the releases and unpack it.
2. Copy `xinput1_3.dll` and `BL3DLSS.ini` next to `Borderlands3.exe`
   (`<game folder>\OakGame\Binaries\Win64`).
3. Copy `nvngx_dlss.dll` into the same folder (required).
4. In game, set the Graphics API to DirectX 11 and Anti-Aliasing to TAA.
5. In gameplay, press **Home**, pick a render resolution (67% Quality suggested), then **Save**.

Uninstall: delete `xinput1_3.dll`, `BL3DLSS.ini` and the `BL3DLSS` folder.

> Play offline or in private co-op with this mod. Any mod that loads into the game can be a risk online.

## Performance notes

Rough numbers from an RTX 3050 Ti laptop (4 GB) at 1440p in the open world, preset K:

| Mode | FPS |
|---|---|
| Game's TAA, 100% resolution | ~81 |
| DLAA, 100% resolution | ~59 |
| DLSS 75% | ~80 |
| DLSS 67% Quality | ~87-92 |

Presets K, L and M look the best but are the heaviest. Preset F is lighter and a good pick for slower
cards. On cards with 4 GB of video memory, set Texture Streaming to Low: it frees up memory and the
game looks the same. The log (`BL3DLSS\BL3DLSS.log`) writes your FPS and video memory use every 10 seconds.

Reflex helps when the graphics card is the limit (FPS below your cap). Measured in Borderlands 3 on
the laptop above: at DLAA the input delay dropped from 37.9-39.1 ms to 25.1-27.6 ms with Reflex on;
at Quality and Balanced, where the game holds its 60 FPS cap, it made no difference. Boost added
nothing over plain on. Full numbers: [docs/REFLEX_REPORT.md](docs/REFLEX_REPORT.md).

## Troubleshooting

- **Nothing happens, no menu:** the game is on DirectX 12 or Anti-Aliasing isn't set to TAA. Switch to
  DirectX 11 and TAA.
- **Log says "NGX/DLSS not available":** `nvngx_dlss.dll` is missing, or your driver is too old.
- **Menu says "Render resolution control not found":** probably a game update. The mod then just uses
  the game's own Resolution Scale.
- **Game crashes on a 4 GB card:** use preset K or F and set Texture Streaming to Low.
- **Menu says Reflex "(unavailable)":** the driver did not turn low latency mode on. Update the
  driver and check the log for the `Reflex:` lines.
- **Crash at start after updating to 0.4.0:** set `Reflex=0` and `ReflexSleep=0` in `BL3DLSS.ini`.
  That skips every Reflex hook, and the mod works as 0.3.0 did.

## How it works

1. The game loads `xinput1_3.dll` (normally its controller library). The mod passes controller calls
   on to the real one and watches what the game draws.
2. When the game is about to run its anti-aliasing step, the mod recognises it and runs DLSS instead,
   using the same image, depth and motion information the game would have used.
3. For upscaling, the mod tells the game to render at a lower resolution and lets DLSS bring it back to
   your screen resolution.
4. If anything looks unexpected, the mod lets the game's own anti-aliasing run for that frame, so
   the game never breaks.
5. For Reflex, the mod finds where the game starts each frame (where it reads your input) and asks
   the NVIDIA driver to wait there, so input is read as late as possible. It also sends the driver
   the same timing markers a game with built-in Reflex sends.

The code is in `mod/src/dlssmod.cpp`. `testhost/` is a small test program that runs the mod without the
game, and `probe/` is the tool used while making the mod. `testhost/host_reflex.cpp`
(`testhost\build_reflex.bat`) is a small fake game for testing Reflex. You don't need either to play.

## Build

You need Windows, Visual Studio Build Tools (C++), the Windows SDK and NVIDIA's DLSS SDK.

```
set DLSS_SDK=C:\path\to\DLSS        rem the folder with include\nvsdk_ngx.h
mod\build.bat                       rem -> mod\out\xinput1_3.dll, BL3DLSS.ini
```

## License

MIT, see [LICENSE](LICENSE).

## Credits and references

- **mirb-404**: author; research, in-game testing and development.
- [NFS Heat DLSS](https://github.com/mirb-404/nfsheat_dlssmod): the earlier mod this one is based on.
- [NVIDIA DLSS](https://github.com/NVIDIA/DLSS): no NVIDIA files are included; `nvngx_dlss.dll`
  comes from the DLSS SDK.
- [NVIDIA NVAPI](https://github.com/NVIDIA/nvapi) (MIT): Reflex structure layouts and interface IDs.
  NVAPI itself comes with the NVIDIA driver (`nvapi64.dll`).
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu (BSD 2-clause): code hooks for
  Reflex. Its license is in `mod/src/minhook/LICENSE.txt` and in the release zip.
- The dlss-creator skill (mirb-404): the Reflex code, shared with the NFS Heat DLSS mod.
- DejaVu Sans Mono (Bitstream Vera license): the menu font.
