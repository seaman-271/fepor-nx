// SPDX-License-Identifier: GPL-2.0-or-later
#include "input.h"

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <thread>

#include "controls.h"
#include "fepor/enemy_range.h"
#include "fepor/rt.h"
#include "menu.h"

namespace fepor_nx {
namespace {

// GameCube controller button bits (switch/runtime/src/si.cpp).
constexpr uint16_t kGcLeft = 0x0001;
constexpr uint16_t kGcRight = 0x0002;
constexpr uint16_t kGcDown = 0x0004;
constexpr uint16_t kGcUp = 0x0008;
constexpr uint16_t kGcZ = 0x0010;
constexpr uint16_t kGcR = 0x0020;
constexpr uint16_t kGcL = 0x0040;
constexpr uint16_t kGcA = 0x0100;
constexpr uint16_t kGcB = 0x0200;
constexpr uint16_t kGcX = 0x0400;
constexpr uint16_t kGcY = 0x0800;
constexpr uint16_t kGcStart = 0x1000;

// The buttons of controls.h: kSwitchButtons and GcButton.
constexpr u64 kSwitchBits[] = {HidNpadButton_A,    HidNpadButton_B,      HidNpadButton_X,     HidNpadButton_Y,
                               HidNpadButton_L,    HidNpadButton_R,      HidNpadButton_ZL,    HidNpadButton_ZR,
                               HidNpadButton_Plus, HidNpadButton_StickL, HidNpadButton_StickR};
static_assert(std::size(kSwitchBits) == kSwitchButtonCount);
constexpr uint16_t kGcBits[kPadButtons] = {kGcA, kGcB, kGcX, kGcY, kGcZ, kGcL, kGcR, kGcStart, 0};

// Switch buttons to GameCube buttons, as chosen in the Controls tab. The D-pad
// maps to the GameCube D-pad; the sticks map to the main stick and C stick.
uint16_t map_buttons(u64 b) {
    uint16_t g = 0;
    for (int i = 0; i < kPadButtons; i++)
        if (b & kSwitchBits[controls().button[i].load(std::memory_order_relaxed)]) g |= kGcBits[i];
    if (b & HidNpadButton_Left) g |= kGcLeft;
    if (b & HidNpadButton_Right) g |= kGcRight;
    if (b & HidNpadButton_Down) g |= kGcDown;
    if (b & HidNpadButton_Up) g |= kGcUp;
    return g;
}

// HID stick coordinates are -32767..32767 with +Y up. GameCube values are
// 0..255 with 128 at rest and +Y up. The mapping is linear, no dead zone:
// the game applies its own thresholds.
uint8_t axis(int32_t v) {
    const int32_t out = 128 + v * 127 / 32767;
    return (uint8_t)std::clamp(out, 0, 255);
}

uint64_t pack(const fepor::rt::PadState& p) {
    return (uint64_t)p.buttons | ((uint64_t)p.sx << 16) | ((uint64_t)p.sy << 24) | ((uint64_t)p.cx << 32) |
           ((uint64_t)p.cy << 40) | ((uint64_t)p.lt << 48) | ((uint64_t)p.rt << 56);
}

}  // namespace

struct Input::Impl {
    std::atomic<bool> running{false};
    std::thread thread;

