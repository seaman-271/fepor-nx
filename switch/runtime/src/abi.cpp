// SPDX-License-Identifier: GPL-2.0-or-later
// The C ABI the generated code links against (abi.rs; declared in fepor/ppc.h),
// dispatch-table lookup (generated dispatch.cpp) and fatal error reports.
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "fepor/dispatch.h"
#include "fepor/ppc.h"
#include "fepor/rt.h"

namespace fepor::rt {
namespace {

std::atomic<fepor::Context*> g_current{nullptr};

}  // namespace

void abi_set_current(fepor::Context* c) { g_current.store(c, std::memory_order_relaxed); }

fepor::Context* abi_current() { return g_current.load(std::memory_order_relaxed); }

fepor::HostFn abi_find_function(uint32_t target) {
    // Direct-mapped cache in front of the sorted table: indirect calls and calls
    // through function pointers are hot in gameplay, and a 13-step binary search
    // is slow on the Switch CPU. Each entry is one 64-bit word (address in the
    // high half, table index in the low half; 0 = empty) loaded and stored
    // atomically, so a racing writer can never pair an address with the wrong
    // function.
    constexpr uint32_t kCacheSize = 4096;  // power of two
    static uint64_t cache[kCacheSize];
    const uint32_t h = (target >> 2) & (kCacheSize - 1);
    const uint64_t e = __atomic_load_n(&cache[h], __ATOMIC_ACQUIRE);
    if ((uint32_t)(e >> 32) == target) return fepor_dispatch_table[(uint32_t)e & 0xFFFFFFFFu].fn;
    const fepor::DispatchEntry* begin = fepor_dispatch_table;
    const fepor::DispatchEntry* end = begin + fepor_dispatch_count;
    const fepor::DispatchEntry* it =
        std::lower_bound(begin, end, target, [](const fepor::DispatchEntry& e, uint32_t a) { return e.addr < a; });
    if (it == end || it->addr != target) return nullptr;
    __atomic_store_n(&cache[h], ((uint64_t)target << 32) | (uint64_t)(it - begin), __ATOMIC_RELEASE);
    return it->fn;
}

[[noreturn]] void abi_die_str(const std::string& msg) {
    fepor::rt::log_printf("fepor: fatal: %s\n", msg.c_str());
    hle_dump_log();
    if (fepor::Context* c = abi_current()) {
        fepor::rt::log_printf("  r1=%08x lr=%08x ctr=%08x\n", c->r[1], c->lr, c->ctr);
        fepor::rt::log_printf("  r3=%08x r4=%08x r5=%08x r6=%08x\n", c->r[3], c->r[4], c->r[5], c->r[6]);
        fepor::rt::log_printf("  r2=%08x r13=%08x msr=%04x\n", c->r[2], c->r[13], c->msr);
    }
    const std::vector<uint32_t> recent = machine().trace.recent(32);
    if (!recent.empty()) {
        std::string calls;
        for (uint32_t a : recent) {
            char one[12];
            std::snprintf(one, sizeof one, " %08x", a);
            calls += one;
        }
        fepor::rt::log_printf("  recent calls (oldest first):%s\n", calls.c_str());
    }
    fepor::rt::card_flush();
    fepor::rt::log_flush();
    std::_Exit(70);
}

[[noreturn]] void die(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    abi_die_str(buf);
}

}  // namespace fepor::rt

extern "C" {

[[noreturn]] void fepor_fatal(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fepor::rt::abi_die_str(buf);
}

[[noreturn]] void fepor_unimplemented(fepor::Context*, uint32_t addr, uint32_t code) {
    fepor::rt::die("unimplemented instruction %08x at %08x", code, addr);
}

[[noreturn]] void fepor_unresolved(fepor::Context*, uint32_t from, uint32_t target) {
    fepor::rt::die("control flow from %08x to %08x has no generated function", from, target);
}

fepor::HostFn fepor_lookup(uint32_t from, uint32_t target) {
    fepor::HostFn fn = fepor::rt::abi_find_function(target);
    if (!fn) fepor::rt::die("indirect branch at %08x to %08x: not in dispatch table", from, target);
    return fn;
}

[[noreturn]] void fepor_trap(fepor::Context*, uint32_t addr) { fepor::rt::die("trap at %08x", addr); }

void fepor_syscall(fepor::Context*, uint32_t addr) {
    // The only guest user is the SDK's instruction-cache flush: nothing to do for recompiled code.
    if (fepor::rt::machine().trace.hw) fepor::rt::log_printf("sc at %08x (ignored)\n", addr);
}

void fepor_rfi(fepor::Context* c, uint32_t addr) {
    const uint32_t srr0 = c->spr[26];
    if (srr0 == c->lr) return;  // return to the caller
    const uint32_t target = 0x80000000u | (srr0 & 0x3FFFFFFFu);
    fepor::HostFn fn = fepor::rt::abi_find_function(target);
    if (!fn) fepor::rt::die("rfi at %08x to %08x: no generated function", addr, srr0);
    fn(*c);
}

uint32_t fepor_mftb(uint32_t tbr) {
    const uint64_t tb = fepor::rt::machine().timebase();
    return tbr == 269 ? (uint32_t)(tb >> 32) : (uint32_t)tb;
}

void fepor_lc_dma(fepor::Context* c) {
    const uint32_t u = c->spr[922];
    const uint32_t l = c->spr[923];
    if ((l & 2) == 0) return;
    uint32_t blocks = ((u & 0x1F) << 2) | ((l >> 2) & 3);
    if (blocks == 0) blocks = 128;
    fepor::rt::Machine& m = fepor::rt::machine();
    m.hw.lc_dma(u & ~0x1Fu, l & ~0x1Fu, blocks, (l & 0x10) != 0, m.ram.data());
    c->spr[923] &= ~3u;
}

void fepor_mtdec(uint32_t value) {
    fepor::rt::Machine& m = fepor::rt::machine();
    m.dec_armed = true;
    m.dec_deadline = m.timebase() + (uint64_t)value + 1;
}

uint32_t fepor_mfdec() {
    fepor::rt::Machine& m = fepor::rt::machine();
    return m.dec_armed ? (uint32_t)(m.dec_deadline - m.timebase()) : 0xFFFFFFFFu;
}

uint32_t fepor_hw_read(uint32_t ea, int size) {
    // Locked-cache scratch (skinning, GX) before device decoding.
    if (const uint8_t* p = fepor::lc_ptr(ea, (uint32_t)size)) return fepor::lc_load(p, (uint32_t)size);
    return fepor::rt::machine().hw.read(ea, (uint32_t)size);
}

void fepor_hw_write(uint32_t ea, uint32_t value, int size) {
    if (uint8_t* p = fepor::lc_ptr(ea, (uint32_t)size)) {
        fepor::lc_store(p, value, (uint32_t)size);
        return;
    }
    fepor::rt::Machine& m = fepor::rt::machine();
    m.hw.write(ea, value, (uint32_t)size, m.ram.data());
}

void fepor_enter(uint32_t addr) {
    fepor::rt::Machine& m = fepor::rt::machine();
    if (m.trace.calls) m.trace.enter(addr);
    m.enter_count += 1;
    if ((m.enter_count & 0xFF) == 0) fepor::rt::intr_poll(fepor::rt::sched_current_context());
}

uint32_t fepor_ticks = 256;
uint8_t* fepor_lc = nullptr;

void fepor_poll(fepor::Context* c) {
    fepor_ticks = 256;
    fepor::rt::intr_poll(c);
}

}  // extern "C"
