# Gameplay and timer mods

These four optional mods support the USA disc (SCUS-94236). They are enabled for
fresh settings; each can be disabled on the Mods page. Saved choices are kept.
Mod selections apply when starting the game. European and Japanese bindings are
not provided.

## Quick Sort Inventory

Press SELECT in the Triangle item menu to sort without moving to the Sort entry.
After gaining an item it sorts again in the current order; otherwise it advances
to the next of the game's four sort orders. Item popups and messages are unchanged.

## In-Game Timer

Shows the game's own saved play-time counter as H:MM:SS. It starts from zero on a
new game and continues from a loaded save. Menus, loading and movies follow the
original clock's rules.

The timer stops when CLEAR! and the 50000 AP reward appear after The Real Evil
Pig, and keeps the result visible through the ending. This is the Any% endpoint;
it does not confirm that every event has been cleared. Loading an already-completed
save displays its saved play time rather than reconstructing an earlier finish.

Choose Left bar, Right bar or Top of the picture in the mod's options. If the side
bar has too little space, including with Widescreen, the timer moves to the top.
The timer requires OpenGL; the other renderers do not draw it.

## Dwarves Leave Together

After rescuing all seven dwarves, one thanks Tomba and all seven leave together
on their original routes. Progress flags and rewards remain unchanged.

The mod changes the loaded event script after checking the original script and
entry table. Conflicting changes are left alone. A save state already inside the
original departure sequence is left unchanged. Turning the mod off restores the
original behavior on the next game start; it does not rewrite a running scene.

## Quick Charity Wings

The SELECT pause menu's Item entry becomes Wing and opens a destination list over
the paused game. The Triangle inventory stays available as usual.

- Charity Wings are used when held; otherwise the Baron is used.
- Without either item, or where it cannot be used, no warp occurs.
- Only visited destinations appear. Up/Down select, Cross confirms, Circle goes
  back, and SELECT closes the pause menu. Holding Up/Down scrolls the list.

Destination names, targets and condition data come from the selected original
disc. The original image is never changed.

Contributed by [RaikouSRL](https://github.com/RaikouSRL), with symbol and structure
references from the MIT-licensed [Tombi-Decomp project](https://github.com/afsenovilla/Tombi-Decomp).