    void run() {
        fepor::rt::pin_thread("input", 1, -1);
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        PadState pad;
        padInitializeDefault(&pad);

        uint64_t last_packed = ~0ull;
        u64 prev_buttons = 0, suppress = 0;
        uint16_t stable_buttons = 0;
        uint64_t release_at[16]{};
        bool shown = false;     // the menu, one turn ago
        uint64_t minus_at = 0;  // tick of the Minus press being held, 0 when none

        while (running.load(std::memory_order_relaxed)) {
            padUpdate(&pad);
            const u64 rawButtons = padGetButtons(&pad);
            suppress &= rawButtons;
            u64 b = rawButtons & ~suppress;
            const u64 tick = armGetSystemTick();

            // L + R + Plus restarts the game. The three buttons then do
            // nothing until they are released.
            constexpr u64 kReset = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Plus;
            if ((b & kReset) == kReset && !menu_state().open.load()) {
                fepor::rt::log_printf("input: soft reset\n");
                fepor::rt::request_soft_reset();
                suppress = rawButtons;
                b = 0;
                stable_buttons = 0;
            }

            const u64 pressed = b & ~prev_buttons;
            prev_buttons = b;

            MenuState& ms = menu_state();
            const bool was = ms.open.load();
            const bool closed = shown && !was;  // by itself: a state was loaded
            if (closed) suppress = rawButtons;
            shown = was;
            // Minus opens the menu when held for half a second, or at once ("Open menu"
            // in the settings); one press closes it.
            if (was || !(b & HidNpadButton_Minus)) minus_at = 0;
            else if (pressed & HidNpadButton_Minus) minus_at = tick;
            const bool held = minus_at && (!ms.menuhold.load() || armTicksToNs(tick - minus_at) >= 500000000ull);
            if (held) minus_at = 0;
            const int waiting = was ? controls().waiting.load() : -1;
            if (waiting >= 0) {  // the next press is the new button
                int to = 0;
                while (to < kSwitchButtonCount && !(pressed & kSwitchBits[to])) to++;
                if (to < kSwitchButtonCount) controls().assign(waiting, to);
                if (to < kSwitchButtonCount || (pressed & HidNpadButton_Minus)) {
                    controls().waiting = -1;
                    ++ms.revision;
                }
            } else if (held || (was && (pressed & (HidNpadButton_Minus | HidNpadButton_B)))) {
                if (was && ms.confirm.load() && (pressed & HidNpadButton_B)) ms.confirm = false;
                else {
                    ms.open = !was;
                    ms.confirm = false;
                    if (was) {
                        ms.save = true;
                        suppress = rawButtons;
                    }
                }
                ++ms.revision;
            } else if (was && pressed) {
                int dy = !!(pressed & HidNpadButton_Down) - !!(pressed & HidNpadButton_Up);
                int dx = !!(pressed & HidNpadButton_Right) - !!(pressed & HidNpadButton_Left);
                const int tab = !!(pressed & HidNpadButton_R) - !!(pressed & HidNpadButton_L);
                if (tab) menu_tab(tab);
                else if (pressed & (HidNpadButton_X | HidNpadButton_Y)) menu_state_key(pressed & HidNpadButton_X);
                else menu_action(dy, dx, pressed & HidNpadButton_A);
                if (!ms.open.load()) suppress = rawButtons;  // the menu closed itself
            }
            const bool menu_open = was || closed || ms.open.load();

            // Press immediately. Debounce releases independently so a second
            // button cannot restart the first button's timer.
            fepor::rt::PadState ps{};
            if (menu_open) {
                stable_buttons = 0;
                std::fill_n(release_at, 16, uint64_t(0));
            } else {
                const uint16_t held = map_buttons(b);
                if (pressed & kSwitchBits[controls().button[kPadRange].load(std::memory_order_relaxed)])
                    fepor::rt::enemy_ranges_toggle();
                // SI latches D-pad edges. Don't stretch a release across a
                // second press or combine a reversal into two opposing bits.
                constexpr uint16_t dirs = kGcLeft | kGcRight | kGcUp | kGcDown;
                stable_buttons = (stable_buttons & ~dirs) | held;
                for (unsigned mask = stable_buttons & ~dirs; mask; mask &= mask - 1) {
                    const unsigned i = __builtin_ctz(mask);
                    const unsigned bit = 1u << i;
                    if (held & bit) release_at[i] = 0;
                    else if (!release_at[i]) release_at[i] = tick;
                    else if (armTicksToNs(tick - release_at[i]) >= 8000000ull) {
                        stable_buttons &= ~bit;
                        release_at[i] = 0;
                    }
                }
                const auto l = padGetStickPos(&pad, 0);
                const auto r = padGetStickPos(&pad, 1);
                ps.buttons = stable_buttons;
                ps.sx = axis(l.x);
                ps.sy = axis(l.y);
                ps.cx = axis(controls().flipX.load(std::memory_order_relaxed) ? -r.x : r.x);
                ps.cy = axis(controls().flipY.load(std::memory_order_relaxed) ? -r.y : r.y);
                if (stable_buttons & kGcL) ps.lt = 255;
                if (stable_buttons & kGcR) ps.rt = 255;
            }

            const uint64_t packed = pack(ps);
            if (packed != last_packed) {
                fepor::rt::machine().hw.set_pad(ps);
                last_packed = packed;
            }
            svcSleepThread(2'000'000LL);  // 500 samples per second (2 ms)
        }
    }
};

Input::Input() : impl_(std::make_unique<Impl>()) {}
Input::~Input() { stop(); }

bool Input::start() {
    if (impl_->running.exchange(true)) return true;
    impl_->thread = std::thread([this] { impl_->run(); });
    return true;
}

void Input::stop() {
    if (!impl_->running.exchange(false)) {
        if (impl_->thread.joinable()) impl_->thread.join();
        return;
    }
    if (impl_->thread.joinable()) impl_->thread.join();
}

}  // namespace fepor_nx
