// SPDX-License-Identifier: GPL-2.0-or-later
// DSP interface (0xCC005000): mailbox protocol answered directly (HLE), control
// and status, ARAM DMA and the AI audio DMA clock on top of the AX mixer.
// Port of crates/runtime/src/dsp.rs (no save states).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "ax_internal.h"
#include "fepor/state_io.h"
#include "fepor/port_hooks.h"
#include "fepor/rt.h"

namespace fepor::rt {
namespace {

constexpr uint32_t MAILBOX_TO_DSP_H = 0x00;
constexpr uint32_t MAILBOX_TO_DSP_L = 0x02;
constexpr uint32_t MAILBOX_FROM_DSP_H = 0x04;
constexpr uint32_t MAILBOX_FROM_DSP_L = 0x06;
constexpr uint32_t CONTROL = 0x0A;
constexpr uint32_t AR_MODE = 0x16;
constexpr uint32_t AI_DMA_LEN = 0x36;
constexpr uint32_t AI_DMA_BYTES_LEFT = 0x3A;
constexpr uint32_t AR_DMA_MMADDR = 0x20;
constexpr uint32_t AR_DMA_ARADDR = 0x24;
constexpr uint32_t AR_DMA_CNT = 0x28;

constexpr uint16_t CR_RESET = 1u << 0;
// Interrupt status bits, cleared by writing 1: AI DMA (3), ARAM DMA (5), DSP (7).
constexpr uint16_t CR_W1C = (1u << 3) | (1u << 5) | (1u << 7);
constexpr uint16_t CR_HALT = 1u << 2;
constexpr uint16_t CR_INIT = 1u << 11;
constexpr uint16_t CR_ARINT = 1u << 5;
constexpr uint16_t CR_DSPINT = 1u << 7;
constexpr uint16_t CR_AIDINT = 1u << 3;

// Mail the boot task sends once the SDK's ucode is running (DSP_INIT).
constexpr uint32_t MAIL_DSP_INIT = 0xDCD10000;
// Most AI periods owed to a late guest (8 x 5 ms: the audio output keeps about 60 ms in hand).
constexpr uint32_t MAX_OWED = 8;

// What the DSP ROM sends after reset to say it is ready for a boot task.
constexpr uint32_t ROM_READY_MAIL = 0x8071FEED;
constexpr uint32_t MAIL_VALID = 0x80000000;

bool env_trace(const char* key) {
    const char* v = std::getenv("FEPOR_TRACE");
    if (!v) return false;
    std::string s = v;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (item == key || item == "all") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

struct PendingAudio {
    uint32_t start;
    uint32_t len;
    uint32_t rate;
};

}  // namespace

struct Dsp::Impl {
    uint8_t regs[0x100] = {};
    uint16_t control = 0;
    uint32_t to_dsp = 0;
    uint32_t from_dsp = 0;
    std::vector<uint8_t> aram;
    bool trace = false;
    // The previous CPU mail was the boot task's "start vector" command.
    bool expect_start = false;
    Ax ax;
    // The AX ucode is running (after the boot task started it).
    bool ax_on = false;
    // Finished AI DMA buffers not yet handed to the sink.
    std::vector<PendingAudio> pending_audio;
    // Audio DMA: playing, buffer length in bytes and when the current buffer finishes.
    bool ai_dma_on = false;
    uint32_t ai_dma_len = 0;
    // Guest nanoseconds (clock) at which the current AI DMA buffer ends.
    bool has_ai_next = false;
    uint64_t ai_next = 0;
    // The guest wrote the AI DMA start address since the last period: a buffer is ready to play.
    bool ai_start_written = false;
    // Periods that ended while the guest had not yet answered the previous AI interrupt.
    uint32_t ai_owed = 0;
    // Sample rate of the AI DMA (Hz), as of the last tick.
    uint32_t ai_rate = 32000;
    // The AI DMA plays a buffer the AX frames do not write to (a movie's audio).
    bool ai_direct = false;

