// SPDX-License-Identifier: GPL-2.0-or-later
// Hardware registers at 0xCC000000 (port of reference/fepor-recomp/crates/runtime/src/hw.rs):
// VI retrace timing, PI interrupt cause/mask, PE token/finish flags, the GX
// write-gather pipe (fed to the GX decoder in gx.cpp), the EFB peek/poke
// window, the locked cache, and the EXI/SI/DSP/DI/AI register windows.
// Patches, cheats, save states and speed steering are left out.
#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/state_io.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fepor::rt {
namespace {

constexpr uint32_t kPhysBase = 0x0C000000;
constexpr size_t kSpan = 0x9000;

constexpr uint32_t kAiStart = 0x6C00, kAiEnd = 0x6D00;
constexpr uint32_t kDiStart = 0x6000, kDiEnd = 0x6100;
constexpr uint32_t kDspStart = 0x5000, kDspEnd = 0x5100;
constexpr uint32_t kExiStart = 0x6800, kExiEnd = 0x6C00;
constexpr uint32_t kFifoStart = 0x8000;
constexpr uint32_t kSiStart = 0x6400, kSiEnd = 0x6500;
constexpr uint32_t kPiChipId = 0x3024;
constexpr uint32_t kCpControl = 0x0002;  // bit 4 links the CPU's FIFO to the GPU
constexpr uint32_t kPiFifoBase = 0x300C, kPiFifoEnd = 0x3010, kPiFifoWptr = 0x3014;
constexpr uint32_t kPiIntsr = 0x3000;
constexpr uint32_t kPiIntmsk = 0x3004;
constexpr uint32_t kViDi = 0x2030;
constexpr uint32_t kViDcr = 0x2002;
constexpr uint32_t kViDiEnd = 0x2040;
constexpr uint32_t kViIntStatus = 1u << 31;
constexpr uint32_t kViIntEnable = 1u << 28;
constexpr uint32_t kPeIntsr = 0x100A;
constexpr uint32_t kPeTokenReg = 0x100E;
constexpr uint32_t kLockedBase = 0xE0000000;
constexpr size_t kLockedSize = 0x4000;
constexpr uint32_t kEfbFarZ = 0x00FFFFFF;
constexpr size_t kRamTotal = kRamSize + kRamSlack;

uint32_t be32(const uint8_t* b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | (uint32_t)b[3];
}

bool env_trace_has(const char* key, bool all_counts) {
    const char* env = std::getenv("FEPOR_TRACE");
    if (!env) return false;
    const std::string v(env);
    size_t pos = 0;
    while (pos <= v.size()) {
        const size_t comma = v.find(',', pos);
        std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        if (item == key || (all_counts && item == "all")) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

const char* block_name(uint32_t off) {
    switch (off >> 8) {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03:
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07:
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B:
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: return "CP";
        case 0x10:
        case 0x11:
        case 0x12:
        case 0x13:
        case 0x14:
        case 0x15:
        case 0x16:
        case 0x17:
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B:
        case 0x1C:
        case 0x1D:
        case 0x1E:
        case 0x1F: return "PE";
        case 0x20:
        case 0x21:
        case 0x22:
        case 0x23:
        case 0x24:
        case 0x25:
        case 0x26:
        case 0x27:
        case 0x28:
        case 0x29:
        case 0x2A:
        case 0x2B:
        case 0x2C:
        case 0x2D:
        case 0x2E:
        case 0x2F: return "VI";
        case 0x30:
        case 0x31:
        case 0x32:
        case 0x33:
        case 0x34:
        case 0x35:
        case 0x36:
        case 0x37:
        case 0x38:
        case 0x39:
        case 0x3A:
        case 0x3B:
        case 0x3C:
        case 0x3D:
        case 0x3E:
        case 0x3F: return "PI";
        case 0x40:
        case 0x41:
        case 0x42:
        case 0x43:
        case 0x44:
        case 0x45:
        case 0x46:
        case 0x47:
        case 0x48:
        case 0x49:
        case 0x4A:
        case 0x4B:
        case 0x4C:
        case 0x4D:
        case 0x4E:
        case 0x4F: return "MI";
        case 0x50:
        case 0x51:
        case 0x52:
        case 0x53:
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57:
        case 0x58:
        case 0x59:
        case 0x5A:
        case 0x5B:
        case 0x5C:
        case 0x5D:
        case 0x5E:
        case 0x5F: return "DSP";
        case 0x60:
        case 0x61:
        case 0x62:
        case 0x63: return "DI";
        case 0x64:
        case 0x65:
        case 0x66:
        case 0x67: return "SI";
        case 0x68:
        case 0x69:
        case 0x6A:
        case 0x6B: return "EXI";
        case 0x6C:
        case 0x6D:
        case 0x6E:
        case 0x6F: return "AI";
        case 0x80:
        case 0x81:
        case 0x82:
        case 0x83:
        case 0x84:
        case 0x85:
        case 0x86:
        case 0x87:
        case 0x88:
        case 0x89:
        case 0x8A:
        case 0x8B:
        case 0x8C:
        case 0x8D:
        case 0x8E:
        case 0x8F: return "GXFIFO";
        default: return "?";
    }
}

// ---- EFB peek/poke window (0xC8000000..0xC9000000), as in hw.rs.
struct EfbAccess {
    uint32_t x = 0, y = 0;
    int kind = 0;  // 0 colour, 1 depth, 2 other
};

bool efb_decode(uint32_t ea, EfbAccess& out) {
    if (ea < 0xC8000000u || ea >= 0xC9000000u) return false;
    out.x = (ea >> 2) & 0x3FFu;
    out.y = (ea >> 12) & 0x3FFu;
    const uint32_t t = (ea >> 22) & 3u;
    out.kind = t == 0 ? 0 : t == 1 ? 1 : 2;
    return true;
}

}  // namespace

namespace {

// GX write-gather pipe buffer. Real hardware hands the stream to the command
// processor in 32-byte bursts; decoding is deferred until a batch fills up or
// the guest makes a hardware register access, which keeps the same ordering
// the hardware gives and cuts the per-burst decode calls by two orders of
// magnitude. Interrupt polls hand buffered commands to the worker without
// waiting, so the guest CPU and GX decode overlap. One machine per process,
// so file-scope storage is fine.
constexpr uint32_t kGxChunkSize = 4096;
constexpr uint32_t kGxChunks = 64;  // 256 KiB pipeline between the guest CPU and the GX worker
                                    // (the 3D scenes push ~4200 draws, a few MB of commands, per frame
                                    // in 4 KiB bursts; 64 KiB left the guest stalling on the worker often)

constexpr uint8_t kEfbNotePeekNoPixel = 1;
constexpr uint8_t kEfbNoteOdd = 2;
constexpr uint8_t kEfbNotePoke = 4;

class NullAudioSink final : public AudioSink {
public:
    void push(uint32_t, const int16_t*, size_t) override {}
};

// Forwards to the real sink while noting the events that raise pixel-engine interrupts.
struct TapSink final : GxSink {
    GxSink* inner = nullptr;
    // Only the VI thread publishes. All histogram state belongs to the GX worker.
    std::atomic<uint32_t> vi_count{0};
    uint32_t last_vi = 0, gaps[4] = {};
    uint64_t start_ns = 0;
    void record_frame() {
        const uint32_t vi = vi_count.load(std::memory_order_relaxed);
        const uint64_t now = profile_ns();
        if (start_ns) {
            ++gaps[std::min<uint32_t>(vi - last_vi, 3)];
            if (now - start_ns >= 2000000000ull) {
                log_printf("pacing: VI ticks between XFB copies: 0=%u 1=%u 2=%u 3+=%u over %llu ms\n", gaps[0], gaps[1],
                           gaps[2], gaps[3], (unsigned long long)((now - start_ns) / 1000000));
                for (auto& n : gaps) n = 0;
                start_ns = now;
            }
        } else {
            start_ns = now;
        }
        last_vi = vi;
    }
    bool finish = false;
    bool has_token = false;
    uint16_t token = 0;
    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        if (inner) inner->on_draw(d, ram, tluts);
    }
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        if (c.to_xfb) record_frame();
        if (inner) inner->on_copy(c, ram, tluts);
    }
    void on_finish() override {
        finish = true;
        if (inner) inner->on_finish();
    }
    void on_idle() override {
        if (inner) inner->on_idle();
    }
    void on_token(uint16_t t) override {
        has_token = true;
        token = t;
        if (inner) inner->on_token(t);
    }
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner ? inner->peek_efb(x, y, depth, out) : false;
    }
};

}  // namespace

