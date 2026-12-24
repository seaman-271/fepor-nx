// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/enemy_range.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"

namespace {
using fepor::Context;

// The game's functions and data.
constexpr uint32_t kFindReach = 0x800aacdcu;   // (unit): where it can go and what it can attack
constexpr uint32_t kDrawMarks = 0x80049e24u;   // draws the area of marked enemies
constexpr uint32_t kLoadPicture = 0x80222c50u;  // (texture object, texture map)
constexpr uint32_t kBeginDraw = 0x80220decu;    // (shape, vertex format, number of vertices)
constexpr uint32_t kPlaySound = 0x801475fcu;   // (name, volume)
constexpr uint32_t kSelected = 0x802691c4u;    // "SFX_SYS_ENEMY_UNIT_SELECT1"
constexpr uint32_t kCancelled = 0x802691f4u;   // "SFX_SYS_ENEMY_UNIT_CANCEL1"
constexpr uint32_t kAllUnmarked = 0x8002946cu;  // where B on a free tile has unmarked every enemy
constexpr uint32_t kTasks = 0x802a66d8u;       // the game's tasks; each starts with its script
constexpr uint32_t kTaskCount = 256, kTaskSize = 0x70;
constexpr uint32_t kEventScript = 0x8028d4f8u;  // of the task "E_Event", there while a scene plays
constexpr uint32_t kMap = 0x802ca518u;         // width, height, then several maps of 64 x 64
constexpr uint32_t kMapBytes = 0x24f00;
constexpr uint32_t kUnitAt = 13;               // bytes: number of the unit on a tile that can be seen
constexpr uint32_t kInSight = 0x200d;          // bytes: not 0 when a unit of the player sees the tile
constexpr uint32_t kAttack = 0x10000 - 15986;  // int16: not 0 when it can be attacked
constexpr uint32_t kOutside = 0x10000 - 7794;  // bytes: not 0 beyond the edge of the map
constexpr uint32_t kMarks = 0x1218e;           // uint16: kMarked, and the sides that get an outline
constexpr uint16_t kMarked = 0x2000, kUp = 0x80, kDown = 0x40, kRight = 0x20, kLeft = 0x10;
constexpr uint32_t kHeights = 0x1c2d8;         // int16: of the four corners of a tile
constexpr uint32_t kHeightStep = 0x1c2d4;      // float
constexpr uint32_t kEnemies = 0x802ca270u;     // first unit of the list
constexpr uint32_t kSide = 0x80330719u;        // whose turn it is, 0: the player's
constexpr uint32_t kFog = 0xffff84e9u;         // from r13, byte: 1 or 2 on maps with fog

// Offsets in a unit.
constexpr uint32_t kNext = 388, kNumber = 408, kX = 414, kY = 415, kState = 416;
constexpr uint32_t kMarkedByA = 0x800;   // state bit: the player has marked this enemy
constexpr uint32_t kGone = 0x010000dcu;  // state bits: dead, carried, not on the map

constexpr int kEdge = 64;
constexpr uint64_t kBudgetNs = 2'000'000;       // per frame, to find out what the enemies reach
constexpr uint64_t kPressNs = 300'000'000;      // a press made while no map was shown is forgotten

std::atomic<uint64_t> g_pressed{0};

// The rest belongs to the game's thread.
bool g_on = false, g_stale = true, g_ready = false, g_cancelled = false;
std::vector<uint32_t> g_waiting;                  // units still to be looked at
bool g_drawing = false;
bool g_visible = false;                           // drawn in the last frame of the map
bool g_found[kEdge * kEdge], g_shown[kEdge * kEdge];
uint16_t g_marks[kEdge * kEdge];                  // g_shown as the game would mark it
bool g_listed[256], g_marked[256];                // the enemies, by number

uint32_t at(uint32_t ea) { return ea & 0x01ffffffu; }
uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Everything the calls below may change, put back at the end.
class Borrowed {
public:
    // The part of the map's data that will be written over.
    Borrowed(Context& c, uint32_t first, uint32_t bytes) : c_(c), saved_(c), data_(c.ram + at(kMap) + first) {
        static std::vector<uint8_t> copy;
        copy.assign(data_, data_ + bytes);
        copy_ = &copy;
        c.r[1] = (c.r[1] - 0x100u) & ~31u;
    }
    ~Borrowed() {
        std::memcpy(data_, copy_->data(), copy_->size());
        c_ = saved_;
    }
    void call(uint32_t function, std::initializer_list<uint32_t> arguments) {
        const uint32_t stack = c_.r[1];
        std::copy(arguments.begin(), arguments.end(), c_.r + 3);
        c_.lr = saved_.lr;
        fepor_lookup(saved_.lr, function)(c_);
        c_.r[1] = stack;
        c_.r[2] = saved_.r[2];
        c_.r[13] = saved_.r[13];
    }

private:
    Context& c_;
    const Context saved_;
    uint8_t* const data_;
    const std::vector<uint8_t>* copy_;
};

void list_enemies(const uint8_t* ram) {
    g_waiting.clear();
    std::memset(g_found, 0, sizeof g_found);
    std::memset(g_listed, 0, sizeof g_listed);
    uint32_t unit = u32(ram + at(kEnemies));
    for (int n = 0; unit && n < 160; n++) {
        const uint8_t* u = ram + at(unit);
        const uint8_t x = u[kX], y = u[kY];
        // Enemies in the fog are not on the map of units and stay hidden.
        if (!(u32(u + kState) & kGone) && x < kEdge && y < kEdge &&
            ram[at(kMap) + kUnitAt + y * kEdge + x] == u[kNumber]) {
            g_waiting.push_back(unit);
            g_listed[u[kNumber]] = true;
        }
        unit = u32(u + kNext);
    }
}

void look_at_enemies(Context& c) {
    const uint64_t start = fepor::rt::now_ns();
    Borrowed game(c, 0, kMapBytes);
    const uint8_t* map = c.ram + at(kMap);
    const uint8_t* attack = map + kAttack;
    uint64_t now = start, longest = 0;
    do {
        const uint64_t before = now;
        game.call(kFindReach, {g_waiting.back()});
        g_waiting.pop_back();
        for (int i = 0; i < kEdge * kEdge; i++)
            if ((attack[2 * i] | attack[2 * i + 1]) && !map[kOutside + i]) g_found[i] = true;
        now = fepor::rt::now_ns();
        longest = std::max(longest, now - before);
    } while (!g_waiting.empty() && now - start + longest < kBudgetNs);  // only if the next one fits
}

bool scene_plays(const uint8_t* ram) {
    for (uint32_t i = 0; i < kTaskCount; i++)
        if (u32(ram + at(kTasks) + i * kTaskSize) == kEventScript) return true;
    return false;
}

void play(Context& c, uint32_t sound) { Borrowed(c, 0, 0).call(kPlaySound, {sound, 100}); }

// Every tile in reach, with outlines, as the game does it for marked enemies (8001f140).
void mark_tiles(Context& c) {
    const uint8_t* const map = c.ram + at(kMap);
    const int w = std::min<int>(u32(map), kEdge), h = std::min<int>(u32(map + 4), kEdge);
    const bool* const marked = g_shown;
    const uint8_t fog = c.ram[at(c.r[13] + kFog)];
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int i = y * kEdge + x;
            uint16_t v = 0;
            if (marked[i] && ((fog != 1 && fog != 2) || map[kInSight + i])) {
                v = kMarked;
                if (y > 0 && !marked[i - kEdge]) v |= kUp;
                if (y < h - 1 && !marked[i + kEdge]) v |= kDown;
                if (x < w - 1 && !marked[i + 1]) v |= kRight;
                if (x > 0 && !marked[i - 1]) v |= kLeft;
            }
            g_marks[i] = v;
        }
}
}  // namespace

