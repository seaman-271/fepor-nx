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

}  // namespace fepor
