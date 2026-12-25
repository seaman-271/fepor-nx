// SPDX-License-Identifier: GPL-2.0-or-later
// Runtime replacements for SDK functions (hle.rs): OSSaveContext and
// OSLoadContext, plus running generated code so fepor::unwind is caught.
//
// OSContext layout (SDK offsets): gpr[32] at 0x00, cr 0x80, lr 0x84, ctr 0x88,
// xer 0x8C, srr0 0x198, srr1 0x19C, state 0x1A2, gqr[8] at 0x1A4.
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/state.h"
#include "interp.h"

extern "C" int nxthp_decode(const void* file, int file_len, void* tileY, void* tileU, void* tileV, int* out_w,
                            int* out_h);
#ifndef __SWITCH__
// Host tests build this file without the Switch FFmpeg object; playback is not
// exercised there.
extern "C" int nxthp_decode(const void*, int, void*, void*, void*, int*, int*) { return -1; }
#endif

namespace fepor::rt {
namespace {

constexpr uint32_t kOffCr = 0x80;
constexpr uint32_t kOffLr = 0x84;
constexpr uint32_t kOffCtr = 0x88;
constexpr uint32_t kOffXer = 0x8C;
constexpr uint32_t kOffSrr0 = 0x198;
constexpr uint32_t kOffSrr1 = 0x19C;
constexpr uint32_t kOffState = 0x1A2;
constexpr uint32_t kOffGqr = 0x1A4;
constexpr uint16_t kStateExc = 2;
constexpr int kSprGqr0 = 912;

// SPRs the OS does not keep in an OSContext (HID0/1/2, WPAR, the locked-cache DMA pair, L2CR): they belong
// to the CPU, not to a thread, so they follow the running thread across switches.
constexpr int kCpuSprs[7] = {920, 921, 922, 923, 1008, 1009, 1017};

inline uint32_t ctx_rd(const uint8_t* ram, uint32_t ea) {
    uint32_t v;
    std::memcpy(&v, ram + (ea & 0x3FFFFFFFu), 4);
    return __builtin_bswap32(v);
}

inline void ctx_wr(uint8_t* ram, uint32_t ea, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(ram + (ea & 0x3FFFFFFFu), &v, 4);
}

uint16_t rd16(uint32_t addr) {
    Machine& m = machine();
    const uint32_t p = (addr & 0x3FFFFFFFu);
    return (uint16_t)((uint16_t)m.ram[p] << 8 | m.ram[p + 1]);
}

void wr16(uint32_t addr, uint16_t v) {
    Machine& m = machine();
    const uint32_t p = (addr & 0x3FFFFFFFu);
    m.ram[p] = (uint8_t)(v >> 8);
    m.ram[p + 1] = (uint8_t)v;
}

void save_cpu_sprs(const fepor::Context* c) {
    Machine& m = machine();
    for (int i = 0; i < 7; i++) m.cpu_sprs[i] = c->spr[kCpuSprs[i]];
}

void load_cpu_sprs(fepor::Context* c) {
    Machine& m = machine();
    for (int i = 0; i < 7; i++) c->spr[kCpuSprs[i]] = m.cpu_sprs[i];
}

// The last few OSLoadContext decisions, printed with a crash report when FEPOR_TRACE has `switch`.
std::mutex g_log_mu;
std::deque<std::string> g_log;

void log_switch(const std::string& msg) {
    if (!machine().trace.switch_log) return;
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (g_log.size() == 24) g_log.pop_front();
    g_log.push_back(msg);
}

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return std::string(buf);
}

/// Slow path of restore for an OSContext that straddles the end of MEM1.
__attribute__((noinline)) void restore_wrapped(fepor::Context* c, uint32_t ctx) {
    Machine& m = machine();
    const uint8_t* ram = m.ram.data();
    const uint32_t p = ctx & 0x3FFFFFFFu;
    auto rd = [ram, p](uint32_t off) {
        uint32_t v;
        std::memcpy(&v, ram + ((p + off) & 0x3FFFFFFFu), 4);
        return __builtin_bswap32(v);
    };
    c->r[0] = rd(0);
    c->r[1] = rd(4);
    c->r[2] = rd(8);
    const uint32_t sp = (p + kOffState) & 0x3FFFFFFFu;
    const uint16_t state = (uint16_t)((uint16_t)ram[sp] << 8 | ram[sp + 1]);
    int first = 13;
    if (state & kStateExc) {
        m.ram[sp] = (uint8_t)((state & ~kStateExc) >> 8);
        m.ram[sp + 1] = (uint8_t)(state & ~kStateExc);
        first = 5;
    }
    for (int i = first; i < 32; i++) c->r[i] = rd(4u * (uint32_t)i);
    for (int i = 1; i < 8; i++) c->spr[kSprGqr0 + i] = rd(kOffGqr + 4u * (uint32_t)i);
    const uint32_t crv = rd(kOffCr);
    for (int i = 0; i < 8; i++) {
        const uint32_t n = crv >> (28 - 4 * i);
        c->cr[i] = fepor::CRF{(uint8_t)(n >> 3 & 1), (uint8_t)(n >> 2 & 1), (uint8_t)(n >> 1 & 1), (uint8_t)(n & 1)};
    }
    c->lr = rd(kOffLr);
    c->ctr = rd(kOffCtr);
    c->xer = fepor::xer_unpack(rd(kOffXer));
    c->msr = rd(kOffSrr1);
    if (m.trace.irq) {
        log_printf("restore ctx %08x msr 0x%x lr %08x sp %08x\n", ctx, c->msr, c->lr, c->r[1]);
    }
    c->r[4] = rd(0x10);
    c->r[3] = rd(0xC);
}

// One guest CR byte represents two fields. Expand four bytes instead of
// extracting 32 individual flags on each ordinary thread resume.
struct CrPair {
    fepor::CRF hi, lo;
};
static_assert(sizeof(CrPair) == 8);
struct CrTable {
    CrPair pairs[256]{};
    static constexpr fepor::CRF field(unsigned n) {
        return {(uint8_t)(n >> 3 & 1), (uint8_t)(n >> 2 & 1), (uint8_t)(n >> 1 & 1), (uint8_t)(n & 1)};
    }
    constexpr CrTable() {
        for (unsigned i = 0; i < 256; ++i) pairs[i] = {field(i >> 4), field(i)};
    }
};
constexpr CrTable cr_table{};

inline void restore_cr(fepor::CRF (&cr)[8], const uint8_t* bytes) {
    for (int i = 0; i < 4; ++i) std::memcpy(cr + 2 * i, &cr_table.pairs[bytes[i]], sizeof(CrPair));
}

inline uint32_t save_cr(const fepor::CRF (&cr)[8]) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    // Each flag is a byte containing 0 or 1. Weight them by 8,4,2,1
    // in the high byte. Preserve mfcr semantics for noncanonical bytes.
    uint32_t out = 0, flags = 0;
    for (int i = 0; i < 8; ++i) {
        uint32_t v;
        std::memcpy(&v, &cr[i], 4);
        flags |= v;
        out = (out << 4) | ((v * 0x08040201u) >> 24);
    }
    if (__builtin_expect((flags & 0xfefefefeu) == 0, 1)) return out;
#endif
    return fepor::mfcr(cr);
}

