// SPDX-License-Identifier: GPL-2.0-or-later
// What the generated game code (GFEE01) calls in the port, see port_edits.txt.
#pragma once

#include "fepor/ppc.h"

namespace fepor {

// ---- Widescreen (boot.cpp)

/// Whether the game lays its pictures out for 16:9. Every line that the widescreen
/// patch changed asks this (tools/aspect_switch.py). Set when the game starts.
extern bool wide_screen;
namespace rt {
/// The memory now comes from a save state, maybe one made in the other layout.
void aspect_after_state();
}  // namespace rt

// ---- Enemy range (enemy_range.cpp)

/// Before the map draws the area of marked enemies (80049e24). True: it is drawn.
bool enemy_ranges_draw(Context& c);
/// Called by the same function before its loop over the map: draws the marked tiles, all that
/// share a picture at once. `pictures` is the address of its 16 texture objects. False: not done.
bool marked_tiles_draw(Context& c, uint32_t pictures);
/// When the map draws the marks over a unit (8004d3a4): the state bit of a marked enemy, or 0.
uint32_t enemy_range_mark(const uint8_t* ram, uint32_t unit);
void enemy_ranges_changed(const Context& c);  // when the game updates its map of units (8002297c)

// ---- Waiting (intr.cpp)

/// Called by the game's idle thread (800b50e4), which never stops: sleep a moment
/// when the whole game waits, instead of keeping the CPU busy.
void rest(const Context& c);

// ---- Frame pacing (in the generated unit of the game's main loop, 8006dfd8)

/// At the end of a frame: whether it still waits for the display.
bool frame_pace(uint8_t* ram, uint32_t flags, uint32_t startCount, uint32_t now);

// ---- Packed files (native.cpp)

// LZ77: a flag byte, then eight items that are a byte or a copy of earlier output.
// The game's unpacker (80006388) goes byte by byte.
struct Unpacking {
    uint32_t from, to;     // guest addresses
    uint32_t left, flags;  // items left of the flag byte, and their flags, next one in bit 7
};
/// Unpacks a part of the file. The game's own loop goes on from there: it does the
/// last items and lets interrupts in between the parts.
Unpacking unpack_part(uint8_t* ram, Unpacking at, uint32_t end);

// ---- Maniac (difficulty.cpp)

/// The difficulty as the fog of war knows it: Maniac has the fog of Hard.
uint32_t fog_difficulty(uint32_t difficulty);
/// The difficulty for what finishing the game unlocks: Maniac counts as Hard.
uint32_t cleared_difficulty(uint32_t difficulty);
/// Set if the player's japan.dat has the units of Maniac. Without them there is no Maniac.
extern bool maniac_available;
/// Set if japan.dat has the Japanese voices of the movies (boot.cpp).
extern bool undub_available;
/// The last choice in the window that asks for the difficulty.
inline int32_t last_difficulty() { return maniac_available ? 3 : 2; }
/// The file with a map's units for Maniac and Easy (80041514): Maniac has its own.
uint32_t maniac_unit_file(uint8_t* ram, uint32_t name);
/// The number at guest address `at`, in a row of the experience table (801f19a0 to 801f1ce8).
uint32_t difficulty_value(const uint8_t* ram, uint32_t row, uint32_t at);
/// The window that asks for the difficulty of a new game: places four choices instead of three
/// (801dc588), draws the fourth (801dcd3c) and gives the text below it.
void difficulty_layout(Context& c);
void difficulty_draw(Context& c);
uint32_t difficulty_text(uint8_t* ram, uint32_t window, uint32_t text);

// ---- Changed memory (machine.cpp)

/// `n` bytes at guest address `ea` hold new data that the graphics may use. The game says so
/// itself: it must empty the processor's cache (DCFlushRange, DCStoreRange) after writing a
/// texture, or the GPU would not see it. The runtime says it for what it writes.
void memory_written(uint32_t ea, uint32_t n);

/// A number that changes whenever memory_written() named one of these bytes (offset into the
/// host's buffer). Take it before reading the bytes.
uint64_t memory_stamp(uint32_t at, uint32_t n);

/// The same for blocks of 64 KiB: quicker, but it also changes for neighbours. Take it before
/// memory_stamp().
uint64_t memory_stamp_blocks(uint32_t at, uint32_t n);

}  // namespace fepor
