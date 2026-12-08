Tomba Frame Interpolation (experimental)

Adds in-between images when your display refreshes faster than the game's
60 Hz, for example 120 or 144 Hz. The game logic, audio and every original
frame are unchanged: the extra images are drawn between the frame on screen
and the next frame the game has already finished.

How motion is decided: every primitive Tomba draws belongs to the game
routine that drew it (an object, a model, or a fixed screen element). Objects
move between their two real positions, models are re-projected with the
game's own camera and model transforms, and anything unknown (HUD, menus,
text, scene changes) simply keeps the original image.

Requirements
- Renderer: OpenGL, with the render thread and present thread enabled.
- A display refreshing above 60 Hz.
- The Widescreen mod turned off (the 4:3 view). Widescreen presents are not
  interpolated yet.

Known limits
- Model faces use their average depth when re-projected, so a large,
  steeply angled surface can swim slightly in the in-between images.
- Animation frames switch on the real frames; only positions are blended.
- Objects drawn by area-specific code the mod does not observe yet stay still
  in the in-between images.

Credit
Contributed by RaikouSRL (https://github.com/RaikouSRL).
Draw-routine and memory layout knowledge comes from the Tombi-Decomp matching
decompilation (https://github.com/afsenovilla/Tombi-Decomp, MIT).
