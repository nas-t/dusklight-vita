# Dusklight for the PS Vita

A port of Dusklight (upstream state: `cc279a3`) to the PS Vita with a GX renderer of its own on top of
[vitaGL2](https://github.com/nas-t/vitaGL2). It renders in 960x544 with two samples for each pixel, without upscaling, and reaches 30 pictures per second in most places; big fights can fall to 22.
Where the GPU has time left, it adds ambient occlusion and finer shadows. On request it instead shows 60 pictures per second where the Vita is fast enough, mostly in small rooms and caves: the game still calculates 30 steps per second, and
Dusklight's own interpolation adds a picture between them.

No game data is included. The game needs a disc image of your own.

## What is here

| Path | Content |
| --- | --- |
| `src/` | Renderer, threads, input, sound, disc access, log, button symbols, mods |
| `build.py`, `package.py`, `sources.py` | Build without CMake, packs the VPK |
| `make_mod.py`, `mods.py`, `sdk/` | Builds mods with program code, connects them with the game |
| `vsc.bin` | The shaders seen so far, translated with [vita-shaderc](https://github.com/nas-t/vita-shaderc) |
| `hot.txt` | Functions that are laid out next to each other in the program |
| `patches/aurora.patch` | Changes to the submodule `extern/aurora`, has to be applied before building |

Changes to the game itself are inside `#ifdef __vita__`.

## Speed

Everything is drawn in 960x544, without upscaling. What makes the game faster gives the same result as the original code:

- Many calculations of the game have a shorter way to the same numbers. A large part of them comes from
  [DuskOnVita](https://github.com/NathanKneT/DuskOnVita) by Nathan Rihet and contributors, under the MIT license
  (`include/helpers/duskonvita/LICENSE`). `fast=0` in `args.txt` turns them off, and `fast=2` calculates both ways and writes to
  the log how often they differ.
- The GPU copies grass and flowers itself, and the rooms of the small map are kept as a picture.
- Most materials have constants that are 0 or 1. For them there are shorter shaders in `vsc.bin`. One that is missing is
  compiled in the background, and the ordinary shader stays in use until then. `vsc_missing.bin` collects the sources of missing ones.

## Building

1. `git submodule update --init extern/aurora extern/borealis`
2. `git -C extern/aurora apply ../../platforms/vita/patches/aurora.patch`
3. Put [vitaGL2](https://github.com/nas-t/vitaGL2), commit `8f9c84f` or newer, next to this checkout as `vitaGL2` (or name it in
   `DUSK_VITA_VITAGL`). It is used without changes.
4. Unpack the dependencies into `../deps` (or `DUSK_VITA_DEPS`), as folders with these names: `abseil` 20240722.0, `bcdec` 80859ed, `cxxopts` 3.3.1,
   `fmt` 12.1.0, `imgui` 1.91.9b-docking, `json` (nlohmann), `miniz` 3.0.2, `modern-movement` ee9536b, `picosha2` 1.0.1, `rmlui` f00a0fe, `sdl3` 3.4.10,
   `xxhash` 0.8.3.
5. Build [vita-shaderc](https://github.com/nas-t/vita-shaderc), commit `744725d` or newer, for the Vita with its `vita/build.py` and
   name its folder in `DUSK_VITA_SHADERC`.
6. Set `VITASDK` and run `python platforms/vita/build.py`. The VPK ends up in `../build` (or `DUSK_VITA_BUILD`).

`DUSK_VITA_PGO=generate` builds a version that counts on the Vita which code runs. The compiler uses the counts from `../counts`
(`DUSK_VITA_COUNTS`) in later builds. They are not part of the repository, and without them the game is slower.

Rules for changes are in [AGENTS.md](../../AGENTS.md).

The steps built without errors on a fresh clone (2026-12-31, with dependencies that were already there).

## Settings

The options of the game have a second page "PS Vita". L and R go around the collection, the options and this page:

| Setting | Values |
| --- | --- |
| Right Stick | Original (default, as on the GameCube), Free Camera (moves the camera around Link, see below) |
| Extra Effects | Off, Auto (default: where the GPU has enough time left), On |
| Frame Rate | 30 fps (default), 60 fps (always tries), Auto (60 where the Vita is fast enough, only without extra effects) |
| Bloom | Off, Classic (default, as on the GameCube), Soft (looks better, takes about four times as long) |
| Shadows | Auto (default: fine together with the extra effects), Normal, Fine |
| Multisampling | Off, 2x (default), 4x: smooth edges, takes time of the GPU, see below |
| Show fps | Off (default), On: the pictures per second in the upper left corner |

With "Free Camera" the right stick turns the camera around Link in every direction, and it stays there until L brings it back
behind him. SELECT changes to the view through his eyes and back; there and while aiming the right stick looks around as well.

"Multisampling" smooths the edges of everything that is made of triangles, not those inside of a texture, such as leaves. In the places
measured, 2x takes the GPU about 2 ms more for each picture and 4x 4 to 8 ms, with 30 pictures per second in all of them while standing. In water and
in big fights 4x falls to 22 to 25. With "Extra Effects" on Auto, these come less often then.

The settings apply at once and are kept in `ux0:data/dusklight/settings.txt` after the question at the end is answered with yes.

Z of the GameCube (Midna) is a short tap on the middle third of the rear touchpad, or a touch on the
upper right corner of the screen. Fingers that rest or slide on the rear touchpad do nothing.

The game shows the buttons of the Vita in place of those of the GameCube. `make_buttons.py` draws them into `src/buttons.bin`.

With a European disc the game takes the language of the Vita: English, German, French, Spanish or Italian, otherwise English. The
American and the Japanese disc contain only one language. `language=0` to `4` in `args.txt` (in this order) chooses another one.

For tests there is also `ux0:data/dusklight/args.txt`, which comes before the page. It has one setting per line, for example
`iso=...` with the path of the disc image or `log=1`. `bloom` is 0 to 2, `shadows` 0 (auto) to 2 (fine). `showfps` is 0 or 1. `samples` is 0, 2 or 4. `stick=1` is the free camera. `fps=30` never shows more than 30 pictures per second, `fps=60` always tries. `effects=1`
(default) shows ambient occlusion and finer shadows where the GPU has enough time left, `effects=2` always. `effects=0` never
does, and `fps=0` then goes up to 60 pictures per second where possible. The log is `ux0:data/dusklight/log.txt`. A shader that is missing in `vsc.bin` is compiled on the Vita by
[vita-shaderc](https://github.com/nas-t/vita-shaderc), which is linked into the game. That takes about a quarter of a second for most shaders and is done once.
`libshacccg.suprx` is not needed and never loaded.
`vsc=2` ignores `vsc.bin` and what was compiled before, for tests.

## Mods

The port reads the mods of Dusklight: put the `.dusk` file into `ux0:data/dusklight/mods` and start the game. Installed mods are listed below
the settings on the page "PS Vita" and can be turned on and off there. A mod that changes files of the game shows its effect when the
game loads them the next time. The page has room for 32 mods.

[Modern Movement](https://github.com/delps1001/dusklight-modern-movement) comes with the port and is on at first: Link and the wolf start,
stop and turn faster, rolls are shorter, and holding the button after a roll makes Link sprint. Turned off on the page "PS Vita", Link moves
as in the original. A copy in `ux0:data/dusklight/mods` is used instead of the one that comes with the port.

What works:

- `overlay/`: files in place of those on the disc, also single ones inside of an archive
- `textures/`: pictures in place of textures, with the names Dolphin gives them. PNG, and DDS with BC1, BC3, BC7 or RGBA8. The GPU
  of the Vita does not know BC7, so it is unpacked and needs more memory. With ASTC the original texture stays. Pictures with
  more than 1024 pixels on a side are made smaller.
- `lib/vita-armv7/mod.so`: program code built for the Vita, see below. The program code for a PC in a mod is ignored.

These mods made of files were tried on the Vita. They are works of other people and do not come with the port: download them from their pages.

- Languages, for the American disc: [Перевод на русский язык](https://twilitrealm.dev/mods/com.zelda64rus.tpru/) by Avatarus,
  [Hungarian Translation](https://twilitrealm.dev/mods/com.magyarzeldak.hu.tp/) by Mario_D,
  [Bahasa Indonesia](https://twilitrealm.dev/mods/com.bulankabur.bahasa_indonesia/) by Bulan Kabur
- Swords and shields: [Fighter's Sword](https://twilitrealm.dev/mods/local.brian.twilight_princess.fighter_s_sword_and_sheath/) by ByTheEightDivines,
  [ALTTP Master Sword - Blue Glow](https://twilitrealm.dev/mods/local.brian.twilight_princess.alttp_master_sword_blue_glow/) by ByTheEightDivines,
  [ALTTP Master Sword - No Glow](https://twilitrealm.dev/mods/local.brian.twilight_princess.alttp_master_sword_no_glow/) by ByTheEightDivines,
  [ALTTP Master Sword - White Glow](https://twilitrealm.dev/mods/local.brian.twilight_princess.alttp_master_sword_white_glow/) by ByTheEightDivines,
  [Lokomo Master Sword](https://twilitrealm.dev/mods/com.misc_lokomo_master_sword/) by MiscDoods,
  [Scimitar of Twilight](https://twilitrealm.dev/mods/com.twilitscimitar/) by Saryn_Main,
  [Hylian Shield](https://twilitrealm.dev/mods/local.brian.twilight_princess.hylian_shield/) by ByTheEightDivines,
  [Red Shield](https://twilitrealm.dev/mods/local.brian.twilight_princess.red_shield/) by ByTheEightDivines
- Link and others: [HD Blue Tunic (Gold Stitching)](https://twilitrealm.dev/mods/com.madnessgod.link_blue_tunic/) by MadnessGod,
  [Lean Link - Show Some Skin](https://twilitrealm.dev/mods/com.madnessgod.bare_legs/) by MadnessGod,
  [Ordonian Hero](https://twilitrealm.dev/mods/com.ordonhero.zeldartist/) by skilarmbabcock,
  [Nightwalker Epona](https://twilitrealm.dev/mods/com.i12bp8.nightwalker_epona/) by i12bp8,
  [Chomp and Chain](https://twilitrealm.dev/mods/com.misc_bow_wow/) by MiscDoods

The [Arabic translation](https://twilitrealm.dev/mods/com.etrd.tp.android/) is readable, but parts of the collection screen are in the wrong place. Mods with Lua scripts do not run.

### Mods with program code

The same source as for a PC can be built for the Vita. Build the game first (see "Building"), then:

```
python platforms/vita/make_mod.py FOLDER_OF_THE_MOD [OUTPUT.dusk] [-I FOLDER] [-D NAME=VALUE]
```

If `OUTPUT.dusk` exists, the code for the Vita is added to it, so that one file serves PC and Vita. The system connects
mod and game by the names of functions and data when it loads the mod. So a mod usually also runs with a newer build of the game, but has to
be built again when the classes it uses have changed. It is a normal module of the system and needs no kernel plugin.

- Services there are: host, log, resource, hook, overlay, texture, config, game, interp, camera, save, stage, item, flow and actor. Those
  for windows, files and drawing with WebGPU (ui, file, gfx and so on) are missing:
  a mod that requires one of them does not start.
- All global functions and data of the game can be used, except what the compiler has built into other functions everywhere. Add such names
  to `KEEP` in `mods.py`.
- Hooks: the code of a program cannot be changed on the Vita while it runs. So only functions marked with `MOD_HOOK`
  (`include/helpers/mod_hook.h`) can be hooked. This costs a little time at each call, so only what known mods need is marked. To make
  another function available, put `MOD_HOOK` in front of it and build the game again.

`mods.py` explains how the connection works.

## Saved games

They are in `ux0:data/dusklight/<region>/Card A` as `.gci` files, the format that Dolphin and Dusklight on a PC use. The region is
`USA`, `EUR` or `JAP`.

- **From other ports for the Vita:** as long as there is no save here, the game takes over the latest one of DuskOnVita
  (`ux0:data/twilight-vita`) or of a port that uses Dusklight's own folder, such as tp-vita (`ux0:data/TwilitRealm/Dusklight`).
  Their files are not changed.
- **From elsewhere:** put the `.gci` file into `ux0:data/dusklight/import`. It is taken over at the next start, even if there is a
  save already, which is then kept in `ux0:data/dusklight/backup`.

The save has to be from the same version of the game (USA, Europe or Japan) as the disc image.

## Credits

In the order of how much of the port rests on them:

1. [Dusklight](https://github.com/TwilitRealm/dusklight) by the Twilit Realm team and contributors: the game as a program for today's systems
2. [zeldaret/tp](https://github.com/zeldaret/tp): the decompilation of Twilight Princess, without which there would be no Dusklight
3. [Rinnegatamante](https://github.com/Rinnegatamante): [vitaGL](https://github.com/Rinnegatamante/vitaGL), OpenGL for the Vita, on which vitaGL2 and with it every picture of this
   port is built, and the Vita version of [math-neon](https://github.com/Rinnegatamante/math-neon) (originally by Lachlan Tychsen-Smith)
4. [Aurora](https://github.com/encounter/aurora) by encounter and contributors: the layer that stands in for the GameCube's system
5. [DuskOnVita](https://github.com/NathanKneT/DuskOnVita) by Nathan Rihet and contributors: many of the faster calculations
6. [vitasdk](https://github.com/vitasdk) and its contributors: compiler, headers and tools for the Vita
7. [HENkaku and taiHEN](https://github.com/henkaku) by Team molecule, who opened the Vita for homebrew
8. [glslang](https://github.com/KhronosGroup/glslang) and [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) by Khronos and contributors: the front of vita-shaderc
9. [VitaShell](https://github.com/TheOfficialFloW/VitaShell) by TheFloW and [vitacompanion](https://github.com/devnoname120/vitacompanion) by devnoname120: installing, and testing from the PC
10. [Modern Movement](https://github.com/delps1001/dusklight-modern-movement) by delps1001: the mod that comes with the port
11. The libraries Abseil, bcdec, cxxopts, {fmt}, Dear ImGui, JSON for Modern C++, libpng, miniz, PicoSHA2, RmlUi, SDL and xxHash

The port, [vitaGL2](https://github.com/nas-t/vitaGL2) and [vita-shaderc](https://github.com/nas-t/vita-shaderc) are by nas-t, written with Claude. Twilight Princess is a game by Nintendo, who
have nothing to do with this port.