/// Load the registers an OSLoadContext would restore. Exception contexts restore everything.
inline void restore(fepor::Context* c, uint32_t ctx) {
    Machine& m = machine();
    uint8_t* ram = m.ram.data();
    const uint32_t p = ctx & 0x3FFFFFFFu;
    if (__builtin_expect(p > kRamSize - 0x200, 0)) {
        restore_wrapped(c, ctx);
        return;
    }
    // Normal case: the whole OSContext lies inside MEM1, so each field is one
    // unaligned big-endian read with no per-field address masking.
    const uint8_t* q = ram + p;
    auto rd = [q](uint32_t off) {
        uint32_t v;
        std::memcpy(&v, q + off, 4);
        return __builtin_bswap32(v);
    };
    c->r[0] = rd(0);
    c->r[1] = rd(4);
    c->r[2] = rd(8);
    const uint16_t state = (uint16_t)((uint16_t)q[kOffState] << 8 | q[kOffState + 1]);
    int first = 13;
    if (state & kStateExc) {
        ram[p + kOffState] = (uint8_t)((state & ~kStateExc) >> 8);
        ram[p + kOffState + 1] = (uint8_t)(state & ~kStateExc);
        first = 5;
    }
    for (int i = first; i < 32; i++) c->r[i] = rd(4u * (uint32_t)i);
    for (int i = 1; i < 8; i++) c->spr[kSprGqr0 + i] = rd(kOffGqr + 4u * (uint32_t)i);
    restore_cr(c->cr, q + kOffCr);
    c->lr = rd(kOffLr);
    c->ctr = rd(kOffCtr);
    c->xer = fepor::xer_unpack(rd(kOffXer));
    c->msr = rd(kOffSrr1);
    if (m.trace.irq) {
        log_printf("restore ctx %08x msr 0x%x lr %08x sp %08x\n", ctx, c->msr, c->lr, c->r[1]);
    }
    c->r[4] = rd(0x10);
    c->r[3] = rd(0xC);
}

}  // namespace