struct Hw::Impl {
    std::vector<uint8_t> mem;     // register storage, kSpan bytes
    std::vector<uint8_t> locked;  // locked cache, 16 KiB at 0xE0000000
    Di di;
    Exi exi;
    Si si;
    Dsp dsp;
    Ai ai;
    Gx gx;
    uint32_t vi_di[4] = {};
    uint64_t vi_next = 0;
    uint64_t vi_period = 16683000;
    uint64_t retraces = 0;
    std::unique_ptr<GxSink> sink;
    TapSink tap;  // reused by every burst (was constructed per 32 bytes)
    AudioSink* audio = nullptr;
    // The game records a display list by pointing the CPU FIFO at a buffer and unlinking it from the GPU.
    bool gx_linked = false;
    bool gx_recording = false;
    uint32_t gx_gather_len = 0;
    uint8_t gx_gather[32] = {};
    uint16_t pe_intsr = 0;
    uint16_t pe_token = 0;
    bool pe_finish_pending = false;
    // Flags raised by the GX worker thread; the guest thread absorbs them into
    // pe_intsr/pe_token/pe_finish_pending (bit 0 = token, bit 1 = finish).
    std::atomic<uint32_t> pe_async{0};
    std::atomic<uint16_t> pe_async_token{0};
    uint8_t* ram_ptr = nullptr;  // last main-RAM pointer passed in (for deferred flushes)
    uint8_t efb_noted = 0;
    bool trace_hw = false, trace_vi = false, trace_gx = false;
    bool has_limit = false;
    uint64_t limit = 0;
    uint64_t accesses = 0;
    // FEPOR_TRACE=vi line state.
    bool vi_trace_started = false;
    std::chrono::steady_clock::time_point vi_trace_at;
    uint64_t vi_trace_retraces = 0;
    uint64_t vi_trace_frames = 0;

