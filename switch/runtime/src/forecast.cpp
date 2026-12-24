// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/forecast.h"

#include <algorithm>
#include <atomic>

#include "fepor/rt.h"

namespace {
constexpr uint32_t kBattle = 0x80330eacu;      // the game's battle data
constexpr uint32_t kExhibition = 0x80367878u;  // nonzero: a staged battle with its own data

// Offsets in the battle data. It starts with two fighters; the attacker comes first.
constexpr uint32_t kFighterSize = 736;
constexpr uint32_t kFlags = 3244;
constexpr uint32_t kFlagNoFollowUps = 0x200;
constexpr uint32_t kFlagAttackerLeft = 0x20000000;

// Offsets in a fighter. Two-byte numbers unless noted.
constexpr uint32_t kStatus = 420;  // 2 bytes of status effect bits
constexpr uint32_t kWeapon = 644;  // address of the weapon's record
constexpr uint32_t kAttack = 664;
constexpr uint32_t kDefence = 666;
constexpr uint32_t kSpeed = 668;
constexpr uint32_t kHit = 674;
constexpr uint32_t kCrit = 680;
constexpr uint32_t kCanAttack = 712;  // 1 byte, above 0: the weapon reaches the other fighter

// Offset in a weapon's record.
constexpr uint32_t kWeaponTraits = 60;
constexpr uint32_t kTraitStrikesTwice = 0x20;

constexpr int kFollowUpSpeed = 4;  // a fighter this much faster attacks twice

// Per fighter: hit, damage, crit (8 bits each), strikes (3 bits: 0, 1, 2 or 4). Bits
// 27-31: fight counter. Bit 63: valid.
std::atomic<uint64_t> g_forecast{0};
uint64_t g_shown = 0;  // renderer only

uint32_t at(uint32_t ea) { return ea & 0x01ffffffu; }
int s16(const uint8_t* p) { return (int16_t)(p[0] << 8 | p[1]); }
uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

uint64_t side(const uint8_t* ram, const uint8_t* me, const uint8_t* foe, bool followUps) {
    const auto byte = [](int v) { return (uint64_t)std::clamp(v, 0, 255); };
    const bool weapon = (int8_t)me[kCanAttack] > 0 && u32(me + kWeapon) != 0;
    const bool able = (me[kStatus + 1] >> 7 | (me[kStatus] & 3) << 1) == 0 && (me[kStatus + 1] & 7) == 0;
    // Counted as the map's forecast does (GFEE01 801a44ac).
    uint32_t strikes = weapon && able;
    if (strikes) {
        const uint8_t* item = ram + at(u32(me + kWeapon));
        if (u32(item + kWeaponTraits) & kTraitStrikesTwice) strikes *= 2;
        if (followUps && s16(me + kSpeed) >= s16(foe + kSpeed) + kFollowUpSpeed) strikes *= 2;
    }
    return byte(s16(me + kHit)) | byte(s16(me + kAttack) - s16(foe + kDefence)) << 8 | byte(s16(me + kCrit)) << 16 |
           (uint64_t)strikes << 24;
}

fepor::rt::ForecastSide unpack(uint64_t v) {
    return {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24 & 7)};
}
}  // namespace

void fepor::battle_forecast(const uint8_t* ram, uint32_t battle) {
    if (battle != kBattle) return;
    const uint8_t* attacker = ram + at(battle);
    const uint8_t* defender = attacker + kFighterSize;
    static uint32_t fights = 0;  // one guest thread at a time
    const bool followUps = (u32(attacker + kFlags) & kFlagNoFollowUps) == 0;
    g_forecast.store(1ull << 63 | (uint64_t)(++fights & 0x1f) << 27 | side(ram, attacker, defender, followUps) |
                         side(ram, defender, attacker, followUps) << 32,
                     std::memory_order_release);
}

bool fepor::rt::forecast(Forecast& out) {
    const uint64_t v = g_forecast.load(std::memory_order_acquire);
    const uint8_t* ram = machine().ram_ptr();
    if (!(v >> 63) || ram[at(kExhibition)]) return false;
    const ForecastSide attacker = unpack(v), defender = unpack(v >> 32);
    const bool attackerLeft = (u32(ram + at(kBattle + kFlags)) & kFlagAttackerLeft) != 0;
    out.left = attackerLeft ? attacker : defender;
    out.right = attackerLeft ? defender : attacker;
    g_shown = v;
    return true;
}

uint64_t fepor::rt::forecast_state() { return g_forecast.load(std::memory_order_acquire); }
void fepor::rt::forecast_restore(uint64_t state) { g_forecast.store(state, std::memory_order_release); }

void fepor::rt::forecast_done() {
    // A fight worked out in the meantime keeps its numbers.
    if (g_shown) g_forecast.compare_exchange_strong(g_shown, 0, std::memory_order_acq_rel);
    g_shown = 0;
}