bool hle_run(fepor::HostFn f, fepor::Context* c) {
    std::jmp_buf here;
    std::jmp_buf* const outer = sched_set_catcher(&here);
    const bool unwound = setjmp(here) != 0;
    if (!unwound) f(*c);
    sched_set_catcher(outer);
    return unwound;
}

void hle_dump_log() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    for (const std::string& m : g_log) log_printf("  switch: %s\n", m.c_str());
}

}  // namespace fepor::rt

void fepor::unwind() {
    std::jmp_buf* const to = fepor::rt::sched_set_catcher(nullptr);
    if (!to) fepor::rt::abi_die_str("unwinding a guest thread that nothing waits for");
    std::longjmp(*to, 1);
}

// ---- the two runtime-implemented SDK functions (C ABI, called from generated code) ----

extern "C" void fepor_hle_OSSaveContext(fepor::Context* c) {
    using namespace fepor::rt;
    Machine& m = machine();
    uint8_t* ram = m.ram.data();
    const uint32_t ctx = c->r[3];
    const uint32_t p = ctx & 0x3FFFFFFFu;
    auto body = [&](auto&& wr) {
        for (int i = 13; i < 32; i++) wr(4u * (uint32_t)i, c->r[i]);
        for (int i = 1; i < 8; i++) wr(kOffGqr + 4u * (uint32_t)i, c->spr[kSprGqr0 + i]);
        wr(kOffCr, save_cr(c->cr));
        wr(kOffLr, c->lr);
        wr(kOffSrr0, c->lr);
        wr(kOffSrr1, c->msr);
        if (m.trace.irq) {
            log_printf("save ctx %08x msr 0x%x lr %08x sp %08x\n", ctx, c->msr, c->lr, c->r[1]);
        }
        wr(kOffCtr, c->ctr);
        wr(kOffXer, fepor::xer_pack(c->xer));
        wr(4, c->r[1]);
        wr(8, c->r[2]);
        wr(0xC, 1);  // the value r3 has when the context is loaded
    };
    if (__builtin_expect(p <= kRamSize - 0x200, 1)) {
        uint8_t* q = ram + p;
        body([q](uint32_t off, uint32_t v) {
            v = __builtin_bswap32(v);
            std::memcpy(q + off, &v, 4);
        });
    } else {
        body([ram, p](uint32_t off, uint32_t v) {
            v = __builtin_bswap32(v);
            std::memcpy(ram + ((p + off) & 0x3FFFFFFFu), &v, 4);
        });
    }
    sched_set_last_save(sched_current(), ctx);
    c->r[3] = 0;
    if (__builtin_expect(g_state_request.load(std::memory_order_relaxed) != 0, 0)) state_try_save(*c);
}