    // GX worker: the guest thread appends raw FIFO bytes to a chunk ring and
    // the worker decodes them (and builds draw events) on another core.
    std::vector<uint8_t> gx_slot_mem;
    uint32_t gx_slot_len[kGxChunks] = {};
    uint8_t* gx_slot_ram[kGxChunks] = {};
    uint32_t gx_prod = 0, gx_cons = 0, gx_pending = 0;
    // Under gx_mu. On the Switch every notify is a system call, waiter or not.
    bool gx_worker_asleep = false, gx_guest_waits = false;
    uint32_t gx_cur_len = 0;        // guest thread only
    uint8_t* gx_cur_mem = nullptr;  // guest thread only: current chunk destination (valid while gx_cur_len != 0)
    bool gx_stop = false;
    std::atomic<uint32_t> gx_active{0};
    std::mutex gx_mu;
    std::condition_variable gx_work_cv, gx_done_cv;
    std::thread gx_thread;

    Impl() : mem(kSpan, 0), locked(kLockedSize, 0), gx_slot_mem((size_t)kGxChunks * kGxChunkSize) {
        // Generated code reaches the locked cache inline through this
        // pointer (ppc.h lc_ptr); the vector is never resized.
        static_assert(kLockedSize == fepor::kLcSize && kLockedBase == fepor::kLcBase);
        fepor_lc = locked.data();
    }
};

Hw::Impl* g_hw_impl = nullptr;

namespace {

void absorb_pe(Hw::Impl& s);

void efb_note(Hw::Impl& s, uint8_t bit, const std::string& what) {
    if ((s.efb_noted & bit) == 0) {
        s.efb_noted |= bit;
        log_printf("efb: %s (logged once)\n", what.c_str());
    }
}

uint32_t efb_read(Hw::Impl& s, uint32_t ea, const EfbAccess& a, uint32_t size) {
    if (size != 4 || a.kind == 2) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "read of 0x%08x (%u bytes) is not a GXPeek; answered 0", ea, size);
        efb_note(s, kEfbNoteOdd, msg);
        return 0;
    }
    const bool depth = a.kind == 1;
    uint32_t v = 0;
    if (s.sink && s.sink->peek_efb(a.x, a.y, depth, v)) return v;
    char msg[160];
    std::snprintf(msg, sizeof msg, "peek at (%u, %u) cannot be read (no renderer, or outside the EFB); answered %s",
                  a.x, a.y, depth ? "far Z 0xffffff" : "0");
    efb_note(s, kEfbNotePeekNoPixel, msg);
    return depth ? kEfbFarZ : 0;
}

void trace_vi_line(Hw::Impl& s) {
    const auto now = std::chrono::steady_clock::now();
    if (!s.vi_trace_started) {
        s.vi_trace_started = true;
        s.vi_trace_at = now;
        s.vi_trace_retraces = s.retraces;
        s.vi_trace_frames = g_stats.game_frames;
        return;
    }
    const double secs = std::chrono::duration<double>(now - s.vi_trace_at).count();
    if (secs < 1.0) return;
    log_printf("vi: %.1f retraces/s, %.1f game frames/s; %llu retraces, %llu thread switches\n",
               (double)(s.retraces - s.vi_trace_retraces) / secs,
               (double)(g_stats.game_frames - s.vi_trace_frames) / secs, (unsigned long long)s.retraces,
               (unsigned long long)sched_switches());
    s.vi_trace_at = now;
    s.vi_trace_retraces = s.retraces;
    s.vi_trace_frames = g_stats.game_frames;
}

// Advance the video timing: raises the retrace interrupt flags (hw.rs vi_tick).
void vi_tick(Hw::Impl& s, uint64_t now) {
    while (now >= s.vi_next) {
        s.vi_next = s.vi_period == 16683000u ? display_next_vi(s.vi_next, s.vi_period) : s.vi_next + s.vi_period;
        s.retraces += 1;
        g_stats.retraces = s.retraces;
        s.tap.vi_count.store((uint32_t)s.retraces, std::memory_order_relaxed);
        s.si.retrace(s.retraces);
        for (int i = 0; i < 4; i++) {
            if ((s.vi_di[i] & kViIntEnable) != 0) s.vi_di[i] |= kViIntStatus;
        }
        if (s.trace_vi) trace_vi_line(s);
    }
}

// Interrupt cause bits as the PI reports them (one clock read for VI and DSP).
uint32_t pi_cause_at(Hw::Impl& s, uint64_t now) {
    vi_tick(s, now);
    s.dsp.tick_at((uint32_t)s.ai.rate(), now);
    absorb_pe(s);
    if (s.pe_finish_pending && (s.pe_intsr & 4) == 0) {
        s.pe_finish_pending = false;
        s.pe_intsr |= 8;
    }
    uint32_t cause = 0;
    if (s.di.interrupt_pending()) cause |= 1u << 2;
    if (s.si.interrupt_pending()) cause |= 1u << 3;
    if (s.exi.interrupt_pending()) cause |= 1u << 4;
    if (s.dsp.interrupt_pending()) cause |= 1u << 6;
    bool vi_pending = false;
    for (int i = 0; i < 4; i++) {
        if ((s.vi_di[i] & kViIntStatus) != 0 && (s.vi_di[i] & kViIntEnable) != 0) vi_pending = true;
    }
    if (vi_pending) cause |= 1u << 8;
    if ((s.pe_intsr & 0b0101u) == 0b0101u) cause |= 1u << 9;
    if ((s.pe_intsr & 0b1010u) == 0b1010u) cause |= 1u << 10;
    // The OS answers disc, controller and memory card interrupts before the audio
    // one. A real card is slow, so audio always gets its turn; this one finishes at
    // once, its next interrupt is always waiting, and a save or a card check left
    // the game without sound until it was over. Let audio go first.
    if (s.dsp.audio_due() && (be32(&s.mem[kPiIntmsk]) & (1u << 6)) != 0) cause &= ~(1u << 2 | 1u << 3 | 1u << 4);
    return cause;
}

