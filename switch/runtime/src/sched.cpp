// SPDX-License-Identifier: GPL-2.0-or-later
// Guest threads (sched.rs): all guest OSThreads run as cooperative fibers on one
// host thread, one at a time. The guest OS scheduler in recompiled code switches
// threads by calling OSSaveContext/OSLoadContext; the HLE hooks hand control to
// this file, which swaps the fiber stacks. There is no host-thread hand-off, no
// spin and no kernel call on a switch.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "fepor/rt.h"

extern "C" void fepor_fiber_swap(void* from, void* to);
extern "C" void fepor_fiber_trampoline();

#if defined(__x86_64__) || defined(__i386__)
constexpr int kFiberSpSlot = 6;  // rsp in Fiber::regs
#elif defined(__aarch64__)
constexpr int kFiberSpSlot = 12;  // sp in Fiber::regs
#endif

namespace fepor::rt {
namespace {

// Host stack for a spawned guest thread. Guest call frames are host frames too
// (the generated code uses one host frame per guest function), but they are a
// few hundred bytes each, so 16 MiB is far more than any guest call chain needs.
constexpr size_t kFiberStack = 16u << 20;

// Callee-saved host state of a fiber. Layout shared with the assembly below.
struct Fiber {
    alignas(16) uint64_t regs[24];
};

#if defined(__x86_64__) || defined(__i386__)
// x86-64: [0]=rbx [1]=rbp [2]=r12 [3]=r13 [4]=r14 [5]=r15 [6]=rsp [7]=rip
__asm__(
    ".text\n"
    ".globl fepor_fiber_swap\n"
    ".type fepor_fiber_swap,@function\n"
    "fepor_fiber_swap:\n"
    "movq %rbx, 0(%rdi)\n"
    "movq %rbp, 8(%rdi)\n"
    "movq %r12, 16(%rdi)\n"
    "movq %r13, 24(%rdi)\n"
    "movq %r14, 32(%rdi)\n"
    "movq %r15, 40(%rdi)\n"
    "leaq 8(%rsp), %rax\n"
    "movq %rax, 48(%rdi)\n"
    "movq (%rsp), %rax\n"
    "movq %rax, 56(%rdi)\n"
    "movq 0(%rsi), %rbx\n"
    "movq 8(%rsi), %rbp\n"
    "movq 16(%rsi), %r12\n"
    "movq 24(%rsi), %r13\n"
    "movq 32(%rsi), %r14\n"
    "movq 40(%rsi), %r15\n"
    "movq 48(%rsi), %rsp\n"
    "jmp *56(%rsi)\n"
    ".size fepor_fiber_swap,.-fepor_fiber_swap\n"
    ".globl fepor_fiber_trampoline\n"
    ".type fepor_fiber_trampoline,@function\n"
    "fepor_fiber_trampoline:\n"
    "movq %r12, %rdi\n"
    "call fepor_fiber_start\n"
    "ud2\n"
    ".size fepor_fiber_trampoline,.-fepor_fiber_trampoline\n");
#elif defined(__aarch64__)
// AArch64: [0..9]=x19..x28 [10]=x29 [11]=x30 [12]=sp [13..20]=d8..d15
__asm__(
    ".text\n"
    ".globl fepor_fiber_swap\n"
    ".type fepor_fiber_swap,@function\n"
    "fepor_fiber_swap:\n"
    "stp x19, x20, [x0, #0]\n"
    "stp x21, x22, [x0, #16]\n"
    "stp x23, x24, [x0, #32]\n"
    "stp x25, x26, [x0, #48]\n"
    "stp x27, x28, [x0, #64]\n"
    "stp x29, x30, [x0, #80]\n"
    "mov x9, sp\n"
    "str x9, [x0, #96]\n"
    "stp d8, d9, [x0, #104]\n"
    "stp d10, d11, [x0, #120]\n"
    "stp d12, d13, [x0, #136]\n"
    "stp d14, d15, [x0, #152]\n"
    "ldp x19, x20, [x1, #0]\n"
    "ldp x21, x22, [x1, #16]\n"
    "ldp x23, x24, [x1, #32]\n"
    "ldp x25, x26, [x1, #48]\n"
    "ldp x27, x28, [x1, #64]\n"
    "ldp x29, x30, [x1, #80]\n"
    "ldr x9, [x1, #96]\n"
    "mov sp, x9\n"
    "ldp d8, d9, [x1, #104]\n"
    "ldp d10, d11, [x1, #120]\n"
    "ldp d12, d13, [x1, #136]\n"
    "ldp d14, d15, [x1, #152]\n"
    "ret\n"
    ".size fepor_fiber_swap,.-fepor_fiber_swap\n"
    ".globl fepor_fiber_trampoline\n"
    ".type fepor_fiber_trampoline,@function\n"
    "fepor_fiber_trampoline:\n"
    "mov x0, x19\n"
    "bl fepor_fiber_start\n"
    "brk #0\n"
    ".size fepor_fiber_trampoline,.-fepor_fiber_trampoline\n");
#else
#error "fepor fibers need an x86-64 or AArch64 host"
#endif

struct Thread {
    fepor::Context* ctx = nullptr;
    std::unique_ptr<fepor::Context> own;  // owns ctx unless it is the boot thread's
    bool has_last_save = false;
    uint32_t last_save = 0;
    bool has_irq_ctx = false;
    uint32_t irq_ctx = 0;
    std::vector<IrqFrame> irq_frames;
    ParkToken park;  // valid when parked
    std::function<void(fepor::Context*)> body;
    bool unwinding = false;
    std::unique_ptr<uint8_t[]> stack;
    Fiber fiber{};
};

struct ParkedEntry {
    uint32_t ctx;
    int id;
    uint64_t fp;
};

struct State {
    // One allocation per guest thread, stable addresses: the hot scheduler
    // paths index this array thousands of times a frame.
    std::vector<std::unique_ptr<Thread>> threads;
    int running = 0;
    std::vector<ParkedEntry> parked;  // a handful of guest threads; linear scan beats hashing
};

inline Thread& thr(State& s, int id) { return *s.threads[(size_t)id]; }

State* g_state = nullptr;  // the guest runs on one host thread: no lock needed

[[noreturn]] void sched_fatal(const char* msg) {
    log_printf("fepor: fatal: %s\n", msg);
    std::abort();
}

State& state() {
    if (!g_state) sched_fatal("scheduler not initialised");
    return *g_state;
}

/// The part of an OSContext a parked thread cannot change: PC, stack pointer, LR, CR and r3 as saved.
uint64_t fingerprint(uint32_t ctx) {
    const uint8_t* ram = machine().ram.data();
    const uint32_t p = ctx & 0x3FFFFFFFu;
    if (p > kRamSize - 0x1A0u) {
        // Not a complete OSContext inside MEM1: never read past the RAM buffer.
        return 0x9E3779B97F4A7C15ull ^ p;
    }
    auto rd = [ram, p](uint32_t off) {
        uint32_t v;
        std::memcpy(&v, ram + p + off, 4);
        return (uint64_t)__builtin_bswap32(v);
    };
    uint64_t h = 0xcbf29ce484222325ull;
    h = (h ^ rd(0x198)) * 0x100000001b3ull;
    h = (h ^ rd(0x4)) * 0x100000001b3ull;
    h = (h ^ rd(0x84)) * 0x100000001b3ull;
    h = (h ^ rd(0x80)) * 0x100000001b3ull;
    h = (h ^ rd(0xC)) * 0x100000001b3ull;
    return h;
}

inline void parked_remove(State& s, uint32_t ctx) {
    for (size_t i = 0; i < s.parked.size(); i++) {
        if (s.parked[i].ctx == ctx) {
            s.parked.erase(s.parked.begin() + (ptrdiff_t)i);
            return;
        }
    }
}

inline void parked_add(State& s, uint32_t ctx, int id, uint64_t fp) {
    parked_remove(s, ctx);
    s.parked.push_back({ctx, id, fp});
}

/// Park `me` with its save token and enter `other`; returns when `me` runs again.
void switch_to(State& s, int me, int other, const ParkToken& token, uint64_t fp) {
    Thread& mt = thr(s, me);
    Thread& ot = thr(s, other);
    // A fiber stack overflow would corrupt the heap silently; keep 64 KiB of
    // headroom on both sides of a switch and stop loudly if it is gone.
    constexpr uintptr_t kStackHeadroom = 64u << 10;
    if (mt.stack) {
        volatile uint8_t probe = 0;
        if (__builtin_expect((uintptr_t)&probe < (uintptr_t)mt.stack.get() + kStackHeadroom, 0))
            sched_fatal("guest thread host stack exhausted");
        (void)probe;
    }
    if (ot.stack &&
        __builtin_expect(ot.fiber.regs[kFiberSpSlot] < (uintptr_t)ot.stack.get() + kStackHeadroom, 0))
        sched_fatal("guest thread host stack exhausted on resume");
    if (token.valid) {
        mt.park = token;
        parked_add(s, token.ctx, me, fp);
    }
    if (ot.park.valid) parked_remove(s, ot.park.ctx);
    s.running = other;
    abi_set_current(ot.ctx);
    fepor_fiber_swap(&mt.fiber, &ot.fiber);
}

void init_fiber(Thread& t) {
    uint8_t* raw = new (std::nothrow) uint8_t[kFiberStack];
    if (!raw) sched_fatal("cannot allocate a guest thread stack");
    t.stack.reset(raw);
    const uintptr_t top = ((uintptr_t)raw + kFiberStack) & ~(uintptr_t)15;
    t.fiber = Fiber{};
#if defined(__x86_64__) || defined(__i386__)
    t.fiber.regs[2] = (uint64_t)(uintptr_t)&t;                        // r12: Thread*
    t.fiber.regs[6] = (uint64_t)top;                                  // rsp
    t.fiber.regs[7] = (uint64_t)(uintptr_t)&fepor_fiber_trampoline;  // rip
#elif defined(__aarch64__)
    t.fiber.regs[0] = (uint64_t)(uintptr_t)&t;                        // x19: Thread*
    t.fiber.regs[11] = (uint64_t)(uintptr_t)&fepor_fiber_trampoline;  // x30
    t.fiber.regs[12] = (uint64_t)top;                                 // sp
#endif
}

[[noreturn]] void park_forever() {
    for (;;) std::this_thread::sleep_for(std::chrono::hours(24));
}

/// Entry of a newly spawned guest fiber: run the thread body; when it returns,
/// the guest thread has exited and this fiber stays parked for good.
void fiber_start(Thread* t) {
    std::function<void(fepor::Context*)> body = std::move(t->body);
    t->body = nullptr;
    if (body) body(t->ctx);
    log_printf("fepor: guest thread returned without switching away; parking fiber\n");
    park_forever();
}

}  // namespace

extern "C" __attribute__((used, noinline)) void fepor_fiber_start(void* thread) {
    fiber_start(static_cast<Thread*>(thread));
}

void sched_init(fepor::Context* main_ctx) {
    delete g_state;
    g_state = nullptr;
    State* s = new State();
    auto t = std::make_unique<Thread>();
    t->ctx = main_ctx;
    // The boot guest thread keeps the host thread stack it was started on: its
    // fiber state is saved by the first swap and restored by later swaps.
    g_state = s;
    s->threads.push_back(std::move(t));
    s->running = 0;
    abi_set_current(main_ctx);
}

int sched_current() {
    return state().running;
}

fepor::Context* sched_current_context() {
    return abi_current();
}

void sched_set_last_save(int me, uint32_t ctx) {
    Thread& t = thr(state(), me);
    t.has_last_save = true;
    t.last_save = ctx;
}

void sched_set_irq_ctx(int me, bool has, uint32_t ctx) {
    Thread& t = thr(state(), me);
    t.has_irq_ctx = has;
    t.irq_ctx = ctx;
}

bool sched_irq_ctx(int me, uint32_t* ctx) {
    Thread& t = thr(state(), me);
    if (!t.has_irq_ctx) return false;
    if (ctx) *ctx = t.irq_ctx;
    return true;
}

void sched_enter_irq(int me, const IrqFrame& frame) {
    thr(state(), me).irq_frames.push_back(frame);
}

void sched_leave_irq(int me) {
    Thread& t = thr(state(), me);
    if (!t.irq_frames.empty()) t.irq_frames.pop_back();
}

ParkToken sched_token(int me) {
    Thread& t = thr(state(), me);
    ParkToken tok;
    if (t.has_irq_ctx) {
        tok.valid = true;
        tok.ctx = t.irq_ctx;
        tok.after_irq = true;
    } else if (t.has_last_save) {
        tok.valid = true;
        tok.ctx = t.last_save;
        tok.after_irq = false;
    }
    return tok;
}

ParkToken sched_woken_as(int me) {
    Thread& t = thr(state(), me);
    ParkToken tok = t.park;
    t.park = ParkToken{};
    return tok;
}

bool sched_irq_frame(int me, IrqFrame* out) {
    Thread& t = thr(state(), me);
    if (t.irq_frames.empty()) return false;
    if (out) *out = t.irq_frames.back();
    return true;
}

int sched_parked_at(uint32_t ctx) {
    State& s = state();
    const uint64_t fp = fingerprint(ctx);
    for (size_t i = 0; i < s.parked.size(); i++) {
        if (s.parked[i].ctx != ctx) continue;
        if (s.parked[i].fp == fp) return s.parked[i].id;
        s.parked.erase(s.parked.begin() + (ptrdiff_t)i);  // the game rewrote the OSContext: drop the stale entry
        return -1;
    }
    return -1;
}

bool sched_switch_to(int me, int other, ParkToken token) {
    g_stats.switches++;
    State& s = state();
    const uint64_t fp = token.valid ? fingerprint(token.ctx) : 0;
    switch_to(s, me, other, token, fp);
    return true;
}

int sched_try_switch(int me, uint32_t target, ParkToken token) {
    State& s = state();
    const uint64_t target_fp = fingerprint(target);
    const uint64_t fp = token.valid ? fingerprint(token.ctx) : 0;
    int other = -1;
    for (size_t i = 0; i < s.parked.size(); i++) {
        if (s.parked[i].ctx != target) continue;
        if (s.parked[i].fp == target_fp) {
            other = s.parked[i].id;
        } else {
            s.parked.erase(s.parked.begin() + (ptrdiff_t)i);  // the game rewrote the OSContext: drop the stale entry
        }
        break;
    }
    if (other < 0) return -1;
    g_stats.switches++;
    switch_to(s, me, other, token, fp);
    return other;
}

bool sched_spawn_and_switch(int me, ParkToken token, std::unique_ptr<fepor::Context> ctx,
                            std::function<void(fepor::Context*)> body) {
    State& s = state();
    auto t = std::make_unique<Thread>();
    t->ctx = ctx.get();
    t->own = std::move(ctx);
    t->body = std::move(body);
    init_fiber(*t);
    s.threads.push_back(std::move(t));
    const int id = (int)s.threads.size() - 1;
    const uint64_t fp = token.valid ? fingerprint(token.ctx) : 0;
    switch_to(s, me, id, token, fp);
    return true;
}

void sched_serve_boot() {
    // The boot guest thread ended; with cooperative fibers there is no host
    // thread left to serve. Park instead of returning into the runtime.
    log_printf("fepor: boot guest thread ended; parking the host thread\n");
    park_forever();
}

bool sched_unwinding() {
    return thr(state(), sched_current()).unwinding;
}

void sched_set_unwinding() {
    thr(state(), sched_current()).unwinding = true;
}

uint64_t sched_switches() {
    return g_stats.switches;
}

}  // namespace fepor::rt