void fepor::rt::enemy_ranges_toggle() { g_pressed.store(now_ns(), std::memory_order_relaxed); }

void fepor::rt::enemy_ranges_forget() {
    g_stale = true;
    g_ready = false;
    g_waiting.clear();
}

void fepor::enemy_ranges_changed(const Context& c) {
    g_stale = true;
    if (c.lr == kAllUnmarked && g_on) {
        g_on = false;
        g_cancelled = true;
    }
}

bool fepor::enemy_ranges_draw(Context& c) {
    if (g_drawing) return false;  // called from below
    g_visible = false;
    if (g_cancelled) {
        g_cancelled = false;
        play(c, kCancelled);
    }
    const uint64_t pressed = g_pressed.load(std::memory_order_relaxed);
    if (!pressed && !g_on) return false;
    const bool scene = scene_plays(c.ram);
    if (pressed) {
        g_pressed.store(0, std::memory_order_relaxed);
        if (!scene && c.ram[at(kSide)] == 0 && rt::now_ns() - pressed < kPressNs) {
            g_on = !g_on;
            g_stale = true;
            g_ready = false;
            play(c, g_on ? kSelected : kCancelled);
        }
    }
    if (!g_on || scene) return false;
    if (g_stale) {
        g_stale = false;
        list_enemies(c.ram);
    }
    if (!g_waiting.empty()) {
        look_at_enemies(c);
        if (g_waiting.empty()) {
            std::memcpy(g_shown, g_found, sizeof g_shown);
            std::memcpy(g_marked, g_listed, sizeof g_marked);
            g_ready = true;
        }
    }
    if (!g_ready) return false;
    g_visible = true;
    {
        Borrowed game(c, 0, 0);
        mark_tiles(c);
        g_drawing = true;
        game.call(kDrawMarks, {});
        g_drawing = false;
    }
    return false;  // the game goes on with the enemies the player has marked: darker, on top of the rest
}