uint32_t pi_cause(Hw::Impl& s) { return pi_cause_at(s, now_ns()); }

bool in_locked(uint32_t ea) { return ea >= kLockedBase && ea < kLockedBase + (uint32_t)kLockedSize; }

bool contains(uint32_t ea) {
    const uint32_t p = ea & 0x3FFFFFFFu;
    return (p >= kPhysBase && p < kPhysBase + (uint32_t)kSpan) || in_locked(ea);
}

uint32_t offset_of(uint32_t ea) { return (ea & 0x3FFFFFFFu) - kPhysBase; }

void count_access(Hw::Impl& s) {
    s.accesses += 1;
    if (s.has_limit && s.accesses > s.limit) {
        die("hardware access limit (%llu) reached: probable polling loop", (unsigned long long)s.limit);
    }
}

void gx_submit_locked(Hw::Impl& s) {
    const uint32_t slot = s.gx_prod % kGxChunks;
    uint8_t* ram = s.ram_ptr ? s.ram_ptr : machine().ram.data();
    s.ram_ptr = ram;
    s.gx_slot_len[slot] = s.gx_cur_len;
    s.gx_slot_ram[slot] = ram;
    s.gx_prod += 1;
    s.gx_pending += 1;
    s.gx_active.store(s.gx_pending, std::memory_order_release);
    if (s.gx_worker_asleep) {
        s.gx_worker_asleep = false;
        s.gx_work_cv.notify_one();
    }
    s.gx_cur_len = 0;
}

// Submit the current partial chunk without waiting for the worker.
void gx_submit_partial(Hw::Impl& s) {
    if (s.gx_cur_len == 0) return;
    std::lock_guard<std::mutex> lk(s.gx_mu);
    gx_submit_locked(s);
}

// Make sure the producer's current slot is not still used by the worker.
void gx_acquire_slot(Hw::Impl& s) {
    // Only this producer can increase occupancy. Acquire pairs with the
    // worker releasing its slot after decode, including at ring wraparound.
    if (s.gx_active.load(std::memory_order_acquire) < kGxChunks) return;
    std::unique_lock<std::mutex> lk(s.gx_mu);
    s.gx_guest_waits = true;
    s.gx_done_cv.wait(lk, [&] { return s.gx_stop || s.gx_pending < kGxChunks; });
    s.gx_guest_waits = false;
}

// Store recorded commands in guest memory, one 32-byte burst at a time like the write-gather pipe.
void gx_record(Hw::Impl& s, const uint8_t* src, uint32_t n) {
    uint8_t* ram = s.ram_ptr ? s.ram_ptr : machine().ram.data();
    for (uint32_t i = 0; i < n; i++) {
        s.gx_gather[s.gx_gather_len++] = src[i];
        if (s.gx_gather_len < sizeof s.gx_gather) continue;
        s.gx_gather_len = 0;
        const uint32_t reg = be32(&s.mem[kPiFifoWptr]);
        const uint32_t at = reg & 0x03FFFFE0u;
        if (at + 32 <= kRamTotal) {
            std::memcpy(ram + at, s.gx_gather, 32);
            fepor::memory_written(at, 32);
        }
        // The end register names the last burst of the buffer; after it the pointer wraps.
        const uint32_t next = at == (be32(&s.mem[kPiFifoEnd]) & 0x03FFFFE0u)
                                  ? (be32(&s.mem[kPiFifoBase]) & 0x03FFFFE0u) | 0x04000000u
                                  : (reg & 0x04000000u) | (at + 32);
        for (int b = 0; b < 4; b++) s.mem[kPiFifoWptr + b] = (uint8_t)(next >> (24 - 8 * b));
    }
}

void gx_append(Hw::Impl& s, const uint8_t* src, uint32_t n) {
    uint32_t off = s.gx_cur_len;
    // While recording gx_cur_len stays 0, so the inline fast path always ends up here.
    if (__builtin_expect(off == 0 && s.gx_recording, 0)) return gx_record(s, src, n);
    if (__builtin_expect(off + n > kGxChunkSize, 0)) {
        gx_submit_partial(s);
        off = 0;
    }
    if (off == 0) {
        gx_acquire_slot(s);
        s.gx_cur_mem = s.gx_slot_mem.data() + (size_t)(s.gx_prod % kGxChunks) * kGxChunkSize;
    }
    std::memcpy(s.gx_cur_mem + off, src, n);
    s.gx_cur_len = off + n;
}

