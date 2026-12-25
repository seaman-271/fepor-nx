// SPDX-License-Identifier: GPL-2.0-or-later
// The process-wide guest machine (machine.rs): 24 MiB MEM1 (big-endian bytes),
// the hardware block, trace state and counters.
#include <algorithm>
#include <atomic>
#include <cstring>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"

namespace fepor::rt {

Stats g_stats;
GuestPerf g_guest_perf;

namespace {
uint32_t phys(uint32_t ea) { return ea & 0x3FFFFFFFu; }
}  // namespace

namespace {
constexpr uint32_t kPageShift = 12;
std::atomic<uint32_t> g_written[(fepor::kRamSize >> kPageShift) + 1];
constexpr uint32_t kBlockShift = 16;
std::atomic<uint32_t> g_written_blocks[(fepor::kRamSize >> kBlockShift) + 1];
}  // namespace
}  // namespace fepor::rt

void fepor::memory_written(uint32_t ea, uint32_t n) {
    const uint32_t at = ea & 0x3FFFFFFFu;
    if (n == 0 || at >= kRamSize) return;
    const uint32_t last = (at + std::min(n, kRamSize - at) - 1) >> rt::kPageShift;
    for (uint32_t p = at >> rt::kPageShift; p <= last; p++) rt::g_written[p].fetch_add(1, std::memory_order_release);
    // After the pages: who still sees the old number here also looks at the pages again later.
    const uint32_t end = last >> (rt::kBlockShift - rt::kPageShift);
    for (uint32_t b = at >> rt::kBlockShift; b <= end; b++)
        rt::g_written_blocks[b].fetch_add(1, std::memory_order_release);
}

uint64_t fepor::memory_stamp_blocks(uint32_t at, uint32_t n) {
    if (n == 0 || at >= kRamSize) return 0;
    const uint32_t last = (at + std::min(n, kRamSize - at) - 1) >> rt::kBlockShift;
    uint64_t sum = 0;
    for (uint32_t b = at >> rt::kBlockShift; b <= last; b++)
        sum += rt::g_written_blocks[b].load(std::memory_order_acquire);
    return sum;
}

uint64_t fepor::memory_stamp(uint32_t at, uint32_t n) {
    if (n == 0 || at >= kRamSize) return 0;
    const uint32_t last = (at + std::min(n, kRamSize - at) - 1) >> rt::kPageShift;
    uint64_t sum = 0;  // counters only grow, so the sum changes with each of them
    for (uint32_t p = at >> rt::kPageShift; p <= last; p++) sum += rt::g_written[p].load(std::memory_order_acquire);
    return sum;
}

namespace fepor::rt {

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
    fepor::memory_written(p, 4);
}

void Machine::write_bytes(uint32_t ea, const uint8_t* data, size_t len) {
    const uint32_t p = phys(ea);
    std::memcpy(ram.data() + p, data, len);
    fepor::memory_written(p, (uint32_t)len);
}

Machine* g_machine_fast = nullptr;

Machine& machine_slow() {
    static Machine m;
    g_machine_fast = &m;
    return m;
}

}  // namespace fepor::rt