extern "C" void fepor_hle_OSLoadContext(fepor::Context* c) {
    using namespace fepor::rt;
    Machine& m = machine();
    const uint32_t target = c->r[3];
    save_cpu_sprs(c);
    if (target == 0) {
        uint32_t sp = c->r[1];
        std::string chain = fmt("lr=%08x", c->lr);
        for (int i = 0; i < 10; i++) {
            if (sp < 0x80000000u || sp >= 0x81800000u) break;
            const uint32_t back = m.read_u32(sp);
            chain += fmt(" %08x", m.read_u32(back + 4));
            sp = back;
        }
        hle_dump_log();
        abi_die_str(fmt("OSLoadContext(NULL) from %s; current thread %08x", chain.c_str(), m.read_u32(0x800000E4)));
    }
    const int me = sched_current();
    const ParkToken token = sched_token(me);
    const bool in_irq = token.valid && token.after_irq;
    const bool self = token.valid && token.ctx == target;
    if (m.trace.switch_log) {
        log_switch(fmt("thread#%d lr=%08x load 0x%x token %s parked_at %d", me, c->lr, target,
                       token.valid ? (token.after_irq ? "AfterIrq" : "AtSave") : "none",
                       self ? -1 : sched_parked_at(target)));
    }

    if (self) {
        // The thread picked itself again: continue where it saved (or where it was interrupted).
        restore(c, target);
        c->spr[kSprHleStatus] = in_irq ? 1u : 0u;
        return;
    }

    // Look up the target and switch under one lock (common case: a parked thread).
    int other = sched_try_switch(me, target, token);
    bool alive;
    if (other >= 0) {
        alive = true;
    } else {
        // A context nobody has run from yet: a new thread starting at its saved PC.
        auto nc = std::make_unique<fepor::Context>();
        *nc = fepor::Context{};
        nc->spr[287] = 0x00083214u;  // Gekko PVR
        nc->ram = m.ram_ptr();
        restore(nc.get(), target);
        load_cpu_sprs(nc.get());
        const uint32_t entry = m.read_u32(target + kOffSrr0);
        alive = sched_spawn_and_switch(me, token, std::move(nc), [entry](fepor::Context* cp) {
            sched_set_entry(entry);
            fepor::HostFn f = abi_find_function(entry);
            if (!f) {
                abi_die_str(fmt("new thread entry 0x%08x (context) has no generated function", entry));
            }
            if (hle_run(f, cp) && sched_unwinding()) return;
            // thread functions return into the SDK's exit stub (OSExitThread)
            const uint32_t ret = cp->lr;
            if (fepor::HostFn g = abi_find_function(ret)) hle_run(g, cp);
        });
    }
    if (!alive) {
        sched_set_unwinding();
        c->spr[kSprHleStatus] = 1;
        return;
    }

    // Resumed by someone else's OSLoadContext.
    const ParkToken tok = sched_woken_as(me);
    if (!tok.valid) abi_die_str("a thread without a context was resumed");
    if (m.trace.switch_log) {
        log_switch(fmt("thread#%d resumed from 0x%x as %s", me, tok.ctx, tok.after_irq ? "AfterIrq" : "AtSave"));
    }
    restore(c, tok.ctx);
    load_cpu_sprs(c);
    c->spr[kSprHleStatus] = tok.after_irq ? 1u : 0u;
}

