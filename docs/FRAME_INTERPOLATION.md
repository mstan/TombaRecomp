# Frame interpolation

Turn on **Frame interpolation** in **Mods** with OpenGL selected. The shared
renderer shows extra images between game frames when the display has time
for them. It works with Widescreen. A 120 Hz display can show an extra image
between each pair of 60 Hz pictures. The game keeps its original speed.

The option starts off. An existing choice carries over from the old geometry
mod unless you already selected the shared option. The old 60 FPS setting
keeps native presentation. Higher settings now follow the display and the
rate at which the game draws new pictures.

Animation poses can still change in steps. Small movements can repeat, and
edges can briefly distort when a pose changes. Interpolation can add one
game frame of display delay. Movies and unsupported views use the original
pictures. Turn the mod off for the lowest display latency.
