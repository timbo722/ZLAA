<div align="center">
  <img src="docs/icon.png" alt="ZLAA's icon: a glowing egg on a dark mountain at night" width="128">

  <h1>ZLAA</h1>

  <p align="center">
    <a href="../../releases">Download</a>
    •
    <a href="#getting-started">Getting started</a>
    •
    <a href="../../issues">Report a bug</a>
    •
    <a href="#building">Building</a>
  </p>
</div>

> [!IMPORTANT]
> **ZLAA was written with AI.** Almost every line of code and documentation here came from Claude Code (by Anthropic). I directed the project and its features, and tested each change on a real handheld. It began as a way to learn how a Switch game can be carried over to a different device, and it is shared in case it helps or entertains someone else. If AI-written software isn't something you want to use, that's completely fair, and this project probably isn't for you.

# Overview

ZLAA takes the Nintendo Switch version of *The Legend of Zelda: Link's Awakening* (2019) and turns it into a native Android app. It doesn't pretend to be a Switch. Instead, the game's own ARM64 machine code is converted into C once, compiled into a library for your device, and run on top of a small stand-in for the pieces of the Switch the game talks to: its operating system's services, and its NVN graphics API, redone on Vulkan. The game's GPU shaders are converted to SPIR-V the first time they're used and kept for next time.

All of it can happen on the device: point ZLAA at your own game files, let it build the game once, then play. Or build the game on a PC, which is much faster, and copy it over.

```
your exefs ──► recompiler ──► C code ──► compiler ──► the game, as a native library
               (Python)                  (Zig)                          │
                                                                        ▼
your romfs ───────────────────────────────────────────────────────────► ZLAA ──► Vulkan, sound, controller
```

> [!NOTE]
> Made for **Android 11+ handhelds and phones** (arm64, Vulkan 1.3). So far I have only tested on an **AYN Thor** (Snapdragon 8 Gen 2). If you try another device, please say how it went.

![The start screen](docs/start_screen.jpg)

## What you need

<table>
  <tr><td><b>Android</b></td><td>11 or newer, 64-bit (arm64-v8a)</td></tr>
  <tr><td><b>Graphics</b></td><td>Vulkan 1.3</td></tr>
  <tr><td><b>Memory</b></td><td>8 GB or more (tested on 16 GB)</td></tr>
  <tr><td><b>Space</b></td><td>About 6 GB for your game files, 130 MB for the built game, and some room while it builds</td></tr>
  <tr><td><b>Controls</b></td><td>A controller, or the on-screen touch controls</td></tr>
  <tr><td><b>Game</b></td><td>Your own copy of <i>Link's Awakening</i> v1.0.0, v1.0.1 or v1.1.0, as <code>exefs</code> and <code>romfs</code> folders</td></tr>
</table>

## Where it stands

ZLAA is young. The first areas of the game (Mabe Village, Toronbo Shores, Mysterious Forest, etc.) play at a steady 60 fps at 720p on the AYN Thor, with sound and the game's own dynamic resolution. Beyond that, little has been played yet, so expect surprises. If something breaks, please [open an issue](../../issues) and include your device, your game version and your log (Settings › About › Share Log). I'm currently playing through and will patch out any bugs I come across.

## What it does

**Plays like an Android game**

- Native ARM64 code and Vulkan graphics: no emulator in between.
- Handheld mode at 720p, or docked at 1080p.
- 60 FPS, or 30 FPS for a cooler device.
- Touch controls for playing without a controller: a d-pad or joystick, Nintendo or Xbox layout, and every button can be moved, resized and transparency-adjusted.
- Press Home and the game pauses like a Switch would; come back and the pause menu is waiting.
- Movies play through Android's own video decoder.
- Every language the game has, including Japanese, Chinese and Korean (Settings › Interface › Game Language).
- Shaders are kept between sessions, so places you've been don't stutter again.

**Menus**

- A start screen and a pause menu on the Home/Mode button or Android's Back button.
- Settings for console mode, an FPS counter and its corner, Nintendo or Xbox button layout, button remapping, stick dead zone, volume, skipping the start screen, mods and cheats.
- Optional changes to the game: faster text, faster walking, 360 movement, and no tilt-shift blur.
- Rumble on your controller, or on the device itself.

![Settings: video, input, audio, interface](docs/settings.jpg)

**Mods**

- Add a mod's `.zip`, `.rar` or `.7z` in Settings › Mods.
- Several mods can be on at once (if two change the same thing, the one turned on last takes priority).
- Mods that change the game's code (ex: Ultrawide) work after Build Game. After that, turning them off or on is instant.
- ZLAA Builder: put the mods in a `mods` folder inside your game folder, then build. Turn the same mods on in ZLAA.

**Cheats**

- 24 built-in cheats in Settings › Cheats. Turn them on or off at any time, even during play.
- Add your own cheat files (`.txt`) with Add Cheats.
- Cheats that change the game's code (ex: Invincible) work after Build Game.

**Game Files**

- Any of the game's three releases: 1.0.0, 1.0.1 or 1.1.0.
- The game is built on your device from your files, at the pace you pick (Cool, Balanced or Fast), and the build takes a break whenever the device warms up.
- Or build it on a Windows or Linux PC with ZLAA Builder.
- Your files are read where they are: nothing is copied, nothing is uploaded.

# Getting started

