// SPDX-License-Identifier: GPL-2.0-or-later
// Save states, see fepor/state.h.
//
// The guest's threads are host stacks full of generated functions, which cannot be
// stored. What they stand for can: at the moment a thread goes to sleep, all its
// registers are in its Context and in its OSContext, and its calls are on the stack in
// guest memory. So a state holds the memory, the registers and the devices. To load it,
// every thread gets a new host stack on which the original instructions finish the calls
// (interp.cpp); whatever these call runs as generated code again.
#include "fepor/state.h"

#include <chrono>
#include <cstdlib>

#include "fepor/enemy_range.h"
#include "fepor/forecast.h"
#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/state_io.h"

namespace fepor::rt {

std::atomic<int> g_state_request{0};

namespace {

enum Request { kNone, kSave, kLoad };
constexpr uint32_t kLayout = 1;  // of the guest part; other numbers cannot be loaded
constexpr int kPatienceMs = 6000;
constexpr uint64_t kCardRestNs = 700'000'000;  // the game is through with the memory card after this
constexpr uint64_t kPickyNs = 1'500'000'000;   // wait this long for the end of a frame, then take any moment
// Return addresses of the waits at the end of a frame in the game's two loops.
constexpr uint32_t kFrameEnd[2] = {0x8006e44cu, 0x8006e720u};

std::mutex g_mu;
std::condition_variable g_cv;
std::shared_ptr<SavedState> g_state;  // the one being saved or loaded
bool g_finished = false;
uint64_t g_since = 0;
unsigned g_pictures = 0;  // shown since the request to save

bool card_rests() {
    const uint64_t used = card_last_used();
    return used == 0 || profile_ns() - used > kCardRestNs;
}

/// Whether the thread waits for the display after a finished picture.
bool at_frame_end(const Context& c) {
    const Machine& m = machine();
    uint32_t sp = c.r[1];
    for (int i = 0; i < 12 && sp >= 0x80000000u && sp < 0x80000000u + kRamSize - 8; i++) {
        const uint32_t back = m.read_u32(sp + 4);
        if (back == kFrameEnd[0] || back == kFrameEnd[1]) return true;
        const uint32_t up = m.read_u32(sp);
        if (up <= sp) break;
        sp = up;
    }
    return false;
}

void finished() {
    g_state_request.store(kNone, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_finished = true;
    }
    g_cv.notify_all();
}

void put_machine(StateIo& io, std::vector<SavedThread>& threads, const std::shared_ptr<StateShot>& shot) {
    Machine& m = machine();
    uint32_t layout = kLayout;
    uint64_t timebase = m.timebase();
    io(layout, timebase);
    if (layout != kLayout) return io.fail();
    io.list(threads, 64);
    io.bytes(m.ram.data(), m.ram.size());
    io(m.cpu_sprs, m.dec_armed, m.dec_deadline);
    m.hw.state(io, shot);
    if (!io.saving()) m.timebase_offset += timebase - m.timebase();
    // What came later than the first states: older ones end before it.
    uint64_t numbers = io.saving() ? forecast_state() : 0;
    if (io.saving() || !io.at_end()) io(numbers);
    if (!io.saving()) forecast_restore(numbers);
}

/// Ask the guest and wait. False when it found no good moment; then nothing happens.
bool ask(Request what) {
    std::unique_lock<std::mutex> lk(g_mu);
    g_finished = false;
    g_since = profile_ns();
    g_pictures = 0;
    g_state_request.store(what, std::memory_order_release);
    const auto done = [] { return g_finished; };
    if (g_cv.wait_for(lk, std::chrono::milliseconds(kPatienceMs), done)) return true;
    // Take the request back, unless the guest has just taken it on.
    int expected = what;
    if (g_state_request.compare_exchange_strong(expected, kNone)) return false;
    return g_cv.wait_for(lk, std::chrono::milliseconds(kPatienceMs), done);
}
constexpr int kTaken = -1;

}  // namespace

void StateShot::finish() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        done_ = true;
    }
    cv_.notify_all();
}

bool StateShot::wait(int milliseconds) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(milliseconds), [&] { return done_; });
}

bool state_wants_picture() {
    if (__builtin_expect(g_state_request.load(std::memory_order_acquire) != kSave, 1)) return false;
    g_pictures++;
    return true;
}

std::shared_ptr<SavedState> state_save() {
    auto state = std::make_shared<SavedState>();
    state->shot = std::make_shared<StateShot>();
    // Get the memory here: the game stands still while it is filled.
    state->guest.resize(kRamSize + kAramSize + (2u << 20));
    state->guest.clear();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state = state;
    }
    const bool ok = ask(kSave);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state.reset();
    }
    return ok && state->shot->wait(kPatienceMs) ? state : nullptr;
}

StateLoad state_load(std::shared_ptr<SavedState> state) {
    uint32_t layout = 0;
    if (state->guest.size() > kRamSize + kAramSize) std::memcpy(&layout, state->guest.data(), sizeof layout);
    if (layout != kLayout) return StateLoad::Bad;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state = std::move(state);
    }
    const bool ok = ask(kLoad);
    std::lock_guard<std::mutex> lk(g_mu);
    g_state.reset();
    return ok ? StateLoad::Done : StateLoad::Busy;
}

// ---- The guest's thread

void state_try_save(const Context& c) {
    if (g_state_request.load(std::memory_order_acquire) != kSave) return;
    Machine& m = machine();
    if (!g_pictures || m.hw.disc_busy() || !card_rests()) return;
    if (!at_frame_end(c) && profile_ns() - g_since < kPickyNs) return;
    std::vector<SavedThread> threads;
    if (!sched_export(threads)) return;
    int expected = kSave;
    if (!g_state_request.compare_exchange_strong(expected, kTaken)) return;
    std::shared_ptr<SavedState> state;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        state = g_state;
    }
    const uint64_t start = profile_ns();
    StateIo io(state->guest, true, now_ns());
    put_machine(io, threads, state->shot);
    log_printf("state: saved %u threads, %zu bytes in %llu ms\n", (unsigned)threads.size(), state->guest.size(),
               (unsigned long long)((profile_ns() - start) / 1000000));
    finished();
}

void state_try_load() {
    if (g_state_request.load(std::memory_order_acquire) != kLoad || !card_rests()) return;
    int expected = kLoad;
    if (g_state_request.compare_exchange_strong(expected, kTaken)) guest_leave_for_state();
}

void state_enter() {
    std::shared_ptr<SavedState> state;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        state = g_state;
    }
    Machine& m = machine();
    m.hw.reset();  // also waits for the disc and for the graphics worker
    static std::vector<SavedThread> threads;  // this function does not return
    StateIo io(state->guest, false, now_ns());
    put_machine(io, threads, state->shot);
    if (!io.ok()) die("save state: the data ends too early");
    aspect_after_state();
    enemy_ranges_forget();
    fepor_ticks = 256;
    log_printf("state: loaded, %u threads\n", (unsigned)threads.size());
    state.reset();
    finished();
    sched_import(threads, resume_saved);
}

}  // namespace fepor::rt
