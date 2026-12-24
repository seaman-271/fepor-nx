// SPDX-License-Identifier: GPL-2.0-or-later
// Internal interface between the DSP mailbox port (dsp.cpp) and the AX audio
// microcode HLE port (ax.cpp, from crates/runtime/src/ax.rs).
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "fepor/rt.h"

namespace fepor::rt {

// Guest memory the AX ucode works on: main memory (big-endian bytes) and ARAM.
struct AxMem {
    uint8_t* ram = nullptr;
    size_t ram_len = 0;
    const uint8_t* aram = nullptr;
    size_t aram_len = 0;

    static uint32_t phys(uint32_t addr) { return addr & 0x03FFFFFFu; }
    uint16_t r16(uint32_t addr) const;
    uint32_t r32(uint32_t addr) const;
    void w16(uint32_t addr, uint16_t v);
    void w32(uint32_t addr, uint32_t v);
    uint8_t aram_at(uint32_t addr) const;
};

// High-level emulation of the GameCube AX voice mixer (ax.rs).
class Ax {
public:
    static constexpr size_t kFrame = 5 * 32;
    static constexpr size_t kPbWords = 122;

    Ax();
    ~Ax();
    Ax(const Ax&) = delete;
    Ax& operator=(const Ax&) = delete;
    // Start a fresh ucode state (what the DSP does when the boot task starts the ucode).
    void reset();
    void state(StateIo& io);
    // Handle one mail from the CPU; when it returns true, *reply is the mail the ucode answers with.
    bool handle_mail(uint32_t mail, AxMem& mem, uint32_t* reply);

    uint64_t frames = 0;
    // What the output commands mixed since the audio sink last took it: interleaved left, right.
    std::vector<int16_t> out;
    // Physical addresses of the buffers the output commands wrote to (the game's AI DMA ring).
    std::vector<uint32_t> out_addrs;
    uint64_t unknown_cmds = 0;
    // The CPU asked the ucode to hand the DSP back to the ROM.
    bool reset_requested = false;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace fepor::rt
