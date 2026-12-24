// SPDX-License-Identifier: GPL-2.0-or-later
// The process-wide guest machine (machine.rs): 24 MiB MEM1 (big-endian bytes),
// the hardware block, trace state and counters.
#include <cstring>

#include "fepor/rt.h"

namespace fepor::rt {

Stats g_stats;
GuestPerf g_guest_perf;

namespace {
uint32_t phys(uint32_t ea) { return ea & 0x3FFFFFFFu; }
}  // namespace

Machine::Machine() : ram(kRamSize + kRamSlack, 0) { trace_init(trace); }

Machine::~Machine() = default;

uint64_t Machine::timebase() const {
    // Gekko time base: bus clock / 4 = 40.5 MHz.
    return (uint64_t)((__uint128_t)now_ns() * 405 / 10000) + timebase_offset;
}

uint32_t Machine::read_u32(uint32_t ea) const {
    const uint32_t p = phys(ea);
    uint32_t v;
    std::memcpy(&v, ram.data() + p, 4);
    return __builtin_bswap32(v);
}

void Machine::write_u32(uint32_t ea, uint32_t v) {
    const uint32_t p = phys(ea);
    v = __builtin_bswap32(v);
    std::memcpy(ram.data() + p, &v, 4);
}

void Machine::write_bytes(uint32_t ea, const uint8_t* data, size_t len) {
    const uint32_t p = phys(ea);
    std::memcpy(ram.data() + p, data, len);
}

Machine* g_machine_fast = nullptr;

Machine& machine_slow() {
    static Machine m;
    g_machine_fast = &m;
    return m;
}

}  // namespace fepor::rt
