// SPDX-License-Identifier: GPL-2.0-or-later
// External interrupt delivery (intr.rs). At a safe point (function entry or a
// loop poll) with MSR[EE] set and an unmasked interrupt pending, do what the
// vector stub at 0x80000500 does and run the SDK's exception handler.
#include <cstdio>
#include <cstring>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/state.h"

#ifdef __SWITCH__
#include <switch.h>
#else
#include <chrono>
#include <cstdlib>
#include <thread>
#endif

namespace fepor::rt {
namespace {

constexpr uint32_t kExtVector = 0x80000500;
constexpr uint32_t kMsrEe = 0x8000;
constexpr uint32_t kMsrRi = 0x2;
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kCurrentContextPhys = 0x800000C0;
constexpr uint32_t kExceptionTable = 0x80003000;
constexpr uint32_t kOffState = 0x1A2;
constexpr uint16_t kStateExc = 2;

/// The exception number the OS patched into the external-interrupt vector copy (li r3,N).
bool vector_number(uint32_t& out) {
    Machine& m = machine();
    for (uint32_t i = 0; i < 40; i++) {
        const uint32_t w = m.read_u32(kExtVector + 4 * i);
        if ((w & 0xFFFF0000u) == 0x38600000u) {
            out = w & 0xFFFFu;
            return true;
        }
    }
    return false;
}

/// Do what the vector stub at 0x80000500 does, then run the OS handler it dispatches to.
void deliver(fepor::Context* c, uint32_t number) {
    Machine& m = machine();
    const uint32_t ctx_virtual = m.read_u32(kCurrentContext);
    const uint32_t ctx = 0x80000000u | m.read_u32(kCurrentContextPhys);
    const int me = sched_current();

    const fepor::Context saved = *c;

    // Stub prologue: save what it clobbers and the exception state into the current context.
    m.write_u32(ctx + 0xC, c->r[3]);
    m.write_u32(ctx + 0x10, c->r[4]);
    m.write_u32(ctx + 0x14, c->r[5]);
    {
        const uint32_t p = (ctx + kOffState) & 0x3FFFFFFFu;
        uint16_t state = (uint16_t)((uint16_t)m.ram[p] << 8 | m.ram[p + 1]);
        state = (uint16_t)(state | kStateExc);
        m.ram[p] = (uint8_t)(state >> 8);
        m.ram[p + 1] = (uint8_t)state;
    }
    m.write_u32(ctx + 0x80, fepor::mfcr(c->cr));
    m.write_u32(ctx + 0x84, c->lr);
    m.write_u32(ctx + 0x88, c->ctr);
    m.write_u32(ctx + 0x8C, fepor::xer_pack(c->xer));
    m.write_u32(ctx + 0x198, c->lr);
    m.write_u32(ctx + 0x19C, c->msr);

    // With MSR[RI] set the stub jumps through the OS exception handler table.
    const uint32_t handler = (c->msr & kMsrRi) ? m.read_u32(kExceptionTable + ((number & 0xFFu) << 2)) : 0u;
    fepor::HostFn f = handler ? abi_find_function(handler) : nullptr;
    if (!f) {
        char buf[128];
        std::snprintf(buf, sizeof buf, "exception %u: handler 0x%08x has no generated function", number, handler);
        abi_die_str(buf);
    }

    uint32_t outer = 0;
    const bool had_outer = sched_irq_ctx(me, &outer);
    if (had_outer && m.trace.irq) {
        log_printf("irq: nested delivery inside the handler of context 0x%x\n", outer);
    }
    sched_set_irq_ctx(me, true, ctx_virtual);
    IrqFrame frame;
    for (int i = 0; i < 32; i++) frame.f[i] = c->f[i];
    frame.fpscr = c->fpscr;
    frame.pc = c->spr[kSprPollPc];
    sched_enter_irq(me, frame);

    c->r[5] = c->msr;  // SRR1
    c->r[3] = number;
    c->r[4] = ctx_virtual;
    c->msr = (c->msr & ~kMsrEe) | 0x30u;

    const bool unwound = hle_run(f, c);
    if (sched_unwinding()) return;
    sched_set_irq_ctx(me, had_outer, outer);
    sched_leave_irq(me);

    if (!unwound) {
        // The handler returned normally: the interrupted code continues with its own registers.
        *c = saved;
    } else {
        // This thread was resumed by OSLoadContext, which restored the integer registers from the
        // OSContext. The SDK's exception stub would have saved the floating-point registers (both halves
        // of every pair) and loads them back here; the handler ran on this context and left its own in
        // them, which broke whatever float code was interrupted (a column of the video's IDCT).
        for (int i = 0; i < 32; i++) c->f[i] = saved.f[i];
        c->fpscr = saved.fpscr;
    }
}

}  // namespace

namespace {
// The poll path can run 100k+ times a second. Audio is generated in ~10 ms AI
// buffers and the AudioOut ring holds about 40 ms, so pumping at most once per
// millisecond keeps sound fed without paying the DSP/AX cost on every poll.
uint64_t g_last_audio_pump = 0;
constexpr uint64_t kAudioPumpNs = 1000000ull;
// Generated code polls every 256 backward branches; reading VI/DSP clocks and
// scanning interrupt sources on every poll is wasted work. 200 us is far below
// one video field (16.7 ms) and one audio buffer period.
uint64_t g_last_irq_check = 0;
constexpr uint64_t kIrqCheckNs = 200000ull;
}  // namespace

void intr_poll(fepor::Context* c) {
    Machine& m = machine();
    if (__builtin_expect(g_state_request.load(std::memory_order_relaxed) != 0, 0)) state_try_load();
    const uint64_t now = now_ns();
    if (now - g_last_audio_pump >= kAudioPumpNs) {
        g_last_audio_pump = now;
#ifdef __SWITCH__
        g_guest_perf.sample(c->lr);
#endif
        m.hw.pump_audio(m.ram.data());
    }
    if ((c->msr & kMsrEe) == 0) return;
    if (now - g_last_irq_check < kIrqCheckNs) return;
    g_last_irq_check = now;
    if (m.trace.irq && m.enter_count % (256u * 2000u) == 0) {
        log_printf("irq: poll msr=0x%x pending=%d\n", c->msr, (int)m.hw.interrupt_pending_at(now));
    }
    if (m.dec_armed && m.timebase() >= m.dec_deadline) {
        // decrementer exception (vector 0x900); the OS reprograms it from its handler
        m.dec_armed = false;
        if (m.trace.irq) log_printf("irq: decrementer (msr 0x%x, lr 0x%x)\n", c->msr, c->lr);
        deliver(c, 8);
        return;
    }
    if (!m.hw.interrupt_pending_at(now)) return;
    uint32_t number = 0;
    if (!vector_number(number)) return;  // vectors not installed yet
    if (m.trace.irq) {
        log_printf("irq: delivering exception %u (msr 0x%x, lr 0x%x)\n", number, c->msr, c->lr);
    }
    deliver(c, number);
}

}  // namespace fepor::rt

void fepor::rest(const Context& c) {
    // The game's threads wait by letting each other run, over and over. When this
    // thread's turn comes back at once a few times in a row, all of them wait.
    constexpr uint64_t kQuickNs = 40'000;
    constexpr int kQuickTurns = 4;
    constexpr int64_t kRestNs = 100'000;  // interrupts are looked for every 200 us at most
    constexpr uint32_t kInterruptsOn = 0x8000u;  // in the MSR
    static uint64_t last = 0;
    static int quick = 0;
    const uint64_t now = rt::now_ns();
    quick = now - last < kQuickNs ? quick + 1 : 0;
    last = now;
    if (quick < kQuickTurns || (c.msr & kInterruptsOn) == 0 || rt::machine().hw.interrupt_pending_at(now)) return;
#ifdef __SWITCH__
    svcSleepThread(kRestNs);
#else
    static const bool on = std::getenv("FEPOR_REST") != nullptr;  // the PC tests run faster than real time
    if (!on) return;
    std::this_thread::sleep_for(std::chrono::nanoseconds(kRestNs));
#endif
    // Look for interrupts right away, not after 256 more loops.
    last = rt::now_ns();
    rt::g_last_irq_check = 0;
    fepor_ticks = 1;
}
