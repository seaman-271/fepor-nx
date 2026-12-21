// SPDX-License-Identifier: GPL-2.0-or-later
#include "input.h"

#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>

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

// Switch HID buttons to GameCube buttons. Face buttons keep their labels:
// A=A, B=B, X=X, Y=Y. Plus=START. Shoulders: ZL/L=L, ZR=R, R=Z. The D-pad
// maps to the GameCube D-pad; the sticks map to the main stick and C stick.
uint16_t map_buttons(u64 b) {
    uint16_t g = 0;
    if (b & HidNpadButton_A) g |= kGcA;
    if (b & HidNpadButton_B) g |= kGcB;
    if (b & HidNpadButton_X) g |= kGcX;
    if (b & HidNpadButton_Y) g |= kGcY;
    if (b & HidNpadButton_Plus) g |= kGcStart;
    if (b & (HidNpadButton_ZL | HidNpadButton_L)) g |= kGcL;
    if (b & HidNpadButton_ZR) g |= kGcR;
    if (b & HidNpadButton_R) g |= kGcZ;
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
    return (uint64_t)p.buttons | ((uint64_t)p.sx << 16) | ((uint64_t)p.sy << 24) |
           ((uint64_t)p.cx << 32) | ((uint64_t)p.cy << 40) | ((uint64_t)p.lt << 48) |
           ((uint64_t)p.rt << 56);
}

}  // namespace

struct Input::Impl {
    std::atomic<bool> running{false};
    std::thread thread;

    void run() {
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        PadState pad;
        padInitializeDefault(&pad);

        uint64_t last_packed = ~0ull;
        uint64_t last_hid = 0;
        uint16_t last_gc = 0xFFFF;
        uint64_t last_hid_tick = 0;
        u64 prev_buttons = 0;
        uint16_t stable_buttons = 0;  // debounced GC button mask sent to the guest
        uint16_t pending_buttons = 0;
        uint64_t pending_tick = 0;
        bool has_pending = false;

        while (running.load(std::memory_order_relaxed)) {
            padUpdate(&pad);
            const u64 b = padGetButtons(&pad);
            const u64 tick = armGetSystemTick();

            const u64 pressed = b & ~prev_buttons;
            prev_buttons = b;

            MenuState& ms = menu_state();
            bool menu_changed = false;
            if (pressed & HidNpadButton_Minus) {
                ms.open.store(!ms.open.load(std::memory_order_relaxed), std::memory_order_relaxed);
                menu_changed = true;
                fepor::rt::log_printf("menu: %s\n", ms.open.load() ? "open" : "closed");
            }
            const bool menu_open = ms.open.load(std::memory_order_relaxed);
            if (menu_open) {
                if (pressed & (HidNpadButton_Left | HidNpadButton_Right)) {
                    const int dir = (pressed & HidNpadButton_Right) ? 1 : -1;
                    int r = ms.resolution.load(std::memory_order_relaxed);
                    r = (r + dir + 3) % 3;
                    ms.resolution.store(r, std::memory_order_relaxed);
                    fepor::rt::log_printf("menu: resolution = %s\n", resolution_label(r));
                    menu_changed = true;
                }
            }
            if (menu_changed) ms.revision.fetch_add(1, std::memory_order_relaxed);

            // A Switch press can be reported as two short transitions around
            // the same tap; the guest SI port latches the pad once per 60 Hz
            // video field, so a short release bounce would read as two
            // presses. Only forward a button change that holds for 8 ms (a
            // real press or release outlasts that). The sticks are not
            // delayed. While the settings menu is open the game gets neutral.
            uint16_t g = map_buttons(b);
            if (menu_open) {
                g = 0;
                stable_buttons = 0;
                has_pending = false;
            } else if (g == stable_buttons) {
                has_pending = false;
            } else if (!has_pending || g != pending_buttons) {
                pending_buttons = g;
                pending_tick = tick;
                has_pending = true;
            } else if (armTicksToNs(tick - pending_tick) >= 8000000ull) {
                stable_buttons = g;
                has_pending = false;
            }

            const HidAnalogStickState l = padGetStickPos(&pad, 0);
            const HidAnalogStickState r = padGetStickPos(&pad, 1);
            fepor::rt::PadState ps;
            if (!menu_open) {
                ps.buttons = stable_buttons;
                ps.sx = axis(l.x);
                ps.sy = axis(l.y);
                ps.cx = axis(r.x);
                ps.cy = axis(r.y);
                if (stable_buttons & kGcL) ps.lt = 255;
                if (stable_buttons & kGcR) ps.rt = 255;
            }

            const uint64_t packed = pack(ps);
            if (packed != last_packed) {
                if (b != last_hid) {
                    fepor::rt::log_printf("input raw: hid %016llx (+%llu ms)\n",
                                          (unsigned long long)b,
                                          (unsigned long long)armTicksToNs(tick - last_hid_tick) / 1000000ull);
                    last_hid = b;
                    last_hid_tick = tick;
                }
                if (!menu_open && stable_buttons != last_gc) {
                    fepor::rt::log_printf("input: hid %016llx -> gc %04x\n", (unsigned long long)b,
                                          (unsigned)stable_buttons);
                    last_gc = stable_buttons;
                }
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
