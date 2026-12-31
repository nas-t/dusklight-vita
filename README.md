<div align="center">
  <img src="res/logo.png" alt="Logo" width="640">
</div>

# Dusklight for the PS Vita

This is an unofficial port of [Dusklight](https://github.com/TwilitRealm/dusklight), the reimplementation of Twilight Princess, to the PS Vita. It was written
mostly with AI and has nothing to do with the Dusklight team, so please report problems here and not there. The readme of the original project
[follows below](#the-original-dusklight).

| | |
| --- | --- |
| ![Riding Epona](platforms/vita/screenshots/epona.jpg) | ![Link and a statue in the Sacred Grove](platforms/vita/screenshots/grove.jpg) |
| ![Lava in the Goron Mines](platforms/vita/screenshots/mines.jpg) | ![The City in the Sky](platforms/vita/screenshots/sky.jpg) |
| ![Zant in the Palace of Twilight](platforms/vita/screenshots/zant.jpg) | ![The page PS Vita in the options](platforms/vita/screenshots/options.jpg) |

*Taken on a real PS Vita in its full resolution of 960x544, with the settings the game starts with.*

- **Full resolution:** 960x544 with 2x multisampling and without upscaling, at 30 pictures per second in most places. Swimming and big fights can fall to 22 to 27.
- **Extra effects:** ambient occlusion and finer shadows where the GPU has time left.
- **Made for the Vita:** button symbols of the Vita, a free camera on the right stick, Midna on the rear touchpad, and a page "PS Vita" in the
  options of the game (Start, then R twice).
- **Saved games:** takes over those of DuskOnVita, tp-vita and Dolphin.

### Installing

You need a Vita with HENkaku or Ensō and a disc image of your own. No game data is included.

1. Install the VPK from the [releases](https://github.com/nas-t/dusklight-vita/releases) with VitaShell.
2. Copy the disc image of the GameCube version (`.iso`) to `ux0:data/dusklight/game.iso`.
3. Start Dusklight. `libshacccg.suprx` is not needed.

The American version is the one that was tested. The European and the Japanese version should work, but nobody has tried them yet.

### Controls

| Vita | Game |
| --- | --- |
| Cross, Circle, Square, Triangle | A, B, X, Y |
| L, R, Start, directional buttons | the same as on the GameCube |
| Short tap on the right half of the rear touchpad, or a touch on the upper right corner of the screen | Z (Midna) |
| Right stick | Camera as on the GameCube, or a free camera (options, page "PS Vita") |
| Select | View through Link's eyes, with the free camera |

All settings, how to bring your saved games, and how to build the port: [platforms/vita/README.md](platforms/vita/README.md).

### Credits

This port would not exist without [Dusklight](https://github.com/TwilitRealm/dusklight), the [decompilation of Twilight Princess](https://github.com/zeldaret/tp),
[vitaGL](https://github.com/Rinnegatamante/vitaGL) by Rinnegatamante, [Aurora](https://github.com/encounter/aurora) and
[DuskOnVita](https://github.com/NathanKneT/DuskOnVita). The [whole list](platforms/vita/README.md#credits) is in the readme of the port.

---

# The original Dusklight

<div align="center">
  <p align="center">
    <a href="https://twilitrealm.dev">Official Website</a>
    •
    <a href="https://discord.gg/6NpMhefCK9">Discord</a>
  </p>
</div>

## Overview

Dusklight is a reverse-engineered reimplementation of Twilight Princess.

It aims to be as accurate as possible to the original while also providing new options, enhancements, and tools to customize your experience.

> [!IMPORTANT]
> Dusklight's official website is https://twilitrealm.dev/, any other website is not affiliated and may be promoting AI-generated misinformation.

## Setup

> [!IMPORTANT]
> Dusklight does *not* provide any copyrighted assets. You must provide your own copy of the original game.

> [!IMPORTANT]
> At a minimum, Dusklight requires a GPU with support for D3D12, Vulkan 1.1+, or Metal. For older devices, best-effort support is provided for D3D11 and OpenGL ES (Android), but will not achieve full accuracy or performance. Your experience with specific hardware, operating systems, and drivers may vary.

### 1. Dump your game

You must dump your own copy of the game. Please see [this article](https://wiki.dolphin-emu.org/index.php?title=Ripping_Games) for instructions. After dumping, you can use a program like [Dolphin](https://dolphin-emu.org/) or [nodtool](https://github.com/encounter/nod/releases) to convert the `.iso` to `.rvz` to save space.

Dusklight currently supports all commercial discs except for Wii's Korean release.

> [!NOTE]
> Dusklight is based on the [Twilight Princess decompilation](https://github.com/zeldaret/tp), which is currently only matching for GameCube. As a result, even when playing Dusklight with a Wii disc, you will be presented with the GameCube version's HUD and certain other specificities.

### 2. Install Dusklight

Visit the [official installation guide](https://twilitrealm.dev/install/) for full instructions.

## Building

If you'd like to build Dusklight from source, please read the [build instructions](docs/building.md).

Pull requests are welcomed! Note that we do not accept contributions that are primarily AI-generated and will close your PR if we suspect as much. Please also see the [code conventions](docs/code-conventions.md).

## Credits

Special thanks to the [TP decompilation](https://github.com/zeldaret/tp) team, the GC/Wii decompilation community, the [Aurora](https://github.com/encounter/aurora) developers, the [TP speedrunning community](https://zsrtp.link), and all [contributors](https://github.com/TwilitRealm/dusklight/graphs/contributors).

<br/>
<div align="center">
    <a href="https://github.com/encounter/aurora">
        <img src="assets/aurora-powered.png" alt="Powered by Aurora" width="800">
    </a>
</div>