void gx_worker_loop(Hw::Impl* sp) {
    Hw::Impl& s = *sp;
    pin_thread("gx worker", 1, -1);
    // Reuse the completion lock for the next dequeue. Decode outside it.
    std::unique_lock<std::mutex> lock(s.gx_mu);
    for (;;) {
        while (!s.gx_stop && s.gx_pending == 0) {
            s.gx_worker_asleep = true;
            s.gx_work_cv.wait(lock);
        }
        s.gx_worker_asleep = false;
        if (s.gx_pending == 0 && s.gx_stop) break;
        const uint32_t slot = s.gx_cons % kGxChunks;
        const uint32_t len = s.gx_slot_len[slot];
        uint8_t* ram = s.gx_slot_ram[slot];
        lock.unlock();
        TapSink& tap = s.tap;
        tap.finish = false;
        tap.has_token = false;
        const uint64_t t0 = profile_ns();
        s.gx.feed(s.gx_slot_mem.data() + (size_t)slot * kGxChunkSize, len, ram, &tap);
        if (s.gx_active.load(std::memory_order_relaxed) == 1) tap.on_idle();  // this was the last one
        g_guest_perf.gx_feed_ns.fetch_add(profile_ns() - t0, std::memory_order_relaxed);
        if (s.trace_gx && tap.finish) {
            std::fprintf(stderr, "gx: draw done; draws %llu vertices %llu copies %llu unknown %llu bytes %llu\n",
                         (unsigned long long)s.gx.stats.draws, (unsigned long long)s.gx.stats.vertices,
                         (unsigned long long)s.gx.stats.copies, (unsigned long long)s.gx.stats.unknown,
                         (unsigned long long)s.gx.stats.bytes);
        }
        // The guest thread owns pe_intsr/pe_token/pe_finish_pending; pass the
        // worker's token/finish on through atomics so polling never waits for
        // every queued GX command.
        if (tap.has_token) s.pe_async_token.store(tap.token, std::memory_order_relaxed);
        uint32_t bits = 0;
        if (tap.has_token) bits |= 1u;
        if (tap.finish) bits |= 2u;
        if (bits != 0) s.pe_async.fetch_or(bits, std::memory_order_release);
        {
            lock.lock();
            s.gx_cons += 1;
            s.gx_pending -= 1;
            s.gx_active.store(s.gx_pending, std::memory_order_release);
            if (s.gx_guest_waits) s.gx_done_cv.notify_all();
        }
    }
}

void gx_stop(Hw::Impl& s) {
    {
        std::lock_guard<std::mutex> lk(s.gx_mu);
        s.gx_stop = true;
    }
    s.gx_work_cv.notify_all();
    if (s.gx_thread.joinable()) s.gx_thread.join();
}

// Guest thread: move the GX worker's token/finish flags into the device state.
void absorb_pe(Hw::Impl& s) {
    const uint32_t f = s.pe_async.exchange(0, std::memory_order_acquire);
    if ((f & 1u) != 0) {
        s.pe_token = s.pe_async_token.load(std::memory_order_relaxed);
        s.pe_intsr |= 4;
    }
    if ((f & 2u) != 0) s.pe_finish_pending = true;
}

// Guest thread only. Report actual blocking time by register class.
void flush_pending(Hw::Impl& s, bool peek) {
    if (s.gx_cur_len == 0 && s.gx_active.load(std::memory_order_acquire) == 0) {
        absorb_pe(s);
        return;
    }
    gx_submit_partial(s);
    if (s.gx_active.load(std::memory_order_acquire) != 0) {
        const uint64_t t0 = profile_ns();
        {
            std::unique_lock<std::mutex> lk(s.gx_mu);
            s.gx_guest_waits = true;
            s.gx_done_cv.wait(lk, [&] { return s.gx_pending == 0; });
            s.gx_guest_waits = false;
        }
        const uint64_t now = profile_ns(), dt = now - t0;
        g_guest_perf.flush_wait_ns.fetch_add(dt, std::memory_order_relaxed);
        static uint64_t last = t0, waits[2] = {}, ns[2] = {};
        ++waits[peek];
        ns[peek] += dt;
        if (now - last >= 2000000000ULL) {
            log_printf("gx waits: PE writes %llu (%llu ms), EFB reads %llu (%llu ms) over %llu ms\n",
                       (unsigned long long)waits[0], (unsigned long long)(ns[0] / 1000000),
                       (unsigned long long)waits[1], (unsigned long long)(ns[1] / 1000000),
                       (unsigned long long)((now - last) / 1000000));
            last = now;
            waits[0] = waits[1] = ns[0] = ns[1] = 0;
        }
    }
    absorb_pe(s);
}

// Fast path for guest stores to the write-gather pipe (ppc.h calls this for
// 0xCC008000): append the bytes without the hardware register decode chain.
void fifo_push_fast_impl(uint32_t value, uint32_t size) {
    Hw::Impl* s = g_hw_impl;
    if (!s) return;
    // Hot path: a 32-bit FIFO word into the current (already acquired) chunk.
    // This runs for every GX command word the emulated game stores.
    if (__builtin_expect(size == 4, 1)) {
        const uint32_t b = __builtin_bswap32(value);
        const uint32_t off = s->gx_cur_len;
        if (__builtin_expect(off != 0 && off + 4 <= kGxChunkSize, 1)) {
            std::memcpy(s->gx_cur_mem + off, &b, 4);
            s->gx_cur_len = off + 4;
            return;
        }
        uint8_t tmp[4];
        std::memcpy(tmp, &b, 4);
        gx_append(*s, tmp, 4);
        return;
    }
    // Keep 8-bit opcodes and 16-bit indices on constant-size copies too.
    if (size == 2) {
        const uint16_t b = __builtin_bswap16((uint16_t)value);
        gx_append(*s, reinterpret_cast<const uint8_t*>(&b), 2);
    } else if (size == 1) {
        const uint8_t b = (uint8_t)value;
        gx_append(*s, &b, 1);
    }
}

