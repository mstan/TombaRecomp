# Frame Interpolation

The optional **Frame Interpolation** mod adds images between the game's original
frames using Tomba's object and model geometry. It keeps the original game speed.
It is disabled by default and currently supports the USA disc (SCUS-94236).

## Enabling it

1. Use the OpenGL renderer and enable the render thread and present thread.
2. Enable Frame Interpolation in Mods. Widescreen can stay enabled.
3. Choose a Frame rate: **Display refresh rate** (default), **360**, **240**,
   **180**, **165**, **144**, **120**, or **60**.
4. Start the game. Enabling or disabling the mod applies on the next game start.

The rate choice is saved. Display refresh rate follows the screen the game is
on; a fixed value sets the presentation target. A display above 60 Hz can show
additional images, while 60 keeps the original frame rate. Your display determines
how many of the rendered images it can show. The in-game Mods control can change
the rate during play without changing game speed.

Widescreen remains enabled by default. The interpolated view uses the same
expanded geometry, backdrop layout and HUD anchors as the original wide images.

Movies, held frames, fast-forward, netplay, scene changes and unsupported
presentation combinations retain the game's original images. HUD and menu
positions are not interpolated. Post effects are not supported with this mod.

## Current limits

- This smooths presentation; game logic and input sampling retain their original rate.
- Some area-specific character drawers are not covered and may move in steps.
- Animation cels change on original frames. Large sloping model faces can shift
  slightly between frames.
- Interpolated images use original textures and the original pixel grid. HD
  texture packs, PGXP precision and stable texture filtering affect original
  images, which can produce visible differences between alternating images.
- European and Japanese disc bindings are not provided.

The implementation records the USA game's draw producers and uses the shared
psxrecomp presentation API. Developer builds must regenerate the game and overlay
code after changes to the hook addresses in `game.toml`; generated code belongs
in the build tree. No build step is required in a player package.

Contributed by [RaikouSRL](https://github.com/RaikouSRL). Symbol and structure
references are documented beside the hooks, with credit to the MIT-licensed
[Tombi-Decomp project](https://github.com/afsenovilla/Tombi-Decomp).
