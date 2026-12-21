// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal fepor_* runtime stubs and self-check for the Clang AOT probe: just
// enough of the C ABI to link and run fepor_probe_fn without the game or the
// full runtime. Portable C++: the same file runs on the Switch and in the
// host-side test (make test-host).
#include "fepor/ppc.h"

#include <cstdarg>
#include <cstdio>

extern "C" void fepor_probe_fn(fepor::Context&);
extern "C" void fepor_probe_unwind(fepor::Context&);
extern "C" int fepor_call_unwindable(void (*fn)(fepor::Context&), fepor::Context* c);

uint32_t fepor_ticks = 0;

extern "C" {
uint32_t fepor_hw_read(uint32_t, int) { return 0; }
void fepor_hw_write(uint32_t, uint32_t, int) {}
void fepor_fifo_push(uint32_t, int) {}

[[noreturn]] void fepor_fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
    for (;;) {
    }
}

[[noreturn]] void fepor_unimplemented(fepor::Context*, uint32_t addr, uint32_t code) {
    fepor_fatal("probe: unimplemented instruction at %08x (code %u)", addr, code);
}

[[noreturn]] void fepor_unresolved(fepor::Context*, uint32_t from, uint32_t target) {
    fepor_fatal("probe: unresolved call from %08x to %08x", from, target);
}

fepor::HostFn fepor_lookup(uint32_t from, uint32_t target) {
    fepor_fatal("probe: lookup from %08x to %08x", from, target);
}

[[noreturn]] void fepor_trap(fepor::Context*, uint32_t addr) {
    fepor_fatal("probe: trap at %08x", addr);
}

void fepor_syscall(fepor::Context*, uint32_t) {}
void fepor_rfi(fepor::Context*, uint32_t) {}
uint32_t fepor_mftb(uint32_t) { return 0; }
uint32_t fepor_mfdec(void) { return 0; }
void fepor_mtdec(uint32_t) {}
void fepor_lc_dma(fepor::Context*) {}
void fepor_enter(uint32_t) {}
void fepor_poll(fepor::Context*) {}
}

// Returns 0 on success, or a code that names the failed check.
extern "C" int fepor_aot_probe() {
    static uint8_t ram[4096];
    const uint32_t src = 0x100;
    const uint32_t dst = 0x200;

    fepor::Context c{};
    c.ram = ram;

    // Call 1: b = 0, no tail call. a = 4 -> {4, 0} * {1.5, -0.25} = {6.0, 0.0}.
    fepor::st32(ram, src, 4);
    c.r[3] = src;
    c.r[4] = 0;
    c.r[5] = dst;
    c.r[6] = 0;
    if (fepor_call_unwindable(&fepor_probe_fn, &c) != 0) return 10;
    if (c.r[3] != 0x11111111u) return 11;
    if (c.r[4] != 29u) return 12;  // cntlzw(4)
    if (c.f[1].x != 6.0 || c.f[1].y != 0.0) return 13;
    // Second lane: 0.0 * -0.25 is -0.0, and frsqrte tells the sign of zero apart.
    if (fepor::ld32(ram, dst) != fepor::double_to_single(fepor::fres(6.0) + fepor::frsqrte(-0.0))) return 14;

    // Call 2: a = 2, b = 4 -> {3.0, -1.0}; r6 = 1 takes the musttail tail call.
    fepor::st32(ram, src, 2);
    c.r[3] = src;
    c.r[4] = 4;
    c.r[5] = dst;
    c.r[6] = 1;
    if (fepor_call_unwindable(&fepor_probe_fn, &c) != 0) return 20;
    if (c.r[3] != 3u) return 21;
    if (c.r[4] != 30u) return 22;  // cntlzw(2)
    if (c.r[5] != (dst ^ 0xA5A5A5A5u)) return 23;
    if (c.f[1].x != 3.0 || c.f[1].y != -1.0) return 24;

    // The C++ unwind path used by OSSaveContext/OSLoadContext thread switches.
    if (fepor_call_unwindable(&fepor_probe_unwind, &c) != 1) return 30;

    return 0;
}
