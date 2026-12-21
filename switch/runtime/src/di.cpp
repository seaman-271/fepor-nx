// SPDX-License-Identifier: GPL-2.0-or-later
// Disc Interface (0xCC006000): the DVD drive, answered by reading the player's disc image directly
// (di.rs). Commands complete immediately. Only what the SDK uses is modelled: inquiry, read, seek,
// and the status/interrupt registers.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "fepor/rt.h"

namespace fepor::rt {
namespace {

constexpr uint32_t DISR = 0x00;
constexpr uint32_t DICVR = 0x04;
constexpr uint32_t DICMDBUF0 = 0x08;
constexpr uint32_t DICMDBUF1 = 0x0C;
constexpr uint32_t DICMDBUF2 = 0x10;
constexpr uint32_t DIMAR = 0x14;
constexpr uint32_t DILENGTH = 0x18;
constexpr uint32_t DICR = 0x1C;
constexpr uint32_t DIIMMBUF = 0x20;
constexpr uint32_t DICFG = 0x24;

constexpr uint32_t SR_BRKINT = 1 << 6;
constexpr uint32_t SR_TCINT = 1 << 4;
constexpr uint32_t SR_DEINT = 1 << 2;
// Interrupt flags clear when written with 1.
constexpr uint32_t SR_W1C = SR_BRKINT | SR_TCINT | SR_DEINT;
constexpr uint32_t CVR_INT = 1 << 2;

bool env_has(const char* key) {
    const char* env = std::getenv("FEPOR_TRACE");
    if (!env) return false;
    const std::string v(env);
    size_t pos = 0;
    while (pos <= v.size()) {
        const size_t comma = v.find(',', pos);
        std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        if (item == key || item == "all") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

}  // namespace

struct Di::Impl {
    Disc* disc = nullptr;
    uint32_t regs[10] = {};
    uint32_t status = 0;
    uint32_t cover = 0;
    bool trace = false;

    void execute(uint32_t cr, uint8_t* ram) {
        const uint32_t cmd = regs[DICMDBUF0 / 4];
        const bool dma = (cr & 2) != 0;
        if ((cmd >> 24) == 0xA8) machine().trace.di_read(regs[DICMDBUF1 / 4]);
        const size_t mar = regs[DIMAR / 4] & 0x03FFFFE0u;
        const size_t len = regs[DILENGTH / 4];
        if (trace) {
            log_printf("di: cmd 0x%08x arg1 0x%x arg2 0x%x mar 0x%zx len 0x%zx dma %d\n", cmd,
                         regs[DICMDBUF1 / 4], regs[DICMDBUF2 / 4], mar, len, dma ? 1 : 0);
        }
        const size_t ram_len = (size_t)kRamSize + kRamSlack;
        switch (cmd >> 24) {
            case 0x12:
                // Inquiry: drive revision information.
                if (dma && mar + len <= ram_len) std::memset(ram + mar, 0, len);
                break;
            case 0xA8: {
                // Read: offset in words in CMDBUF1, length in CMDBUF2.
                const uint64_t offset = (uint64_t)regs[DICMDBUF1 / 4] * 4;
                const size_t n = regs[DICMDBUF2 / 4];
                if (disc && dma && mar + len <= ram_len && n <= len) {
                    if (!disc->read_at(offset, ram + mar, n)) {
                        die("disc read at %#llx failed", (unsigned long long)offset);
                    }
                }
                break;
            }
            default:
                break;  // seek, stop motor, audio streaming: nothing to do
        }
        if (dma) {
            // The driver measures how much was transferred from what remains.
            regs[DIMAR / 4] = regs[DIMAR / 4] + (uint32_t)len;
            regs[DILENGTH / 4] = 0;
        }
        regs[DIIMMBUF / 4] = 0;
    }
};

Di::Di() : impl_(std::make_unique<Impl>()) {
    impl_->trace = env_has("di");
}
Di::~Di() = default;

void Di::attach(Disc* disc) {
    impl_->disc = disc;
}

bool Di::interrupt_pending() const {
    const uint32_t status = impl_->status;
    const uint32_t cover = impl_->cover;
    const uint32_t mask = ((status >> 1 & 1) << 2) | ((status >> 3 & 1) << 4) | ((status >> 5 & 1) << 6);
    return (status & SR_W1C & mask) != 0 || ((cover & CVR_INT) != 0 && (cover & 2) != 0);
}

uint32_t Di::read(uint32_t off, uint32_t size) {
    (void)size;
    Impl& im = *impl_;
    switch (off) {
        case DISR:
            return im.status;
        case DICVR:
            return im.cover;
        case DICFG:
            return 1;
        default:
            if (off <= DIIMMBUF) return im.regs[off / 4];
            return 0;
    }
}

void Di::write(uint32_t off, uint32_t value, uint8_t* ram) {
    Impl& im = *impl_;
    switch (off) {
        case DISR:
            // Masks are plain storage; flags clear on write of 1.
            im.status = (value & ~SR_W1C) | (im.status & SR_W1C & ~(value & SR_W1C));
            break;
        case DICVR:
            im.cover = (value & 2) | (im.cover & CVR_INT & ~(value & CVR_INT));
            break;
        case DICR:
            im.regs[DICR / 4] = value;
            if (value & 1) {
                im.execute(value, ram);
                im.regs[DICR / 4] &= ~1u;
                im.status |= SR_TCINT;
            }
            break;
        default:
            if (off <= DIIMMBUF) im.regs[off / 4] = value;
            break;
    }
}

}  // namespace fepor::rt