// The game draws every tile by itself, loading its picture again and asking for four heights:
// hundreds of draws and state changes per frame. The tiles do not overlap, so the order is free.
bool fepor::marked_tiles_draw(Context& c, uint32_t pictures) {
    constexpr uint32_t kQuads = 0x80;
    constexpr uint32_t kMostTiles = 128;  // in one draw
    const uint8_t* const map = c.ram + at(kMap);
    const int w = std::min<int>(u32(map), kEdge), h = std::min<int>(u32(map + 4), kEdge);
    const float step = std::bit_cast<float>(u32(map + kHeightStep));
    static uint16_t tiles[16][kEdge * kEdge];
    uint32_t count[16] = {};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int i = y * kEdge + x;
            const uint8_t* const mark = map + kMarks + 2 * i;
            const uint32_t v = g_drawing ? g_marks[i] : uint32_t(mark[0] << 8 | mark[1]);
            const uint32_t sides = v >> 4 & 15;
            if (v & kMarked) tiles[sides][count[sides]++] = uint16_t(i);
        }
    Borrowed game(c, 0, 0);
    for (uint32_t sides = 0; sides < 16; sides++) {
        if (!count[sides]) continue;
        game.call(kLoadPicture, {pictures + sides * 32, 0});
        for (uint32_t first = 0; first < count[sides]; first += kMostTiles) {
            const uint32_t n = std::min(kMostTiles, count[sides] - first);
            game.call(kBeginDraw, {kQuads, 0, n * 4});
            for (uint32_t k = first; k < first + n; k++) {
                const uint32_t i = tiles[sides][k];
                // This order splits an uneven tile along the same diagonal as the game's strip.
                for (const uint32_t corner : {1u, 3u, 2u, 0u}) {
                    const uint32_t right = corner & 1, down = corner >> 1;
                    const uint8_t* const p = map + kHeights + 2 * (4 * i + corner);
                    fepor_fifo_push(std::bit_cast<uint32_t>(float(i % kEdge + right)), 4);
                    fepor_fifo_push(std::bit_cast<uint32_t>(float(i / kEdge + down)), 4);
                    fepor_fifo_push(std::bit_cast<uint32_t>(step * float(int16_t(p[0] << 8 | p[1]))), 4);
                    fepor_fifo_push(right, 1);
                    fepor_fifo_push(down, 1);
                }
            }
        }
    }
    return true;
}

uint32_t fepor::enemy_range_mark(const uint8_t* ram, uint32_t unit) {
    return g_visible && g_marked[ram[at(unit) + kNumber]] ? kMarkedByA : 0;
}
