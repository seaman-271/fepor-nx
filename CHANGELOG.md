# Changelog

## 1.4.0

To update, build again with the web installer or the build script and replace `fepor-nx.nro`. Saves and
settings stay.

- Fixed some broken UI adjustments in 16:9.
- Two new CRT filters. Handheld and docked each have their own setting.
- Fixed custom texture support. It now reads `.png` as well as `.dds`, including textures with mipmaps
  (`_m` in the name).
- Optional Switch button prompts, on by default. Button pictures in the Game tab brings the GameCube ones
  back.
- Showing the range of all enemies no longer puts the blinking icon on every enemy, only on the ones you
  select yourself.
- Memory card 1 has its own folder now, `saves/card1`. Your saves are moved there the first time you start
  this version.

## 1.3.0

To update, build again with the web installer or the build script and replace `fepor-nx.nro`. Saves and
settings stay.

New:

- Maniac, the hardest difficulty of the Japanese version, as a fourth choice when you start a new game.
  Optional: it needs a Japanese disc image as well, because the USA disc has Easy's enemies in Maniac's
  place. Enemies, reinforcements and experience are the Japanese version's. As in Ralf's Maniac v2.b codes,
  fog of war is fixed, and berserkers, snipers and swordmasters don't get their +15 crit bonus on this
  difficulty. A finished Maniac game counts as Difficult. The other three difficulties are unchanged.
- Undub, also optional and from the Japanese disc: Japanese voices in the movies. The text stays English.
- The web installer and the build scripts take the Japanese disc image and ask which of the two you want.
  They put both in one small file, `japan.dat`, next to the port. The settings menu shows in the
  System tab whether they're installed.
- Every new game asks for random or fixed level-ups. The original only asks after you've finished the game
  once.
- The Extras menu is there from the start, with the sound room, the movies and the whole gallery. That
  includes the pictures and trial maps that needed a GBA game and a link cable. Trial maps still need a
  finished game.
- `.rvz` disc images work everywhere: on the Switch, in the web installer and in the build scripts.
  They're smaller, so they also copy faster.
- The disc image can have any name. The port uses the USA disc it finds in `switch/fepor-nx`.
- Custom textures can be `.dds` files of any size, with the names Dolphin gives them. Put them in
  `switch/fepor-nx/textures`; subfolders are read too. Precache textures in the Game tab reads them all
  into memory at the start.

Faster:

- Drawing takes a lot less CPU time, most of all on maps and in battles. Models that share their settings
  are sent to the GPU together, more of them are transformed by the GPU, and textures that didn't change
  aren't checked again.
- The shaders for every model on the disc are built in now, so there's no short stop the first time one
  shows up.

Fixed:

- More widescreen assets

Known problems:

- There can still be a short hitch when a battle starts
- I haven't played the whole game on a Switch

## 1.2.0

To update, build again with the web installer or the build script and replace `fepor-nx.nro`. Saves and
settings stay.

Faster:

- Every build now uses a speed profile: a list of which parts of the game run most, so the compiler knows
  what to optimise. Before, only my own builds had one. It works in the web installer and in the build
  scripts, and there is nothing to set up.
- Maps with a lot of scenery, like the ship chapters. The game sent thousands of lines for the map grid
  even with the grid turned off.
- Maps with snow. Every snowflake was drawn on its own.
- Big spells like Forblaze, and battles in general, need less work from the GPU
- Showing the range of all enemies takes much less time per frame

New:

- Save states: six slots with preview pictures, in the States tab. They're separate from the memory cards.
- 4:3 picture without any of the widescreen changes, in the Display tab. It changes when you restart the
  game or press L + R + Plus.

Changed:

- The range of all enemies (L) now looks and sounds like the game's own enemy range: one shade of red with
  an orange outline. It stays on during the enemy's turn. Enemies you mark one by one with A show in a
  darker red on top. It can't be opened during scenes anymore.
- The CRT filter now has plain dark scanlines and soft dark edges. The curved tube is gone.
- Spell effects always run at 60 FPS. The option is gone.
- Every line in the log has a time

Fixed:

- Items, trade and convoy in the battle preparations were broken in 16:9
- Some place names were still in the 4:3 area
- Snowflakes were only one pixel big
- A line across Sephiran's face

Known problems:

- There can still be a short hitch when a battle starts
- I haven't played the whole game on a Switch

## 1.1.6

This covers everything since 1.1.0.

Faster:

- Chapters after chapter 2 ran much slower than the first ones. They run much better now.
- The game code does a lot less work around every function call. This applies to every way of building the
  port, including the web installer.
- Shorter wait when a battle loads
- The CPU rests when the game has nothing to do

New:

- L shows the range of all enemies. The darker the red, the more enemies can reach that tile. Camera
  zoom, which was on both L and ZL, is now only on ZL.
- Controls tab: change the buttons, invert the C-stick
- Saves tab: switch between six memory cards
- Spell effects at 60 FPS (can be turned off)
- Anisotropic filtering: off, 2x, 4x, 8x or 16x. The default is 4x.
- SMAA to smooth jagged edges, off by default
- CRT filter: scanlines or a curved tube
- Stone borders beside 4:3 scenes, made from the game's own artwork (can be turned off)
- Base and battle preparation menus fill a 16:9 screen
- With battle animations off, the forecast sits at the bottom of the screen

Fixed:

- Place names at the top of the screen stayed in the 4:3 area
- The sea was cut off at the sides on maps with a ship
- Spells only darkened the middle of the screen, and some spell effects looked broken
- Thin lines in some windows

Known problems:

- There can still be a short hitch when a battle starts
- I haven't played the whole game on a Switch

## 1.1.0

New:

- Hit, damage and crit are shown between the HP bars during a fight, with a red x2 for a unit that
  attacks twice. It works with battle animations on or off. To hide it, use Battle forecast in the Game
  tab.
- Web installer: builds the port in your browser, with nothing to install
- The settings menu can open with a press of Minus instead of a hold (System tab)

Fixed:

- Sound stuttering after the title screen and while saving or loading
- With battle animations off, the HP bars now sit toward the sides of the screen like in normal battles
- The Equip/Trade/Drop box and the name above the trade list weren't lined up with the windows they
  belong to

Faster:

- Battle scenery outside the picture is no longer drawn
- Textures decode faster, so there's less of a hitch when a battle starts

For anyone reading the code:

- The renderer was one file of about 3,500 lines. It's now split by job, and the offsets and magic
  numbers have names.
- Linking works again with the newest devkitPro (GCC 16.2)

Known problems:

- There's still a short hitch when a battle starts
- Not played past chapter 2 on a real Switch yet
- `build.bat` hasn't been tried on a real Windows PC

## 1.0.0

First release. It's source only: you build the `.nro` from your own USA disc.

- 720p handheld and 1080p docked, mostly 60 FPS at stock clocks
- 16:9 maps and battles, with the HP bars, menus and text boxes moved toward the sides
- FMVs in 4:3, stretched or zoomed, with optional deinterlacing
- Area, nearest or bilinear filtering for text and for portraits
- Settings menu (hold Minus)
- Soft reset (L + R + Plus)
- Option to skip the startup logos
- `.gci` saves that work with Dolphin
- Texture dumping and replacement
- Fixes the bug in the USA version that fills Ike's inventory with Iron Swords

Known problems:

- Only the USA version works
- Not played past chapter 2 yet
- Can dip below 60 FPS while a map or battle loads
- `build.bat` hasn't been tried on a real Windows PC
