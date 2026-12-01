# Chronicle on PS Vita

A native PS Vita build of Chronicle (Dark Cloud, USA). It needs your own copy of the game: no game data
is included. The port was written by sycorange working with Claude (Anthropic's AI model) and tested on a
PCH-2000 (firmware 3.65, HENkaku Ensō).

## For players

### What you need

- A PS Vita or PS TV with HENkaku/Ensō and about 6 GB free on `ux0:`.
- `libshacccg.suprx` in `ur0:data/` (extract it with ShaRKBR33D). Without it the screen stays black.
- A Dark Cloud (USA, SCUS-97111) disc image.

### Install

1. On a PC, make `data.zip` from your disc. `dcdata` (built with the PC port) reads the disc:
   `dcdata extract "Dark Cloud (USA).iso" data`. The result is over 4 GB, which `dcdata pack` refuses,
   so pack it with `python3 port/vita/pack_data_zip.py data data.zip` (a ZIP64 archive, no compression).
2. Copy `data.zip` to `ux0:data/chronicle/` (VitaShell, SELECT for USB).
3. Copy the `lang` and `glyphs` folders to `ux0:data/chronicle/save/`. A PC build puts both beside
   `darkcloud.exe`; in the source they are `port/lang` plus `tools/font/ChronicleSharp-Bold.ttf` as
   `lang/font.ttf` and `ChronicleSharp-Regular.ttf` as `lang/font_thin.ttf`, and `port/glyphs`. They hold
   the fonts, the translated strings and the button symbols. The VPK cannot carry them (an `app0:` holding
   them fails to launch with C1-2613-2), and the game also looks for them in its save folder.
4. Install `darkcloud.vpk` with VitaShell and start it from the LiveArea.

Launch to the title screen takes about 16 seconds.

### Controls

The buttons are the PS2's. The right stick turns the camera. The top half of the rear touchpad is L2 on
the left (camera behind you) and R2 on the right (first-person view).

### Settings

Each shortcut shows a message on screen and is remembered between sessions.

| Buttons | Setting | Default |
|---|---|---|
| L + R + Left | Shadows | Off |
| L + R + Right | Picture: wide (16:9) or 4:3 | Wide |
| L + R + Up | Performance mode | On |
| L + R + Down | Frame rate: 60 where possible, or always 30 | 60 where possible |
| L + R + Select | Screenshot to `ux0:data/chronicle/shot_N.tga` | |

Performance mode leaves out the depth-of-field blur and heat haze, draws water in one pass, and lets the
resolution follow what the graphics chip manages (70 to 100 % of 848x480). With it off the picture is
always full resolution with every effect, towns run well under 30 frames a second, and graphics memory
runs close to full.

### What to expect

Measured on a PCH-2000 with the defaults: interiors and calm dungeon rooms reach 60 frames a second;
towns and busy dungeon rooms run at 26 to 30. The game keeps its speed when the frame rate drops.
Shadows cost several milliseconds a frame, which is why they start off.

### Saves

Saves are in `ux0:data/chronicle/save/saves/<number>/save.dat`. Each `save.dat` is what the PS2 wrote to
the memory card as `darkcloudN` (slot N is folder N+1), so a memory card save can be copied in.

### Known issues

- With shadows off, a dark patch on the ground beside some buildings appears and disappears as the
  camera moves.
- One model in the opening demo is not found in the data (`d01o03_m`).

## For developers

### Toolchain

- VitaSDK (tested with GCC 15.2.0) and the vdpm packages (`install-all.sh`, which includes SDL3).
- vitaGL built from source, commit `86a0c90` or later. The packaged vitaGL (August 2026) lacks
  `vglSetupRenderTargetScenesNum` and `vglSetFramebufferStoreLoadMode`, which the renderer needs. No
  vitaGL patch is needed. If your vitaShaRK is older than that vitaGL expects, update it as well.

  ```sh
  git clone https://github.com/Rinnegatamante/vitaGL && cd vitaGL
  make -j4 NO_SPLASHSCREEN=1
  ```

### Build (Linux or WSL)

```sh
export VITASDK=/usr/local/vitasdk PATH=$VITASDK/bin:$PATH
DC_VITA_VITAGL=/path/to/vitaGL/libvitaGL.a port/vita/build.sh
```

The result is `port/build/vita/port/darkcloud.vpk`.

### Diagnostics

`ux0:data/chronicle/log.txt` holds the last run's start-up and errors. `args.txt` in the same folder adds
command-line words; `--env NAME=VALUE` sets an environment variable. With `--env DC_VITA_DIAG=1` the log
also gets a timing report every 300 pictures, load timing and hitches, and `memlog.txt` records memory use
every two seconds. Crash dumps (`ux0:data/*.psp2dmp`) can be read with vita-parse-core and the build's ELF.

### How it works

- **Threads.** The game runs on core 0, all GL calls on a worker on core 1 (vitaGL is not thread-safe),
  audio on core 2. A game tick records a display list; the worker draws and presents it.
- **Pacing.** Game ticks start on vertical blanks, 60 a second. A picture is drawn every 1, 2 or 3 ticks
  according to measured headroom (game time, GL time and GPU time), and each is shown a fixed number of
  blanks after its tick. Ticks without a picture skip their drawing work, so the game holds its speed.
- **Resolution.** In performance mode the frame images use 70 to 100 % of their pixels, steered by the
  GPU's measured time for a picture. Each image is read back at the scale it was drawn with.
- **Widescreen.** Images of the frame are 848x480 with the 4:3 frame in the middle; flanks, stretched
  covers, extended clears and anchored HUD follow Kazarov's fill rules.
- **Render targets** keep several scenes in flight (8 for the main images), which avoids a stall of
  about 2 ms each time drawing returns to a target.
- **Shadows** are stencil volumes built on the CPU; the Vita path builds the same prisms with less
  arithmetic.

`gfx_vgl.cpp` still carries some dormant experiment code (GPU profiling marks, draw experiments) that can
go in a follow-up.
