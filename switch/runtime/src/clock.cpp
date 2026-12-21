// SPDX-License-Identifier: GPL-2.0-or-later
// Guest clock (clock.rs): nanoseconds since the first call, with a fixed speed
// factor (1x on the Switch for now; tests and traces can change it).
//
// The common case (1x speed, never changed) takes a lock-free fast path:
// now_ns() is called on every poll, from audio timing and from the VI tick.
#include <atomic>
#include <chrono>
#include <mutex>

#include "fepor/rt.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace fepor::rt {
namespace {

using Clock = std::chrono::steady_clock;

#ifdef __SWITCH__
// 19.2 MHz system tick on the console: cheaper than clock_gettime in the poll path.
inline uint64_t raw_ns() {
    static const uint64_t freq = armGetSystemTickFreq() ? armGetSystemTickFreq() : 19200000ull;
    static const uint64_t epoch = armGetSystemTick();
    const uint64_t t = armGetSystemTick() - epoch;
    // 1e9 / 19.2e6 = 625 / 12 exactly; the compiler turns /12 into a multiply.
    if (__builtin_expect(freq == 19200000ull, 1)) return t * 625ull / 12ull;
    return (t / freq) * 1000000000ull + (t % freq) * 1000000000ull / freq;
}
#else
inline uint64_t raw_ns() {
    static const Clock::time_point epoch = Clock::now();
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - epoch).count();
}
#endif

struct State {
    bool started = false;
    int milli = 1000;
    uint64_t guest_ns = 0;
    uint64_t seg_raw = 0;
    int seg_milli = 1000;
};

State& state() {
    static State s;
    return s;
}

// Set once any test/trace changes the base time or the speed.
std::atomic<bool> g_legacy{false};

// Legacy time shares the fast path's origin (raw 0 = first call): switching to
// the legacy path mid-run must not jump the clock back to zero.
void ensure_started(State& s) {
    if (!s.started) {
        s.started = true;
        s.seg_raw = 0;
        s.seg_milli = s.milli;
        s.guest_ns = 0;
    }
}

std::mutex& clock_mutex() {
    static std::mutex mu;
    return mu;
}

}  // namespace

uint64_t profile_ns() {
    return raw_ns();
}

uint64_t now_ns() {
    if (__builtin_expect(!g_legacy.load(std::memory_order_relaxed), 1)) return raw_ns();
    std::lock_guard<std::mutex> lock(clock_mutex());
    State& s = state();
    ensure_started(s);
    const uint64_t raw = raw_ns();
    const int milli = s.milli;
    if (s.seg_milli != milli) {
        s.guest_ns += (raw - s.seg_raw) * (uint64_t)s.seg_milli / 1000;
        s.seg_raw = raw;
        s.seg_milli = milli;
    }
    return s.guest_ns + (raw - s.seg_raw) * (uint64_t)milli / 1000;
}

void set_clock_ns(uint64_t ns) {
    g_legacy.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(clock_mutex());
    State& s = state();
    ensure_started(s);
    s.seg_raw = raw_ns();
    s.guest_ns = ns;
    s.seg_milli = s.milli;
}

int clock_milli() {
    std::lock_guard<std::mutex> lock(clock_mutex());
    return state().milli;
}

void clock_set_milli(int milli) {
    g_legacy.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(clock_mutex());
    State& s = state();
    ensure_started(s);
    // Fold the elapsed time into guest_ns at the old speed before changing it.
    const uint64_t raw = raw_ns();
    s.guest_ns += (raw - s.seg_raw) * (uint64_t)s.seg_milli / 1000;
    s.seg_raw = raw;
    s.seg_milli = milli;
    s.milli = milli;
}

}  // namespace fepor::rt
