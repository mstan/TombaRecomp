# Preloaded Tomba mods

These packages describe trusted native implementations compiled into TombaRecomp.
Player packages do not load native code from mod archives.

Widescreen and Seamless Loading are enabled for fresh settings. The USA-only
Quick Sort Inventory, In-Game Timer, Dwarves Leave Together and Quick Charity
Wings mods are also enabled by default. Saved player choices are preserved.
See [gameplay and timer controls](../../docs/GAMEPLAY_MODS.md).

[Frame Interpolation](../../docs/FRAME_INTERPOLATION.md) is experimental and off
by default. It requires OpenGL, render/present threads, a display above 60 Hz and
Widescreen off. Game logic retains its original rate.

CD Speed and host-paced Fast Loading packages are excluded from player releases
by the shared engine. Seamless Loading retains its existing package and feature
identifiers so saved choices continue to apply.

The five convenience and interpolation mods were contributed by
[RaikouSRL](https://github.com/RaikouSRL).
