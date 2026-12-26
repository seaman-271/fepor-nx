# A prompt for porting another GameCube game

This is the method behind this port, written as one prompt for [Claude Code](https://claude.com/claude-code).
Open it in a new, empty folder, fill in the first block and paste the rest as it is.

- You get the same method, not the same result. Every game needs its own fixes, many sessions and
  testing on a real Switch.
- You need your own disc image. Don't share the finished `.nro`: it contains game code.
- This repo is GPL-2.0. If you share a port made with it, share its source under the same licence.

````text
Port a GameCube game to the Nintendo Switch as a native homebrew app, by static recompilation.

FILL IN
- Game, region and ID: <title, region, six-character disc ID>
- My own disc image (.iso or .rvz, read-only): <full path>
- Work folder: <full path>
- App name and SD card folder: <name>, sdmc:/switch/<short-name>
- Widescreen: <code or patch file, or "none">
- My Switch: <model, stock clocks; can I test on it?>

GOAL
- Translate the PowerPC code to C++ on the PC, then compile it for the Switch. No emulator and no JIT on the console.
- A C++ runtime (memory, threads, disc, memory card, sound, controller, GX graphics decoder) and a deko3d renderer.
- Aim for the game's original frame rate (<30 or 60>) at stock clocks, native 720p handheld and 1080p docked. No duplicated frames, no visual downgrades. Tell me honestly what is measured and what is not.

STARTING POINT
- Recompiler: https://github.com/haegemonia76/fepor-recomp (Rust, GPL-2.0-or-later). It was written for Fire Emblem: Path of Radiance, so expect to adapt it. Its runtime is for PCs; the Switch needs its own.
- Existing Switch port to reuse: https://github.com/seaman-271/fepor-nx (GPL-2.0). Clone it, treat it as read-only and copy the runtime, renderer and tools you need into the work folder. It was made for Fire Emblem: Path of Radiance, so remove that game's own parts.
- Check whether a public decompilation of this game exists. Use it for function and symbol names, and respect its licence.
- Tools: devkitPro (devkitA64, libnx, deko3d, uam), Clang/LLVM, Rust, CMake, Ninja, Python with Pillow, Ryujinx. Check what is installed and ask before you download or install anything.

RULES
- Use only my own disc image, read-only. Never publish or commit game files, generated game code, textures or shaders taken from the game, keys, or built .nro files. Do not commit, push or publish unless I ask.
- Keep licence notices for all reused code, and note the source and terms of every patch.
- Keep my name, email and file paths out of code, logs and web requests.
- Use a separate Ryujinx profile in the work folder. Never touch my own profile, keys or saves.
- Do not overload the PC: at most 6 build jobs, at most 2 emulators, and no builds while emulators run.
- Keep notes/status.md current: what works, what is open, how to build and test, and traps you hit. Read it first in every new session.

STEPS. Finish and check each one before the next, and give me a short plain update after each.
1. Look: verify the disc ID, extract the main program and any .rel modules, list the disc files. Report the biggest risks before you write much code.
2. Recompile: find all functions, handle jump tables and wrong detections, replace the few OS functions that must be native (context switch, module linking, cache). Recompiled code cannot move, so give every .rel module a fixed address and link its data there at run time.
3. Run on the PC first: a test program without a window, with a software renderer, scripted buttons by frame number, saved frames, and settings for speed and jumping to any map. Get the game to the title, into a level, and through save and load.
4. Graphics: decode all GX commands, including indirect textures, EFB copies, fog and mipmaps. Compare with pictures from Dolphin where you can.
5. Switch build: Clang for the generated code, devkitA64 to link, deko3d renderer, sound, input, memory card as .gci files, log on the SD card. Make a normal build and a test build with the scripted buttons. Test in Ryujinx.
6. Visit every map with a script and list crashes, black screens and missing shaders. Rerun a failed map from a fresh start before you call it a bug: jumping there out of story order can break it.
7. Performance: prepare one specialised shader per TEV setup the game uses, collected from the full map visit, and log every miss. Join neighbouring draws with the same state. Measure before and after.
8. Widescreen, if I gave a code: put both versions in the recompiled code and choose 16:9 or 4:3 at the start. Compare both side by side. Fix stretched menus, title and warning screens, and scenery that ends too early.
9. Extras: settings menu, button remapping, Switch button pictures, SMAA, CRT filters, Dolphin-named texture packs (.dds, .png, _mipN), game files copied to spare memory for faster loading.
10. Real Switch: give me the .nro and a short list of what to try. Then work from my log, photos and videos.
11. Installer last: it must build from the player's own disc image and contain no game data.

THINGS THAT COST US TIME
- Ryujinx says nothing about real Switch speed, and it can hide shader faults.
- If colours or transparency are wrong only on the console, inspect the compiled shader. We suspected uam paired two instructions where the second overwrote a register the first still reads (seen with TEXS). Splitting such pairs is worth trying, but confirm it on the console.
- A missing specialised shader over the whole screen can halve the frame rate.
- SD card writes can stall for a long time: write logs and saves on their own thread.
- Look at the pictures yourself. A run without a crash is not a pass.
- Say "not tested" when something was not tested.

Start with step 1. Ask me only what you cannot find out yourself.
````
