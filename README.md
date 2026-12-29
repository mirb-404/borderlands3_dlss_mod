# Borderlands 3 DLSS

Adds NVIDIA DLSS and DLAA to Borderlands 3. The mod swaps out the game's own anti-aliasing (TAA) for
DLSS, so you get a sharper, cleaner image and can lower the render resolution for more FPS. Everything
else, like the HUD, menus and effects, looks the same as before.

## Features

- DLSS upscaling and DLAA (DLSS at full resolution, for the best image)
- DLSS presets F, J, K, L and M
- Render resolution from 100% down to 33%, or keep using the game's own Resolution Scale
- In-game menu on the Home key, with an FPS counter
- F10 to flip between DLSS and the game's own TAA and compare
- Optional small status box that stays on screen while you play
- If you change Resolution Scale in the game's settings, the mod goes along with it
- A log file with your FPS and video memory use

<img width="2560" height="1440" alt="BL3Wide_2560x1440-2560x1440-462318f36bee20de4412e111ef72dc62" src="https://github.com/user-attachments/assets/c519e4cd-fbf2-4cb0-8cf1-aef3f717b33c" />

## Requirements

- An NVIDIA RTX graphics card with an up-to-date driver.
- `nvngx_dlss.dll` (310.x or newer) in the game folder. It is not included: take it from NVIDIA's
  [DLSS SDK](https://github.com/NVIDIA/DLSS) (`lib/Windows_x86_64/rel/nvngx_dlss.dll`).
- The `nvngx_dlss.dll` is usually located in the `bin` folder of the extracted zip file in DLSS SDK
- The game set to DirectX 11 (DirectX 12 is not supported for this mod, hasn't been tested).
- Anti-Aliasing set to TAA.

## Install

1. Download `BL3DLSS-v0.3.0.zip` from the releases and unpack it.
2. Copy `xinput1_3.dll` and `BL3DLSS.ini` next to `Borderlands3.exe`
   (`<game folder>\OakGame\Binaries\Win64`).
3. Copy `nvngx_dlss.dll` into the same folder (required).
4. In game, set the Graphics API to DirectX 11 and Anti-Aliasing to TAA.
5. In gameplay, press **Home**, pick a render resolution (67% Quality suggested), then **Save**.

Uninstall: delete `xinput1_3.dll`, `BL3DLSS.ini` and the `BL3DLSS` folder.

> Play offline or in private co-op with this mod. Any mod that loads into the game can be a risk online.

## Controls

| Key | Action |
|---|---|
| Home | Open or close the menu (with "Keep status on", it switches between the menu and the small status box) |
| Up / Down | Select an item |
| Left / Right | Change the setting |
| Enter | Save your settings |
| Esc | Close the menu |
| F10 | DLSS on/off (wait a second or two between presses) |

While the menu is open, your keys only control the menu, not the game. It closes by itself during
loading screens and pause menus, or if you leave it alone for a minute.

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

## Troubleshooting

- **Nothing happens, no menu:** the game is on DirectX 12 or Anti-Aliasing isn't set to TAA. Switch to
  DirectX 11 and TAA.
- **Log says "NGX/DLSS not available":** `nvngx_dlss.dll` is missing, or your driver is too old.
- **Menu says "Render resolution control not found":** probably a game update. The mod then just uses
  the game's own Resolution Scale.
- **Game crashes on a 4 GB card:** use preset K or F and set Texture Streaming to Low.

## How it works

1. The game loads `xinput1_3.dll` (normally its controller library). The mod passes controller calls
   on to the real one and watches what the game draws.
2. When the game is about to run its anti-aliasing step, the mod recognises it and runs DLSS instead,
   using the same image, depth and motion information the game would have used.
3. For upscaling, the mod tells the game to render at a lower resolution and lets DLSS bring it back to
   your screen resolution.
4. If anything looks unexpected, the mod lets the game's own anti-aliasing run for that frame, so
   the game never breaks.

The code is in `mod/src/dlssmod.cpp`. `testhost/` is a small test program that runs the mod without the
game, and `probe/` is the tool used while making the mod. You don't need either to play.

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
- DejaVu Sans Mono (Bitstream Vera license): the menu font.