// A store to the write-gather pipe: big-endian bytes, buffered for the command processor.
void pipe_push(Hw::Impl& s, uint32_t value, uint32_t size, uint8_t* ram) {
    uint8_t tmp[4];
    for (uint32_t i = 0; i < size; i++) tmp[i] = (uint8_t)(value >> (8 * (size - 1 - i)));
    s.ram_ptr = ram;
    gx_append(s, tmp, size);
}

}  // namespace

void fifo_push_fast(uint32_t value, uint32_t size) { fifo_push_fast_impl(value, size); }

// ---- CountingSink: default backend, counts what the game draws.

void CountingSink::on_copy(const GxCopyEfb& c, const uint8_t*, const GxTluts&) {
    if (c.to_xfb) {
        frames += 1;
        g_stats.game_frames += 1;
        static const bool trace = env_trace_has("gx", true);
        if (trace) {
            log_printf("gx: frame %llu copied to XFB at 0x%x\n", (unsigned long long)frames, c.dest);
        }
    }
}

// ---- Hw

Hw::Hw() : impl_(new Impl()) {
    Impl& s = *impl_;
    g_hw_impl = &s;
    s.trace_hw = env_trace_has("hw", true);
    s.trace_vi = env_trace_has("vi", true);
    s.trace_gx = env_trace_has("gxstats", false);
    s.sink.reset(new CountingSink());
    s.tap.inner = s.sink.get();
    s.vi_next = now_ns();
    s.gx_thread = std::thread([&s] { gx_worker_loop(&s); });
    if (const char* lim = std::getenv("FEPOR_HW_LIMIT")) {
        char* end = nullptr;
        const unsigned long long v = std::strtoull(lim, &end, 10);
        if (end != lim) {
            s.has_limit = true;
            s.limit = v;
        }
    }
}

Hw::~Hw() { gx_stop(*impl_); }

void Hw::set_video_mode(bool pal) { impl_->vi_period = pal ? 20000000u : 16683000u; }

bool Hw::interrupt_pending() { return interrupt_pending_at(now_ns()); }

bool Hw::interrupt_pending_at(uint64_t now) {
    Impl& s = *impl_;
    const uint32_t mask = be32(&s.mem[kPiIntmsk]);
    // Hand buffered commands to the GX worker on every poll so a partial
    // chunk never waits for the chunk to fill. Do not wait for the worker:
    // this poll runs every 200 us and waiting here made the guest CPU and the
    // GX decoder take turns instead of overlapping. The next poll sees any
    // token/finish flags the worker has set (the generated code keeps polling).
    if (s.gx_cur_len != 0) gx_submit_partial(s);
    return (pi_cause_at(s, now) & mask) != 0;
}

uint32_t Hw::read(uint32_t ea, uint32_t size) {
    Impl& s = *impl_;
    if (in_locked(ea)) {
        // Scratch memory the game uses constantly (skinning, GX): no register decoding, not counted.
        const size_t o = ea - kLockedBase;
        if (o + size > s.locked.size()) die("locked-cache read out of range at 0x%08x (%u bytes)", ea, size);
        uint32_t v = 0;
        for (uint32_t i = 0; i < size; i++) v = (v << 8) | s.locked[o + i];
        return v;
    }
    count_access(s);
    EfbAccess a;
    if (efb_decode(ea, a)) {
        flush_pending(s, true);  // EFB peeks observe GX output
        return efb_read(s, ea, a, size);
    }
    if (!contains(ea)) die("read of unmapped address 0x%08x (%u bytes)", ea, size);
    const uint32_t off = offset_of(ea);
    // Only reads that observe GX state wait for the GX worker. Other hardware
    // reads (audio, EXI, SI, VI) return while buffered GX commands decode.
    if (off == kPiIntsr) gx_submit_partial(s);
    if (off == kPeIntsr || off == kPeTokenReg) {
        // Read the last completed token/status, never a future completion.
        // Keep PE acknowledgements and EFB peeks synchronous.
        gx_submit_partial(s);
        absorb_pe(s);
    }
    uint32_t v = 0;
    if (off >= kExiStart && off < kExiEnd) {
        v = s.exi.read(off - kExiStart, size);
    } else if (off >= kSiStart && off < kSiEnd) {
        v = s.si.read(off - kSiStart, size);
    } else if (off >= kDspStart && off < kDspEnd) {
        v = s.dsp.read(off - kDspStart, size);
    } else if (off >= kDiStart && off < kDiEnd) {
        v = s.di.read(off - kDiStart, size);
    } else if (off >= kAiStart && off < kAiEnd && size == 4) {
        v = s.ai.read(off - kAiStart);
    } else if (off == kPeIntsr && size == 2) {
        v = s.pe_intsr;
    } else if (off == kPeTokenReg && size == 2) {
        v = s.pe_token;
    } else if (off == kPiChipId) {
        v = 0x246500B1u;
    } else if (off == kPiIntsr) {
        v = pi_cause(s);
    } else if (off >= kViDi && off < kViDiEnd) {
        const uint32_t w = s.vi_di[(off - kViDi) / 4];
        if (size == 4) {
            v = w;
        } else if (size == 2 && (off & 2) == 0) {
            v = w >> 16;
        } else {
            v = w & 0xFFFFu;
        }
    } else {
        const size_t o = off, n = size;
        if (o + n > s.mem.size()) die("hardware read past the register block at 0x%08x (%u bytes)", ea, size);
        for (size_t i = 0; i < n; i++) v = (v << 8) | s.mem[o + i];
    }
    if (s.trace_hw) {
        log_printf("hw read%u 0x%08x [%s] -> 0x%x\n", size * 8, ea, block_name(off), v);
    }
    return v;
}

