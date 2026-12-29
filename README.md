# Borderlands 3 DLSS

NVIDIA DLSS Super Resolution and DLAA for Borderlands 3 (Unreal Engine 4, DirectX 11). The mod replaces
the game's TAA pass: DLSS gets the game's own colour, depth, motion vectors and jitter, and everything
after it (post-processing, HUD, menus) stays the game's own.

## Features

- DLSS upscaling and DLAA
- Presets F, J, K, L, M
- Render resolution 100/77/67/58/50/33%, or the game's own Resolution Scale
- Home menu with live FPS; F10 to compare against the game's own TAA
- Optional status panel that stays on screen while you play
- Changes made in the game's own Resolution Scale menu are respected
- A log with FPS and VRAM use

## Requirements

- An NVIDIA RTX GPU with a current driver.
- `nvngx_dlss.dll` (310.x or newer) in the game folder. It is not included: take it from NVIDIA's
  [DLSS SDK](https://github.com/NVIDIA/DLSS) (`lib/Windows_x86_64/rel/nvngx_dlss.dll`).
- The game on DirectX 11 (DirectX 12 is not supported).
- Anti-Aliasing set to TAA.

## Install

1. Download `BL3DLSS-v0.3.0.zip` from the releases and unpack it.
2. Copy `xinput1_3.dll` and `BL3DLSS.ini` next to `Borderlands3.exe`
   (`<game folder>\OakGame\Binaries\Win64`).
3. Copy `nvngx_dlss.dll` into the same folder (required).
4. In game, set the Graphics API to DirectX 11 and Anti-Aliasing to TAA.
5. In gameplay, press **Home**, pick a render resolution (67% Quality suggested), then **Save**.

Uninstall: delete `xinput1_3.dll`, `BL3DLSS.ini` and the `BL3DLSS` folder.

> Use the mod offline or in private co-op. Injected DLLs are always a risk in online play.

## Controls

| Key | Action |
|---|---|
| Home | Open the menu (with Keep status on: switch between the menu and the status panel) |
| Up / Down | Select an item |
| Left / Right | Change it |
| Enter | Save to `BL3DLSS.ini` |
| Esc | Close the menu |
| F10 | DLSS on/off (game TAA), at most once every 1.5 s |

While the menu is open, its keys do not reach the game. It closes by itself when it is not on screen
(loading, pause menus) or after 60 seconds without input.

## Performance notes

Measured on an RTX 3050 Ti Laptop (4 GB) at 2560x1440 output, open world, preset K:

| Mode | FPS |
|---|---|
| Game TAA, native | ~81 |
| DLAA, native | ~59 |
| DLSS 75% | ~80 |
| DLSS 67% Quality | ~87-92 |

Presets K, L and M (transformer models) look best but cost the most; preset F (CNN) is faster on slower
GPUs. On 4 GB cards keep VRAM in check: Texture Streaming Low frees about 400 MB with no visible loss.
The log (`BL3DLSS\BL3DLSS.log`) shows FPS and VRAM every 10 seconds.

## Troubleshooting

- **No menu, log shows 0 TAA frames/s:** the game is on DirectX 12 or Anti-Aliasing is not TAA. Switch to DirectX 11 and TAA.
- **Log says "NGX/DLSS not available":** `nvngx_dlss.dll` is missing or the driver is too old.
- **Menu says "Render resolution control not found":** a game update moved it; the mod then uses the
  game's own Resolution Scale.
- **Game crashes with a GPU hang on a 4 GB card:** use preset K or F and Texture Streaming Low.

## How it works

1. `xinput1_3.dll` is a proxy: it forwards the real XInput exports and hooks D3D11 (context vtable).
2. The TAA pass is found by its shader bytecode hash (and, for the TAAU compute variants, by its
   bindings: depth, colour, velocity, and an output larger than its input).
3. Jitter and the previous-frame matrices come from the game's View uniform buffer as it is written.
4. A small compute pass turns the game's velocity into DLSS motion vectors; DLSS runs; the result goes
   into the TAA output, so the rest of the frame is untouched.
5. Upscaling turns on the engine's own TAA upsampling and sets the render scale through the game's
   console variables, found in `Borderlands3.exe`.
6. The menu is drawn by a pixel shader into the back buffer.

Details in `mod/src/dlssmod.cpp`. `testhost/` runs the mod against the game's TAA shaders without the
game. `probe/` is the developer tool used to find the TAA pass; it is not needed to play.

## Build

Needs Windows, MSVC x64 (Visual Studio Build Tools), the Windows SDK (`fxc`) and NVIDIA's DLSS SDK.

```
set DLSS_SDK=C:\path\to\DLSS        rem the folder with include\nvsdk_ngx.h
mod\build.bat                       rem -> mod\out\xinput1_3.dll, BL3DLSS.ini
```

## License

MIT, see [LICENSE](LICENSE).

## Credits and references

- **mirb-404**: author; research, in-game testing and development, built together with Claude Code.
- [NFS Heat DLSS](https://github.com/mirb-404/nfsheat_dlssmod): the earlier mod this one is based on.
- [NVIDIA DLSS / NGX](https://github.com/NVIDIA/DLSS): no NVIDIA binaries are included; the NGX core
  comes from the driver and `nvngx_dlss.dll` from the DLSS SDK.
- GRB-DLSS 1.1 by Umair Bin Mohammad (MIT), the Ghost Recon Breakpoint DLSS mod: the TAA-replacement
  approach and the menu font atlas (`mod/src/font.h`).
- DejaVu Sans Mono (Bitstream Vera license): glyphs of the menu font.