> [!IMPORTANT]
> ZLAA comes with **nothing** from the game: no code, art, music or fonts. You need your own legally obtained copy of *Link's Awakening*, extracted as its `exefs` and `romfs` folders. This project won't explain how to get them, and it will never ask you for keys or firmware.

### 1. Put your game files on the device

Copy the `exefs` and `romfs` folders into one folder in the device's main storage, for example `LADump/`.

### 2. Install ZLAA

Download `ZLAA.apk` from [Releases](../../releases) and open it on the device.

### 3. Show ZLAA your game

In ZLAA, open **Settings → Interface → Game Files**. Android asks for **All files access** (this lets ZLAA read the 6 GB where they are instead of copying them). Turn it on, then pick the folder from step 1. The start screen will show which game version it found.

### 4. Build the game

Choose **Build Game**. ZLAA converts your copy's code and compiles it for your device. This happens once per game version and takes about 16 minutes on the AYN Thor at the default **Balanced** speed. **Cool** runs cooler and takes about twice as long; **Fast** runs warmer. At any speed it pauses when the device gets too warm. Leave ZLAA open, plugged in if you can. If it gets closed, the build picks up where it stopped. Afterwards, **Settings → Interface → Free Up Space** clears what the build left behind.

What gets built stays on your device. It's made from your own files and never leaves it.

Have a PC? [Building there](#can-i-build-on-a-pc-instead) is much faster.

# FAQ

#### Is this an emulator?

No, this is a recomp project. An emulator reads the game's instructions one by one while you play. ZLAA converts all of them ahead of time (static recompilation).

#### Can I use an NSP or XCI file?

No. Those files are encrypted, and opening them needs keys from a console. ZLAA never asks for keys, so it only takes the already extracted `exefs` and `romfs` folders. I don't want to mess around with Switch keys, so it will be like this for the foreseeable future.

#### Can I build on a PC instead?

Yes, and it's much faster than on a phone. Download **ZLAA Builder** for Windows or Linux from the same release as your app and unpack it. Then start `Build Game.bat` (Windows) or `build-game.sh` (Linux) and choose your dump's folder, the one with `exefs` and `romfs`. When it's done, copy the `libgame-<build id>.so` it made into one of these places on your phone:

- the folder that holds your game files (beside `exefs` and `romfs`)
- `Android/data/io.github.zlaa/files/game`

#### Where are my saves?

In `/sdcard/Android/data/io.github.zlaa/files/save/`. To copy them somewhere easier to reach, or to bring saves in from another device, use Settings › Interface › Export Saves / Import Saves.

# Building

ZLAA builds on Linux. Everything made from the game comes from your own files.

```
pip install -r requirements.txt
python tests/run_tests.py                                   # recompiler tests (no game files needed)
python recompiler/recomp.py <your game>/exefs -o ~/zlaa-gen --no-comments
```

- **Android app:** set up the Android NDK, SDL 3 and the menus' libraries as described in [tools/android/README.md](tools/android/README.md), then package the app with `tools/android/build_apk.sh` (signed with a debug key, or your own via `LAA_SIGN_KEYSTORE` and `LAA_SIGN_PASS_FILE`).
- **Desktop** (a development tool, not a way to play): `tools/build_ui_deps.sh desktop`, then `cmake -S . -B build -G Ninja -DGAME_GEN_DIR=$HOME/zlaa-gen`, `cmake --build build` and `build/laa_host <your game>/exefs`.
- **The game built on a PC:** `python tools/pc/zlaa_build.py <your game>` (needs zig 0.14 on PATH, or `pip install ziglang`) makes `libgame-<build id>.so`; copy it to the phone as in the FAQ. `tools/pc/make_package.py` makes the ZLAA Builder downloads.

# Credits

**Built with**

- [SDL 3](https://libsdl.org) for the window, controller and sound
- [RmlUi](https://github.com/mikke89/RmlUi) and [FreeType](https://freetype.org) for the menus and their text
- [Nunito](https://github.com/googlefonts/nunito) and [Material Symbols](https://github.com/google/material-design-icons) for the menus' lettering and icons
- [Noto Sans CJK](https://github.com/notofonts/noto-cjk) (SC, TC, KR, JP) for the game's Chinese, Korean and Japanese text
- [Python](https://www.python.org) and [Zig](https://ziglang.org), which build the game on your device or PC
- The [SPIR-V headers](https://github.com/KhronosGroup/SPIRV-Headers) from the Khronos Group (`runtime/render/shader/spirv`)
- [Capstone](https://www.capstone-engine.org), [Unicorn](https://www.unicorn-engine.org), [pyelftools](https://github.com/eliben/pyelftools) and [python-lz4](https://github.com/python-lz4/python-lz4) in the recompiler and its tests
- [libvpx](https://chromium.googlesource.com/webm/libvpx) for movies in the desktop build
- [libarchive](https://libarchive.org) and liblzma from [XZ Utils](https://tukaani.org/xz/), which unpack mods

**Code from**

- [LAS Recomp](https://github.com/peiikai/LASRecomp) by peiikai, the first recompilation of this game.

# Legal

ZLAA is an unofficial fan project with no connection to Nintendo, and Nintendo has neither approved nor supported it. *The Legend of Zelda* and *Link's Awakening* are Nintendo's trademarks. Nothing from the game is in this repository or in any ZLAA download: to play, you need your own legally obtained copy.

# License

ZLAA's own code is free to use under the [MIT License](LICENSE). Code from other projects keeps its own license.
