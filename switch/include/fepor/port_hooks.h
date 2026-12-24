// SPDX-License-Identifier: GPL-2.0-or-later
// What the generated game code (GFEE01) calls in the port, see port_edits.txt.
#pragma once

#include "fepor/ppc.h"

namespace fepor {

// ---- Enemy range (enemy_range.cpp)

void enemy_ranges_draw(Context& c);  // when the map draws the area of marked enemies (80049e24)
void enemy_ranges_changed();         // when the game has updated its map of units (8002297c)

// ---- Waiting (intr.cpp)

/// Called by the game's idle thread (800b50e4), which never stops: sleep a moment
/// when the whole game waits, instead of keeping the CPU busy.
void rest(const Context& c);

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
