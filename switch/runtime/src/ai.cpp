// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Interface (0xCC006C00): control register and the sample counter the
// SDK uses to measure the sample rate (port of crates/runtime/src/ai.rs).
#include <memory>

#include "fepor/rt.h"
#include "fepor/state_io.h"

namespace fepor::rt {
namespace {

constexpr uint32_t AICR = 0x00;
constexpr uint32_t AISCNT = 0x08;

constexpr uint32_t CR_PSTAT = 1u << 0;
constexpr uint32_t CR_AIINT = 1u << 3;
constexpr uint32_t CR_SCRESET = 1u << 5;
constexpr uint32_t CR_AIDFR = 1u << 6;

}  // namespace

struct Ai::Impl {
    uint32_t regs[8] = {};
    uint32_t control = 0;
    // Samples counted before the current play period.
    uint64_t base = 0;
    bool playing = false;
    uint64_t playing_since = 0;

    // DSP sample rate: AICR.AIDFR (bit 6) set selects 32 kHz, clear 48 kHz.
    uint64_t rate() const { return (control & CR_AIDFR) != 0 ? 32000 : 48000; }

    uint32_t counter() const {
        uint64_t live = 0;
        if (playing) {
            const uint64_t delta = now_ns() - playing_since;
            live = ((delta / 1000) * rate()) / 1000000;
        }
        return (uint32_t)(base + live);
    }
};

Ai::Ai() : impl_(std::make_unique<Impl>()) {}
Ai::~Ai() = default;

uint64_t Ai::rate() const { return impl_->rate(); }

void Ai::state(StateIo& io) {
    Impl& s = *impl_;
    io(s.regs, s.control, s.base, s.playing);
    io.time(s.playing_since);
}

uint32_t Ai::read(uint32_t off) {
    Impl& s = *impl_;
    switch (off) {
        case AICR: return s.control;
        case AISCNT: return s.counter();
        default: return s.regs[(off / 4) & 7];
    }
}

void Ai::write(uint32_t off, uint32_t value) {
    Impl& s = *impl_;
    if (off == AICR) {
        if ((value & CR_SCRESET) != 0) {
            s.base = 0;
            if (s.playing) s.playing_since = now_ns();
        }
        const bool playing = (value & CR_PSTAT) != 0;
        if (playing && !s.playing) {
            s.playing = true;
            s.playing_since = now_ns();
        } else if (!playing) {
            s.base = s.counter();
            s.playing = false;
        }
        // AIINT clears on write of 1; SCRESET is a strobe.
        s.control = (value & ~CR_AIINT & ~CR_SCRESET) | (s.control & CR_AIINT & ~value);
    } else {
        s.regs[(off / 4) & 7] = value;
    }
}

}  // namespace fepor::rt
