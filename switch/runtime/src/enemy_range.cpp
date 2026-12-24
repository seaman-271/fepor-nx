// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/enemy_range.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"

namespace {
using fepor::Context;

// The game's functions and data.
constexpr uint32_t kFindReach = 0x800aacdcu;   // (unit): where it can go and what it can attack
constexpr uint32_t kDrawTiles = 0x8004a2ecu;   // (task): draws the result of that
constexpr uint32_t kSetBlend = 0x802245d8u;    // GXSetBlendMode
constexpr uint32_t kBegin = 0x80220decu;       // GXBegin
constexpr uint32_t kMap = 0x802ca518u;         // width, height, then several maps of 64 x 64
constexpr uint32_t kMapBytes = 0x24f00;
constexpr uint32_t kUnitAt = 13;               // bytes: number of the unit on a tile that can be seen
constexpr uint32_t kSteps = 24846;             // int16: movement used to get to a tile, -1 out of reach
constexpr uint32_t kAttack = 0x10000 - 15986;  // int16: not 0 when it can be attacked
constexpr uint32_t kOutside = 0x10000 - 7794;  // bytes: not 0 beyond the edge of the map
constexpr uint32_t kHeightScale = 0x20000 - 15660;  // float
constexpr uint32_t kHeights = 0x20000 - 15656;      // int16, four corners for every tile
constexpr uint32_t kEnemies = 0x802ca270u;     // first unit of the list
constexpr uint32_t kSide = 0x80330719u;        // whose turn it is, 0: the player's

// Offsets in a unit.
constexpr uint32_t kNext = 388, kNumber = 408, kX = 414, kY = 415, kState = 416;
constexpr uint32_t kGone = 0x010000dcu;  // state bits: dead, carried, not on the map

constexpr uint32_t kTask = 0x40;  // on the stack: room for a task
constexpr int kEdge = 64;
constexpr uint32_t kGridBytes = kEdge * kEdge * 2;  // of one int16 map
constexpr int kLevels = 4;
constexpr uint64_t kBudgetNs = 2'000'000;       // per frame, to find out what the enemies reach
constexpr uint64_t kPressNs = 300'000'000;      // a press made while no map was shown is forgotten

std::atomic<uint64_t> g_pressed{0};

// The rest belongs to the game's thread.
bool g_on = false, g_stale = true, g_ready = false;
std::vector<uint32_t> g_waiting;                  // units still to be looked at
uint8_t g_count[kEdge * kEdge], g_shown[kEdge * kEdge];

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
        // Room on the stack for a frame and the task.
        c.r[1] = (c.r[1] - 0x100u) & ~31u;
        std::memset(c.ram + at(c.r[1]), 0, 0x100);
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
    std::memset(g_count, 0, sizeof g_count);
    uint32_t unit = u32(ram + at(kEnemies));
    for (int n = 0; unit && n < 160; n++) {
        const uint8_t* u = ram + at(unit);
        const uint8_t x = u[kX], y = u[kY];
        // Enemies in the fog are not on the map of units and stay hidden.
        if (!(u32(u + kState) & kGone) && x < kEdge && y < kEdge &&
            ram[at(kMap) + kUnitAt + y * kEdge + x] == u[kNumber])
            g_waiting.push_back(unit);
        unit = u32(u + kNext);
    }
}

void look_at_enemies(Context& c) {
    const uint64_t start = fepor::rt::now_ns();
    Borrowed game(c, 0, kMapBytes);
    const uint8_t* attack = c.ram + at(kMap) + kAttack;
    do {
        game.call(kFindReach, {g_waiting.back()});
        g_waiting.pop_back();
        for (int i = 0; i < kEdge * kEdge; i++)
            if ((attack[2 * i] | attack[2 * i + 1]) && g_count[i] < 255) g_count[i]++;
    } while (!g_waiting.empty() && fepor::rt::now_ns() - start < kBudgetNs);
}

void put_float(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, 4);
    fepor_fifo_push(bits, 4);
}

// The game's tiles, but laid over the ground like glass where the game adds light:
// so that more enemies can mean a darker red.
void draw_tiles(Context& c, Borrowed& game) {
    const uint8_t* ram = c.ram + at(kMap);
    const int w = std::min<int>(u32(ram), kEdge), h = std::min<int>(u32(ram + 4), kEdge);
    const auto visible = [&](int x, int y) {
        const int i = y * kEdge + x;
        return g_shown[i] != 0 && ram[kOutside + i] == 0;
    };
    uint32_t tiles = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) tiles += visible(x, y);
    if (!tiles) return;

    // With nothing to show, the game's function only sets everything up for tiles.
    std::memset(c.ram + at(kMap) + kSteps, 0xff, kGridBytes);
    std::memset(c.ram + at(kMap) + kAttack, 0, kGridBytes);
    game.call(kDrawTiles, {c.r[1] + kTask});
    game.call(kSetBlend, {1, 4, 5, 0});              // source alpha, 1 - source alpha
    game.call(kBegin, {0x80, 0, tiles * 4});         // quads

    static constexpr uint32_t kColours[kLevels][3] = {  // RGBA: bright corner, the other two, dark corner
        {0xf0503c78, 0xdc322878, 0xc81e1978},
        {0xc8191996, 0xaf0c1296, 0x9b050c96},
        {0x960612b4, 0x7d000ab4, 0x690008b4},
        {0x5f000ccd, 0x46000acd, 0x320008cd},
    };
    float scale;
    const uint32_t scaleBits = u32(ram + kHeightScale);
    std::memcpy(&scale, &scaleBits, 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (!visible(x, y)) continue;
            const int i = y * kEdge + x;
            const auto& colour = kColours[std::min<int>(g_shown[i], kLevels) - 1];
            for (const int corner : {0, 1, 3, 2}) {
                const uint8_t* height = ram + kHeights + 2 * (4 * i + corner);
                put_float(float(x + (corner & 1)));
                put_float(float(y + (corner >> 1)));
                put_float(float(int16_t(height[0] << 8 | height[1])) * scale);
                fepor_fifo_push(colour[corner == 0 ? 0 : corner == 3 ? 2 : 1], 4);
            }
        }
}
}  // namespace

void fepor::rt::enemy_ranges_toggle() { g_pressed.store(now_ns(), std::memory_order_relaxed); }

void fepor::enemy_ranges_changed() { g_stale = true; }

void fepor::enemy_ranges_draw(Context& c) {
    if (const uint64_t pressed = g_pressed.load(std::memory_order_relaxed)) {
        g_pressed.store(0, std::memory_order_relaxed);
        if (rt::now_ns() - pressed < kPressNs) {
            g_on = !g_on;
            g_stale = true;
            g_ready = false;
        }
    }
    if (!g_on || c.ram[at(kSide)] != 0) return;
    if (g_stale) {
        g_stale = false;
        list_enemies(c.ram);
    }
    if (!g_waiting.empty()) {
        look_at_enemies(c);
        if (g_waiting.empty()) {
            std::memcpy(g_shown, g_count, sizeof g_shown);
            g_ready = true;
        }
    }
    if (!g_ready) return;
    Borrowed game(c, kSteps, kAttack + kGridBytes - kSteps);
    draw_tiles(c, game);
}
