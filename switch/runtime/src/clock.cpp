// SPDX-License-Identifier: GPL-2.0-or-later
// Guest clock (clock.rs): nanoseconds since the first call, with a fixed speed
// factor (1x on the Switch for now; tests and traces can change it).
//
// The common case (1x speed, never changed) takes a lock-free fast path:
// now_ns() is called on every poll, from audio timing and from the VI tick.
#if defined(__linux__) && !defined(__SWITCH__)
#include <cstdio>
#include <pthread.h>
#endif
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

// ---- V32: video interrupt paced by the display queue ----
// The GameCube refreshes at 59.94 Hz and the screen at 60 Hz. The renderer
// reports how long each frame waits for the display, and the interrupt keeps
// that wait short but not zero: one finished image stays in reserve, so a frame
// that is a little late still makes its refresh. Too full: 1.5 % slower, which
// removes a whole extra image in about a second without dropping it. Too thin:
// 0.6 % faster until the reserve is back. Otherwise exactly 60 Hz.
// Movies keep the original rate: their sound does not follow this clock.
namespace {
std::atomic<uint64_t> g_movie_at{0};
std::atomic<uint64_t> g_full_at{0}, g_thin_at{0};  // last reports, now_ns() time
constexpr uint64_t kNominal = 16666667;   // 60 Hz, ns
constexpr uint64_t kSlower = 250000;      // per interrupt, ns
constexpr uint64_t kFaster = 100000;
constexpr uint64_t kLevelHold = 100000000;  // a report counts this long
}  // namespace

void display_level(int level, uint64_t ns) {  // renderer thread
    g_full_at.store(level > 0 ? ns : 0, std::memory_order_relaxed);
    g_thin_at.store(level < 0 ? ns : 0, std::memory_order_relaxed);
}

void display_movie(uint64_t ns) {
    g_movie_at.store(ns, std::memory_order_relaxed);
}

uint64_t display_next_vi(uint64_t at, uint64_t period) {  // guest thread only
    auto recent = [at](const std::atomic<uint64_t>& t, uint64_t hold) {
        const uint64_t v = t.load(std::memory_order_relaxed);
        return v != 0 && at < v + hold;
    };
    if (recent(g_movie_at, 1000000000)) return at + period;
    if (recent(g_full_at, kLevelHold)) return at + kNominal + kSlower;
    if (recent(g_thin_at, kLevelHold)) return at + kNominal - kFaster;
    return at + kNominal;
}

void log_thread_core(const char* name) {
#ifdef __SWITCH__
    s32 ideal = -1;
    u64 mask = 0;
    const Result rc = svcGetThreadCoreMask(&ideal, &mask, CUR_THREAD_HANDLE);
    s32 prio = -1;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    log_printf("threads-v7: %s on core %u, ideal %d, affinity 0x%llx, priority 0x%x (rc 0x%x)\n", name,
               (unsigned)svcGetCurrentProcessorNumber(), (int)ideal, (unsigned long long)mask, (unsigned)prio,
               (unsigned)rc);
#else
    (void)name;
#endif
}

void pin_thread(const char* name, int core, int prio) {
#ifdef __SWITCH__
    // Threads created with the default core all start on core 0 at priority
    // 0x3b, where the kernel time-slices them (the V7 log: guest, GX worker,
    // audio and input on core 0). Give the guest a core of its own.
    const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1ull << core);
    if (R_FAILED(rc)) log_printf("threads-v8: %s pin to core %d failed (rc 0x%x)\n", name, core, (unsigned)rc);
    if (prio >= 0) {
        const Result prc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio);
        if (R_FAILED(prc)) log_printf("threads-v8: %s priority 0x%x failed (rc 0x%x)\n", name, prio, (unsigned)prc);
    }
    // The kernel moves the thread when its mask excludes the current core;
    // yield once so the log below reports where it now runs.
    svcSleepThread(-1);
#else
    (void)core;
    (void)prio;
#if defined(__linux__)
    char short_name[16];
    std::snprintf(short_name, sizeof short_name, "%s", name);
    pthread_setname_np(pthread_self(), short_name);  // PC: lets the profiler find the thread
#endif
#endif
    log_thread_core(name);
}

}  // namespace fepor::rt