    Impl() : aram(kAramSize, 0) { trace = env_trace("dsp"); }

    uint32_t raw_read(uint32_t off, uint32_t size) const {
        // Rust slices panic when the access runs past the 0x100-byte block.
        if (off > 0x100u || size > 0x100u - off) die("dsp read out of range: off 0x%x size %u", off, size);
        uint32_t v = 0;
        for (uint32_t i = 0; i < size; i++) v = (v << 8) | regs[off + i];
        return v;
    }

    void raw_write(uint32_t off, uint32_t value, uint32_t size) {
        if (off > 0x100u || size > 0x100u - off) die("dsp write out of range: off 0x%x size %u", off, size);
        for (uint32_t i = 0; i < size; i++) regs[off + i] = (uint8_t)(value >> (8 * (size - 1 - i)));
    }

    void tick_at(uint32_t rate, uint64_t now);
    void raise_ai_interrupt(uint32_t rate);
    void aram_dma(uint8_t* ram, size_t ram_len);
};

void Dsp::Impl::raise_ai_interrupt(uint32_t rate) {
    control |= CR_AIDINT;
    // A buffer is pushed only if the guest programmed one since the last period.
    const bool wrote = ai_start_written;
    ai_start_written = false;
    if (wrote && pending_audio.size() < 64) {
        const uint32_t start = ((raw_read(0x30, 2) & 0x03FF) << 16) | (raw_read(0x32, 2) & 0xFFE0);
        pending_audio.push_back(PendingAudio{start, ai_dma_len, rate});
    }
}

void Dsp::Impl::tick_at(uint32_t rate, uint64_t now) {
    ai_rate = rate;
    if (!ai_dma_on || ai_dma_len == 0) return;
    if (rate == 0) return;
    // 16-bit stereo: 4 bytes per sample
    const uint64_t period = (uint64_t)ai_dma_len * 1000000000ull / (4ull * rate);
    if (!has_ai_next) {
        has_ai_next = true;
        ai_next = now + period;
    }
    uint64_t next = ai_next;
    while (now >= next) {
        next += period;
        // The guest still has the previous interrupt to answer: the period is owed.
        if ((control & CR_AIDINT) != 0) {
            ai_owed = std::min<uint32_t>(ai_owed + 1, MAX_OWED);
        }
        raise_ai_interrupt(rate);
    }
    // The guest answered: the periods it missed come now, back to back.
    if (ai_owed > 0 && (control & CR_AIDINT) == 0) {
        ai_owed -= 1;
        raise_ai_interrupt(rate);
    }
    ai_next = next;
}

void Dsp::Impl::aram_dma(uint8_t* ram, size_t ram_len) {
    const size_t mm = raw_read(AR_DMA_MMADDR, 4) & 0x03FFFFFF;
    const size_t ar = raw_read(AR_DMA_ARADDR, 4) & (aram.size() - 1);
    const uint32_t cnt = raw_read(AR_DMA_CNT, 4);
    const size_t len = cnt & 0x7FFFFFFF;
    if (trace) {
        log_printf("dsp: aram dma %s main %#zx aram %#zx len %#zx\n", (cnt >> 31) != 0 ? "aram->main" : "main->aram",
                   mm, ar, len);
    }
    const size_t room_aram = aram.size() - ar;
    const size_t room_ram = mm < ram_len ? ram_len - mm : 0;
    const size_t n = std::min(len, std::min(room_aram, room_ram));
    if ((cnt & 0x80000000u) == 0) {
        if (n) std::memcpy(aram.data() + ar, ram + mm, n);
    } else {
        if (n) std::memcpy(ram + mm, aram.data() + ar, n);
        fepor::memory_written((uint32_t)mm, (uint32_t)n);
    }
    raw_write(AR_DMA_CNT, 0, 4);
    control |= CR_ARINT;
}

Dsp::Dsp() : impl_(std::make_unique<Impl>()) {}
Dsp::~Dsp() = default;

void Dsp::state(StateIo& io) {
    Impl& s = *impl_;
    io(s.regs, s.control, s.to_dsp, s.from_dsp, s.expect_start, s.ax_on);
    io(s.ai_dma_on, s.ai_dma_len, s.has_ai_next, s.ai_start_written, s.ai_owed, s.ai_rate, s.ai_direct);
    io.time(s.ai_next);
    io.bytes(s.aram.data(), s.aram.size());
    s.ax.state(io);
}

void Dsp::tick(uint32_t rate) { impl_->tick_at(rate, now_ns()); }

void Dsp::tick_at(uint32_t rate, uint64_t now_ns) { impl_->tick_at(rate, now_ns); }

void Dsp::drain_audio(const uint8_t* ram, AudioSink* sink) {
    Impl& s = *impl_;
    const size_t ram_len = kRamSize + kRamSlack;
    g_stats.ax_frames = s.ax.frames;
    g_stats.ai_buffers += s.pending_audio.size();

    if (s.ax_on) {
        if (!s.pending_audio.empty()) {
            const uint32_t start = s.pending_audio.back().start & 0x03FFFFFFu;
            s.ai_direct = std::find(s.ax.out_addrs.begin(), s.ax.out_addrs.end(), start) == s.ax.out_addrs.end();
        }
        if (!s.ai_direct) {
            s.pending_audio.clear();
            if (!s.ax.out.empty()) {
                if (sink) sink->push(s.ai_rate, s.ax.out.data(), s.ax.out.size());
                s.ax.out.clear();
            }
            return;
        }
        s.ax.out.clear();
    }

    std::vector<PendingAudio> pending;
    pending.swap(s.pending_audio);
    std::vector<int16_t> samples;
    for (const PendingAudio& p : pending) {
        const size_t start = p.start & 0x03FFFFFFu;
        const size_t len = p.len;
        if (!ram || start > ram_len || len > ram_len - start) continue;
        const uint8_t* buf = ram + start;
        samples.clear();
        samples.reserve((len / 4) * 2);
        // The AI plays the first 16-bit word of each frame as the right channel, the second as the left.
        for (size_t off = 0; off + 4 <= len; off += 4) {
            const uint8_t* f = buf + off;
            const int16_t right = (int16_t)(uint16_t)(((uint16_t)f[0] << 8) | f[1]);
            const int16_t left = (int16_t)(uint16_t)(((uint16_t)f[2] << 8) | f[3]);
            samples.push_back(left);
            samples.push_back(right);
        }
        if (sink) sink->push(p.rate, samples.data(), samples.size());
    }
}

bool Dsp::interrupt_pending() const {
    const uint16_t c = impl_->control;
    return ((c & (1u << 3)) != 0 && (c & (1u << 4)) != 0) || ((c & (1u << 5)) != 0 && (c & (1u << 6)) != 0) ||
           ((c & (1u << 7)) != 0 && (c & (1u << 8)) != 0);
}

bool Dsp::audio_due() const { return (impl_->control & (CR_AIDINT | 1u << 4)) == (CR_AIDINT | 1u << 4); }

uint32_t Dsp::read(uint32_t off, uint32_t size) {
    Impl& s = *impl_;
    if (off == CONTROL && size == 2) return s.control;
    // Bit 0: the ARAM controller is ready (the SDK spins on it after configuring the memory).
    if (off == AR_MODE && size == 2) return s.raw_read(off, size) | 1;
    if (off == AI_DMA_BYTES_LEFT && size == 2) return 0;
    if (off == MAILBOX_FROM_DSP_H && size == 2) return s.from_dsp >> 16;
    if (off == MAILBOX_FROM_DSP_L && size == 2) {
        const uint32_t v = s.from_dsp & 0xFFFF;
        if (s.trace) log_printf("dsp: cpu reads mail %#010x\n", s.from_dsp);
        s.from_dsp &= ~MAIL_VALID;  // reading the low half consumes the mail
        return v;
    }
    if (off == MAILBOX_TO_DSP_H && size == 2) return s.to_dsp >> 16;
    if (off == MAILBOX_TO_DSP_L && size == 2) return s.to_dsp & 0xFFFF;
    return s.raw_read(off, size);
}

void Dsp::write(uint32_t off, uint32_t value, uint32_t size, uint8_t* ram) {
    Impl& s = *impl_;
    const size_t ram_len = kRamSize + kRamSlack;
    if (off == CONTROL && size == 2) {
        const uint16_t v = (uint16_t)value;
        if (s.trace) log_printf("dsp: control <- %#06x (was %#06x)\n", v, s.control);
        const bool was_halted = (s.control & CR_HALT) != 0;
        const uint16_t flags = s.control & CR_W1C & ~(v & CR_W1C);
        s.control = (uint16_t)((v & ~CR_W1C & ~CR_RESET & ~CR_INIT) | flags);
        if (was_halted && (v & CR_HALT) == 0 && (v & CR_RESET) == 0) {
            // The boot task the SDK uploaded starts and reports in (contents are not inspected).
            s.from_dsp = MAIL_VALID | 0x0001;
        }
        if ((v & CR_RESET) != 0) {
            // Reset completes immediately and the ROM announces itself.
            s.from_dsp = ROM_READY_MAIL;
        }
        return;
    }
    if (off == MAILBOX_TO_DSP_H && size == 2) {
        s.to_dsp = (s.to_dsp & 0xFFFF) | ((value & 0x7FFF) << 16);
        return;
    }
    if (off == MAILBOX_TO_DSP_L && size == 2) {
        // The DSP consumes mail immediately: the valid flag never stays set for the CPU to poll.
        s.to_dsp = (s.to_dsp & 0x7FFF0000) | (value & 0xFFFF);
        const uint32_t mail = s.to_dsp | MAIL_VALID;
        if (s.trace) log_printf("dsp: mail from cpu %#010x\n", mail);
        if (s.expect_start) {
            // Boot task complete: the uploaded ucode starts and announces itself with an interrupt.
            s.expect_start = false;
            s.from_dsp = MAIL_DSP_INIT;
            s.control |= CR_DSPINT;
            s.ax_on = true;
            s.ax.reset();
        } else if (s.ax_on) {
            AxMem mem;
            mem.ram = ram;
            mem.ram_len = ram_len;
            mem.aram = s.aram.data();
            mem.aram_len = s.aram.size();
            uint32_t reply = 0;
            if (s.ax.handle_mail(mail, mem, &reply)) {
                s.from_dsp = reply;
                s.control |= CR_DSPINT;
            }
            if (s.ax.reset_requested) {
                // Back to the ROM: the next boot task upload starts a new ucode.
                s.ax_on = false;
            }
        } else if (mail == 0x80F3D001u) {
            s.expect_start = true;
        }
        return;
    }
    if (off == AR_DMA_CNT && size == 4) {
        s.raw_write(off, value, size);
        s.aram_dma(ram, ram_len);
        return;
    }
    if (off == 0x2A && size == 2) {
        // The SDK writes the count as two halves; the low one starts the transfer.
        s.raw_write(off, value, size);
        if ((s.raw_read(AR_DMA_CNT, 4) & 0x7FFFFFFFu) != 0) s.aram_dma(ram, ram_len);
        return;
    }
    if ((off == 0x30 || off == 0x32) && size == 2) {
        s.raw_write(off, value, size);
        s.ai_start_written = true;
        return;
    }
    if (off == AI_DMA_LEN && size == 2) {
        s.raw_write(off, value, size);
        s.ai_dma_on = (value & 0x8000) != 0;
        s.ai_dma_len = (value & 0x7FFF) * 32;
        if (!s.ai_dma_on) s.has_ai_next = false;
        return;
    }
    s.raw_write(off, value, size);
}

}  // namespace fepor::rt