// ---- Soft reset
namespace fepor::rt {
namespace {
std::jmp_buf g_restart;
enum { kReset = 1, kLoadState = 2 };
uint32_t (*g_reboot)() = nullptr;
}  // namespace

void guest_run(uint32_t start, uint32_t (*reboot)()) {
    static uint32_t entry;  // static: must survive the longjmp
    entry = start;
    g_reboot = reboot;
    // The game jumps back here from whichever guest thread asked for the reset.
    // Its other stacks are never entered again; sched_init() frees them. Guest
    // frames own no host resources, so nothing is lost by skipping them.
    const int why = setjmp(g_restart);
    if (why == kReset) {
        entry = g_reboot();
        if (entry == 0) die("soft reset: the game could not be started again");
    }
    static fepor::Context ctx;
    ctx = {};
    ctx.ram = machine().ram_ptr();
    ctx.spr[287] = 0x00083214u;  // Gekko PVR
    sched_init(&ctx);
    if (why == kLoadState) state_enter();
    sched_set_entry(entry);
    fepor::HostFn f = abi_find_function(entry);
    if (!f) die("entry point %08x has no generated function", entry);
    hle_run(f, &ctx);
    if (sched_unwinding()) sched_serve_boot();
    log_printf("guest: the entry point %08x returned\n", entry);
}

void guest_leave_for_state() { std::longjmp(g_restart, kLoadState); }

// A thread of a save state gets its first turn: go on where it stopped, in the
// original instructions until its calls in progress are done.
void resume_saved(const SavedThread& t, fepor::Context* c) {
    if (t.after_irq) {  // the idle thread, see sched_export()
        const ParkToken token = sched_woken_as(sched_current());
        restore(c, token.ctx);
        load_cpu_sprs(c);
        c->r[1] = (machine().read_u32(token.ctx + 0x304) - 8) & ~7u;  // OSThread.stackBase
        c->spr[kSprHleStatus] = 0;
        abi_find_function(t.entry)(*c);
        return;
    }
    if (!t.running) {
        const ParkToken token = sched_woken_as(sched_current());
        restore(c, token.ctx);
        load_cpu_sprs(c);
        c->spr[kSprHleStatus] = 0;
    }
    interpret(*c, c->lr);
}

void request_soft_reset() {
    // The "reset button was pressed and released" flag of the game's own check,
    // which runs once a frame (0x8005ae78 in GFEE01).
    machine().ram[0x3672e3] = 1;
}
}  // namespace fepor::rt

extern "C" void fepor_os_reset(fepor::Context* c) {
    using namespace fepor::rt;
    if (!g_reboot) die("OSResetSystem(%u, %#x) from %08x", c->r[3], c->r[4], c->lr);
    log_printf("guest: soft reset (code %#x)\n", c->r[4]);
    std::longjmp(g_restart, kReset);
}

// Native replacement for the guest THPVideoDecode (0x8023C56C, Dolphin SDK THP
// library). Decodes the original THP frame with FFmpeg's THP decoder and writes
// GX_TF_I8 tiled Y/U/V planes into the guest's buffers.
extern "C" void fepor_hle_THPVideoDecode(fepor::Context* c) {
    using namespace fepor::rt;
    Machine& m = machine();
    auto gp = [&m](uint32_t a) -> uint8_t* {
        const uint32_t p = a & 0x3FFFFFFFu;
        return p < m.ram.size() ? m.ram_ptr() + p : nullptr;
    };
    uint8_t* file = gp(c->r[3]);
    uint8_t* ty = gp(c->r[4]);
    uint8_t* tu = gp(c->r[5]);
    uint8_t* tv = gp(c->r[6]);
    if (!file || !ty || !tu || !tv) {
        log_printf("THP: bad arguments file=%08x Y=%08x U=%08x V=%08x\n", c->r[3], c->r[4], c->r[5], c->r[6]);
        c->r[3] = (uint32_t)-1;
        return;
    }
    // The game player keeps the current frame's byte size in r25 (it reads it
    // after this call to advance to the next frame); valid across the call.
    int len = 0;
    const uint32_t r25 = c->r[25];
    if (r25 >= 0x80000000u && r25 < 0x82000000u) {
        len = (int)m.read_u32(r25 & ~3u);
    }
    int w = 0, h = 0;
    const auto thp_start = profile_ns();
    display_movie(now_ns());
    const int rc = nxthp_decode(file, len, ty, tu, tv, &w, &h);
    static int calls = 0, errs = 0;
    calls++;
    if (rc != 0) {
        errs++;
        if (errs <= 4) log_printf("THP: native decode failed (%d) file=%08x frame %d\n", rc, c->r[3], calls);
    } else {
        static unsigned frames = 0;
        static uint64_t elapsed = 0;
        elapsed += profile_ns() - thp_start;
        if (++frames == 1) log_printf("THP: native decode active, first frame %dx%d\n", w, h);
        if (frames % 60 == 0) {
            log_printf("THP: %u decoded, %d errors, last 60 avg %.2f ms/frame\n", frames, errs,
                       double(elapsed) / 60000000.0);
            elapsed = 0;
        }
        const uint32_t luma = (uint32_t)(w * h);
        fepor::memory_written(c->r[4], luma);
        fepor::memory_written(c->r[5], luma / 4);
        fepor::memory_written(c->r[6], luma / 4);
    }
    c->r[3] = (uint32_t)rc;
}

