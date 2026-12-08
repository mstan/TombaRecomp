# European launcher additions (October 2026)

Contributed by [michaelm-afk](https://github.com/michaelm-afk) in the
24 October 2026 handoff and integrated through the shared framework and
launcher. The German notes in this folder are the contributor's earlier test
records. This page covers only what changed.

## Cover gallery

The launcher shows the bundled box art (`eu/launcher_assets/img/boxart.tga`,
from the libretro PS1 box-art set) until you add your own covers. Put PNG, JPG,
JPEG or TGA files in `artwork/<serial>/` beside the launcher (for example
`artwork/SCES-01330/`); the launcher reads them without copying or changing them.
Files are ordered front, back, disc, then by name; arrows step through them and a
click enlarges the current one. Cover scans and manuals are never part of this
repository or a release package.

## Mod controls

Configure Widescreen, Seamless Loading and the other available enhancements
on the launcher's **Mods** page. Home Quick Mods cards are disabled.

## Wait for Language Confirmation (SCES-01331)

The original SCES-01331 release's language selector continues on its own after a
countdown. This mod holds the countdown until you press Cross, like the existing
SCES-01330 mod. It checks the selector's original code before every write and
does nothing after the selector. `eu2/boot_profile.py` verifies the executable at build time; the mod
is omitted for the Rev 1 disc, whose selector binding is not verified.

## Regional availability

- RetroAchievements: optional Casual-mode support on Windows through the
  shared engine and Mods page. See the engine's `docs/RETROACHIEVEMENTS.md`.
- Region selection uses the shared compiled-player launcher. The historical
  Windows-only entry program (`launcher_entry/`) is not part of the title.
- Ore! Tomba (Japan, SLPS-01144) is integrated. Its regional feature catalog
  retains the supported Japanese bindings rather than offering western-only mods.
- USA default changes (1080p, VSync off, SPU HQ on): the USA build is unchanged.
