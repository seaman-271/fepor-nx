# Changelog

## 1.0.0

First public release, as source code. `build.bat` (Windows) or `build.sh` (Linux) makes
the `.nro` from your own USA disc in one step.

### Performance
- 60 FPS target at stock clock speeds, at native 720p handheld and 1080p docked
- The game no longer falls back to 30 FPS after a late frame
- Model vertices are processed on the GPU, whatever scale a battlefield uses
- Native versions of the game's busiest functions, checked against the translated originals
- Saving, disc reads and logging run in the background

### Picture
- 16:9 gameplay with repositioned, unstretched menus, text boxes and battle displays
- Fog, lighting and shadows corrected
- Separate filters for text and for portraits and icons
- Movies in 4:3, stretched or zoomed, with optional deinterlacing

### Extras
- Settings menu (hold Minus) with Display, Game and System tabs
- Soft reset (L + R + Plus) and an option to skip the intro logos
- 1080p rendering in handheld mode as an option
- Dolphin-style `.gci` saves
- Texture dumping and replacement
- Fixes the USA version's bug that fills Ike's inventory with Iron Swords

### Known limits
- USA version (`GFEE01`) only
- Tested on hardware from the prologue into Chapter 2; later chapters are untested
- Short frame-rate drops while some scenes load
