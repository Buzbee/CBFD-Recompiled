The 3D edition of Conker's Bad Fur Day: Recompiled, for Windows, Linux (a tarball and a Flatpak bundle) and macOS. Each eye is rendered with its own camera, not a shifted copy of a flat picture.

## New in this release

- **Save States** (Settings > Graphics, off by default): F5 saves, F7 loads and F6 picks the slot. On a controller, both triggers together save and L1 + R1 load. The keys and the controller combos are rebindable on the Controls tab, and the Combo options choose between pressing two buttons together and holding the first, then pressing the second.
- **Xbox Share and PlayStation touchpad** buttons can be bound on the Controls tab.
- **HUD and reticle depth** in 3D: the reticle sits at the depth set by HUD Depth, so the aim lines up with the shot.

## Stereoscopic 3D

Settings > Graphics > **Stereoscopic 3D**:

- **Modes:** SbS, SbS (Full), TaB, RowInt, RowInt Rev., ColInt, Checker, Anaglyph (red/cyan), Cross-eye and Leia SR (Windows).
- **Depth:** Stereo Separation, Stereo Convergence, HUD Depth, Auto Convergence with a **Comfort Target**, and 3D Gamma.
- **Ghost Reduction:** Contrast and Black Floor soften the crosstalk some displays show.
- **Hotkeys:** Ctrl + arrows adjust separation and convergence, Ctrl + Page Up/Page Down the HUD depth, and Alt takes bigger steps.
- The sky sits at infinity, the cloud layer is split from the backdrop, and sparks and smoke get their 3D depth.

The same options are in the stereoscopic Banjo-Tooie and Super Mario 64 recompilations.

## Known limits

- Each eye renders the whole frame, so 3D costs about twice the GPU time. If it stutters, lower the resolution first.
- Leia SR is Windows only. The Linux, Flatpak and macOS builds have had less testing than Windows.
- Tested on an NVIDIA GeForce RTX 3080 with Direct3D 12 and Vulkan. AMD and Intel graphics cards, and a real Leia SR panel, are untested.

## How to play

**You need your own US ROM of Conker's Bad Fur Day**: these packages contain no game data.

1. Download the package for your system and unpack it anywhere. On Linux you can instead install the Flatpak: `flatpak install --user ConkerRecompiled-*.flatpak`.
2. Run `ConkerRecomp` (`ConkerRecomp.exe` on Windows, `ConkerRecomp.app` on macOS).
3. The first time, the launcher asks for your ROM: pick your US `.z64`. Then Start Game.

Linux needs SDL2, GTK 3 and FreeType (Ubuntu/Debian: `sudo apt install libsdl2-2.0-0 libgtk-3-0 libfreetype6`) and a Vulkan driver. The Flatpak brings its own.

macOS needs Apple Silicon and macOS 15 or later. The app isn't signed with an Apple developer ID, so macOS blocks it the first time: open it once, then choose Open Anyway in System Settings > Privacy & Security.

The included mods are in the `Mods` zip, for every system.

Built on [sciaschi's CBFD-Recompiled](https://github.com/sciaschi/CBFD-Recompiled), with the macOS port by [nitrostemp](https://github.com/nitrostemp) and the stereo renderer following [oneup03's RT64 3D](https://github.com/oneup03/rt64-3D).