void Hw::write(uint32_t ea, uint32_t value, uint32_t size, uint8_t* ram) {
    Impl& s = *impl_;
    if (in_locked(ea)) {
        const size_t o = ea - kLockedBase;
        if (o + size > s.locked.size()) die("locked-cache write out of range at 0x%08x (%u bytes)", ea, size);
        for (uint32_t i = 0; i < size; i++) s.locked[o + i] = (uint8_t)(value >> (8 * (size - 1 - i)));
        return;
    }
    count_access(s);
    if ((ea & 0x3FFFFFFFu) == kPhysBase + kFifoStart && !s.trace_hw) {
        // The write-gather pipe is most of what the game stores to hardware: no register decoding.
        s.ram_ptr = ram;
        pipe_push(s, value, size, ram);
        return;
    }
    EfbAccess a;
    if (efb_decode(ea, a)) {
        // GXPokeZ / GXPokeARGB: the renderer cannot write single pixels; the poke is dropped.
        char msg[128];
        std::snprintf(msg, sizeof msg, "poke 0x%x to 0x%08x (%u bytes) ignored", value, ea, size);
        efb_note(s, kEfbNotePoke, msg);
        return;
    }
    if (!contains(ea)) die("write of 0x%x to unmapped address 0x%08x (%u bytes)", value, ea, size);
    const uint32_t off = offset_of(ea);
    if (s.trace_hw) {
        log_printf("hw write%u 0x%08x [%s] <- 0x%x\n", size * 8, ea, block_name(off), value);
    }
    if (off >= kFifoStart) {
        // Every write into the FIFO window is write-gather pipe data.
        s.ram_ptr = ram;
        pipe_push(s, value, size, ram);
        return;
    }
    if (off == kPeIntsr) {
        // Acknowledge only flags already visible to the guest. Do not consume
        // newer worker events until after the current write-one-to-clear.
        const uint32_t ack = value & 12u;
        const bool visible = size == 2 && ack && (s.pe_intsr & ack) == ack && ((s.pe_intsr ^ value) & 3u) == 0;
        if (visible) {
            gx_submit_partial(s);
            static bool noted = false;
            if (!noted) {
                noted = true;
                log_printf("gx: asynchronous PE acknowledgement active\n");
            }
        } else {
            flush_pending(s, false);
        }
    }
    if (off == kCpControl && size == 2) {
        const bool linked = (value & 0x10u) != 0;
        if (linked != s.gx_linked) {
            gx_submit_partial(s);
            s.gx_recording = s.gx_linked && !linked;
            s.gx_gather_len = 0;  // what a flush leaves behind is padding
            s.gx_linked = linked;
        }
    }
    if (off == kViDcr && size == 2 && (value & 1) != 0) {
        // DCR.FMT: 1 = PAL timing (50 Hz); NTSC, MPAL and EURGB60 all run at 59.94 Hz.
        set_video_mode(((value >> 8) & 3) == 1);
    }
    if (off >= kExiStart && off < kExiEnd) {
        s.exi.write(off - kExiStart, value, ram);
    } else if (off >= kSiStart && off < kSiEnd) {
        s.si.write(off - kSiStart, value, size);
    } else if (off >= kDspStart && off < kDspEnd) {
        s.dsp.write(off - kDspStart, value, size, ram);
    } else if (off >= kDiStart && off < kDiEnd) {
        s.di.write(off - kDiStart, value, ram);
    } else if (off >= kAiStart && off < kAiEnd && size == 4) {
        s.ai.write(off - kAiStart, value);
    } else if (off == kPeIntsr && size == 2) {
        // Flags clear when written with 1; enables are storage.
        s.pe_intsr = (uint16_t)(((s.pe_intsr & (uint16_t)~0b0011u) | ((uint16_t)value & 0b0011u)) &
                                (uint16_t)~((uint16_t)value & 0b1100u));
    } else if (off >= kViDi && off < kViDiEnd) {
        // Each DIx is a 32-bit register the SDK writes as two halfwords. The interrupt status bit clears
        // when written with 0; the enable bit and the position are plain storage.
        uint32_t* di = &s.vi_di[(off - kViDi) / 4];
        uint32_t merged;
        if (size == 4) {
            merged = value;
        } else if (size == 2 && (off & 2) == 0) {
            merged = (value << 16) | (*di & 0xFFFFu);
        } else {
            merged = (*di & 0xFFFF0000u) | (value & 0xFFFFu);
        }
        *di = (merged & ~kViIntStatus) | (*di & kViIntStatus & merged);
    } else {
        const size_t o = off, n = size;
        if (o + n > s.mem.size()) die("hardware write past the register block at 0x%08x (%u bytes)", ea, size);
        for (size_t i = 0; i < n; i++) s.mem[o + i] = (uint8_t)(value >> (8 * (n - 1 - i)));
    }
}