// Guest OSReport (0x80205fac) mirrored into the log. The game's own
// warnings (for example "ABORTING FRAME" when the draw-done token times out
// at the end of a map frame) appear nowhere else. Integer arguments come
// from r4..r10; float arguments are not decoded. Rate limited so a chatty
// caller cannot stall the guest thread on SD writes.
extern "C" void fepor_osreport(fepor::Context* c) {
    using namespace fepor::rt;
    static uint64_t window = 0;
    static unsigned lines = 0, dropped = 0;
    const uint64_t now = profile_ns();
    if (now - window >= 2000000000ull) {
        if (dropped) log_printf("osreport: %u lines dropped\n", dropped);
        window = now;
        lines = dropped = 0;
    }
    if (++lines > 32) {
        ++dropped;
        return;
    }
    const uint8_t* ram = machine().ram.data();
    auto gstr = [&](uint32_t ea, char* out, size_t cap) {
        size_t n = 0;
        const uint32_t p = ea & 0x3FFFFFFFu;
        while (n + 1 < cap && p + n < kRamSize && ram[p + n]) {
            out[n] = (char)ram[p + n];
            ++n;
        }
        out[n] = 0;
    };
    char fmt[256], out[512];
    gstr(c->r[3], fmt, sizeof fmt);
    size_t o = 0;
    int arg = 4;
    auto put = [&](const char* t) {
        while (*t && o + 1 < sizeof out) out[o++] = *t++;
    };
    for (const char* f = fmt; *f && o + 1 < sizeof out; ++f) {
        if (*f != '%') {
            out[o++] = *f;
            continue;
        }
        // Copy flags/width/precision, drop length modifiers, then format one argument.
        char spec[16] = "%";
        size_t k = 1;
        ++f;
        while (*f && std::strchr("-+ #0123456789.", *f) && k < 10) spec[k++] = *f++;
        while (*f && std::strchr("hlLqjzt", *f)) ++f;
        if (!*f) break;
        const char conv = *f;
        char tmp[300];
        if (conv == '%') {
            put("%");
            continue;
        }
        if (std::strchr("eEfgGaA", conv)) {
            put("<float>");
            continue;
        }
        const uint32_t v = arg <= 10 ? c->r[arg++] : 0;
        if (conv == 's') {
            char sv[256];
            gstr(v, sv, sizeof sv);
            spec[k++] = 's';
            spec[k] = 0;
            std::snprintf(tmp, sizeof tmp, spec, sv);
        } else if (std::strchr("diuxXoc", conv)) {
            spec[k++] = conv;
            spec[k] = 0;
            if (conv == 'd' || conv == 'i') std::snprintf(tmp, sizeof tmp, spec, (int)v);
            else std::snprintf(tmp, sizeof tmp, spec, (unsigned)v);
        } else if (conv == 'p') {
            std::snprintf(tmp, sizeof tmp, "0x%08x", (unsigned)v);
        } else {
            tmp[0] = conv;
            tmp[1] = 0;
        }
        put(tmp);
    }
    while (o && (out[o - 1] == '\n' || out[o - 1] == '\r')) --o;
    out[o] = 0;
    log_printf("osreport: %s\n", out);
}
