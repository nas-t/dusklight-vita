# Dusklight for the PS Vita

A port of Dusklight (upstream state: `cc279a3`) to the PS Vita with a GX renderer of its own on top of
[vitaGL2](https://github.com/nas-t/vitaGL2). It renders in 960x544 and reaches 25 to 30 pictures per second in most places.
Where the GPU has time left, it adds ambient occlusion and finer shadows. With `effects=0` it instead shows 60 pictures per
second where the Vita is fast enough, mostly in small rooms and caves: the game still calculates 30 steps per second, and
Dusklight's own interpolation adds a picture between them.

No game data is included. The game needs a disc image of your own.

## What is here

| Path | Content |
| --- | --- |
| `src/` | Renderer, threads, input, sound, disc access, log |
| `build.py`, `package.py`, `sources.py` | Build without CMake, packs the VPK |
| `vsc.bin` | The shaders seen so far, translated with [vita-shaderc](https://github.com/nas-t/vita-shaderc) |
| `hot.txt` | Functions that are laid out next to each other in the program |
| `patches/aurora.patch` | Changes to the submodule `extern/aurora`, has to be applied before building |
| `patches/vitaGL2.patch` | How the copy of vitaGL2 used here differs from its commit `c93c1ad` (timing, log, render targets) |

Changes to the game itself are inside `#ifdef __vita__`.

## Building

1. `git submodule update --init extern/aurora extern/borealis`
2. `git -C extern/aurora apply ../../platforms/vita/patches/aurora.patch`
3. Put vitaGL2 with `patches/vitaGL2.patch` next to this checkout as `vitaGL2` (or name it in `DUSK_VITA_VITAGL`).
4. Unpack the dependencies into `../deps` (or `DUSK_VITA_DEPS`), as folders with these names: `abseil` 20240722.0, `cxxopts` 3.3.1,
   `fmt` 12.1.0, `imgui` 1.91.9b-docking, `json` (nlohmann), `miniz` 3.0.2, `picosha2` 1.0.1, `rmlui` f00a0fe, `sdl3` 3.4.10,
   `xxhash` 0.8.3.
5. Set `VITASDK` and run `python platforms/vita/build.py`. The VPK ends up in `../build` (or `DUSK_VITA_BUILD`).

`DUSK_VITA_PGO=generate` builds a version that counts on the Vita which code runs. The compiler uses the counts from `../counts`
(`DUSK_VITA_COUNTS`) in later builds. They are not part of the repository, and without them the game is slower.

The steps built without errors on a fresh clone (2026-12-28, with dependencies that were already there).

## Running

Settings are read from `ux0:data/dusklight/args.txt`, one per line, for example `iso=...` with the path of the disc image or
`log=1`. `fps=30` never shows more than 30 pictures per second, `fps=60` always tries. `effects=1`
(default) shows ambient occlusion and finer shadows where the GPU has enough time left, `effects=2` always. `effects=0` never
does, and goes up to 60 pictures per second instead. The log is `ux0:data/dusklight/log.txt`. A shader that is missing in `vsc.bin` is compiled on the Vita, for which
`libshacccg.suprx` has to be installed. It is not included either.

## Saved games

They are in `ux0:data/dusklight/<region>/Card A` as `.gci` files, the format that Dolphin and Dusklight on a PC use. The region is
`USA`, `EUR` or `JAP`.

- **From other ports for the Vita:** as long as there is no save here, the game takes over the latest one of DuskOnVita
  (`ux0:data/twilight-vita`) or of a port that uses Dusklight's own folder, such as tp-vita (`ux0:data/TwilitRealm/Dusklight`).
  Their files are not changed.
- **From elsewhere:** put the `.gci` file into `ux0:data/dusklight/import`. It is taken over at the next start, even if there is a
  save already, which is then kept in `ux0:data/dusklight/backup`.

The save has to be from the same version of the game (USA, Europe or Japan) as the disc image.