void Hw::lc_dma(uint32_t mem, uint32_t lc, size_t blocks, bool load, uint8_t* ram) {
    Impl& s = *impl_;
    const size_t m = mem & 0x03FFFFFFu;
    const size_t l = lc & 0x3FFFu;
    size_t n = blocks * 32;
    if (n > kLockedSize - l) n = kLockedSize - l;
    const size_t ram_avail = m < kRamTotal ? kRamTotal - m : 0;
    if (n > ram_avail) n = ram_avail;
    if (load) {
        std::memcpy(s.locked.data() + l, ram + m, n);
    } else {
        std::memcpy(ram + m, s.locked.data() + l, n);
        fepor::memory_written((uint32_t)m, (uint32_t)n);
    }
}

void Hw::pump_audio(const uint8_t* ram) {
    Impl& s = *impl_;
    s.dsp.tick((uint32_t)s.ai.rate());
    NullAudioSink null_sink;
    s.dsp.drain_audio(ram, s.audio ? s.audio : &null_sink);
}

uint32_t Hw::gx_ticket() {
    gx_submit_partial(*impl_);
    return impl_->gx_prod;
}
bool Hw::gx_decoded(uint32_t ticket) {
    std::lock_guard<std::mutex> lk(impl_->gx_mu);
    return impl_->gx_stop || (int32_t)(impl_->gx_cons - ticket) >= 0;
}

bool Hw::disc_busy() const { return impl_->di.busy(); }

void Hw::state(StateIo& io, const std::shared_ptr<StateShot>& shot) {
    Impl& s = *impl_;
    flush_pending(s, false);  // the worker is idle from here until the next FIFO store
    io.bytes(s.mem.data(), s.mem.size());
    io.bytes(s.locked.data(), s.locked.size());
    s.di.state(io);
    s.exi.state(io);
    s.si.state(io);
    s.dsp.state(io);
    s.ai.state(io);
    s.gx.state(io);
    io(s.vi_di, s.vi_period, s.retraces, s.gx_linked, s.gx_recording, s.gx_gather_len, s.gx_gather);
    io(s.pe_intsr, s.pe_token, s.pe_finish_pending);
    io.time(s.vi_next);
    s.sink->state(io, shot);
}

bool Hw::disc_loading() const { return impl_->di.loading(); }

void Hw::attach_disc(Disc* disc) { impl_->di.attach(disc); }

void Hw::insert_card(int slot, MemCard card) { impl_->exi.insert_card(slot, std::move(card)); }

// The guest thread only, with no register access in progress.
void Hw::reset() {
    Impl& s = *impl_;
    flush_pending(s, false);  // the worker is idle from here until the next FIFO store
    std::fill(s.mem.begin(), s.mem.end(), 0);
    std::fill(s.locked.begin(), s.locked.end(), 0);
    s.di.reset();
    std::destroy_at(&s.dsp);
    std::construct_at(&s.dsp);
    std::destroy_at(&s.ai);
    std::construct_at(&s.ai);
    const GxStats stats = s.gx.stats;  // counts for the whole session
    std::destroy_at(&s.gx);
    std::construct_at(&s.gx);
    s.gx.stats = stats;
    for (uint32_t& d : s.vi_di) d = 0;
    s.vi_next = now_ns();
    s.gx_linked = s.gx_recording = false;
    s.gx_gather_len = 0;
    s.pe_intsr = s.pe_token = 0;
    s.pe_finish_pending = false;
    s.pe_async.store(0);
}

void Hw::set_language(uint8_t code) { impl_->exi.set_language(code); }

void Hw::set_pad(const PadState& p) { impl_->si.set_pad(p); }

void Hw::set_sink(std::unique_ptr<GxSink> sink) {
    if (sink) {
        impl_->sink = std::move(sink);
    } else {
        impl_->sink.reset(new CountingSink());
    }
    impl_->tap.inner = impl_->sink.get();
}

void Hw::set_audio_sink(AudioSink* sink) { impl_->audio = sink; }

uint64_t Hw::retraces() const { return impl_->retraces; }

GxStats Hw::gx_stats() const { return impl_->gx.stats; }

uint8_t* Hw::locked_ptr() { return impl_->locked.data(); }

}  // namespace fepor::rt

// A run of GX command bytes, already big-endian (native.cpp).
extern "C" void fepor_fifo_write(const void* src, int size) {
    if (fepor::rt::Hw::Impl* s = fepor::rt::g_hw_impl)
        fepor::rt::gx_append(*s, static_cast<const uint8_t*>(src), (uint32_t)size);
}

extern "C" void fepor_fifo_push(uint32_t value, int size) { fepor::rt::fifo_push_fast_impl(value, (uint32_t)size); }
