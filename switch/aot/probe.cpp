// SPDX-License-Identifier: GPL-2.0-or-later
// Stand-in for a generated guest function. It uses the same language features
// as fepor-ppc-lift's C++ output (ext_vector_type via ppc.h, paired-single
// helpers, big-endian guest memory, [[clang::musttail]]) so the build proves
// that Clang can compile that subset for the Switch's AArch64 CPU.
#include "fepor/ppc.h"

using namespace fepor;

extern "C" void fepor_probe_tail(fepor::Context& c);

// r3 = guest address of a big-endian u32 input, r4 = scale operand (0 -> no tail call),
// r5 = guest address of the u32 output, r6 = nonzero to take the tail call.
extern "C" void fepor_probe_fn(fepor::Context& __restrict c) {
    const uint32_t a = ld32(c.ram, c.r[3]);
    const uint32_t b = c.r[4];
    const v2d scaled = ps_mul(v2d{(double)(int32_t)a, (double)(int32_t)b}, v2d{1.5, -0.25});
    const v2d rounded = round_single(scaled);
    const double d = fres(scaled.x) + frsqrte(scaled.y);
    st32(c.ram, c.r[5], double_to_single(d));
    c.f[1] = rounded;
    c.r[3] = b == 0 ? 0x11111111u : (uint32_t)rounded.x;
    c.r[4] = cntlzw(a);
    if (c.r[6] != 0) {
        [[clang::musttail]] return fepor_probe_tail(c);
    }
}

extern "C" void fepor_probe_tail(fepor::Context& c) {
    c.r[5] ^= 0xA5A5A5A5u;
}

// Throws fepor::Unwind like a guest call that is abandoned after an
// interrupt-time context switch; guest_shim.cpp must catch it.
extern "C" void fepor_probe_unwind(fepor::Context&) {
    fepor::unwind();
}
