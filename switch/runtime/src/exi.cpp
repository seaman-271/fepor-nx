// SPDX-License-Identifier: GPL-2.0-or-later
// External Interface (EXI): channel registers plus the devices the SDK talks to during boot
// (exi.rs): the IPL ROM with RTC and SRAM, and the memory card slots. Transfers complete
// immediately: writing CR with TSTART performs the transfer and clears TSTART.
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/state_io.h"

namespace fepor::rt {

namespace {

constexpr uint32_t STRIDE = 0x14;
constexpr uint32_t CSR = 0x00;
constexpr uint32_t MAR = 0x04;
constexpr uint32_t LENGTH = 0x08;
constexpr uint32_t CR = 0x0C;
constexpr uint32_t DATA = 0x10;

constexpr uint32_t CSR_EXIINT = 1 << 1;
constexpr uint32_t CSR_TCINT = 1 << 3;
constexpr uint32_t CSR_EXTINT = 1 << 11;
constexpr uint32_t CSR_EXT = 1 << 12;
// Interrupt flags are cleared by writing 1.
constexpr uint32_t CSR_W1C = CSR_EXIINT | CSR_TCINT | CSR_EXTINT;

constexpr uint32_t RTC_CMD = 0x20000000;
constexpr uint32_t SRAM_CMD = 0x20000100;
constexpr uint32_t CMD_WRITE = 0x80000000;

uint32_t be32(const uint8_t* b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

void put_be32(uint8_t* b, uint32_t v) {
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

// Checksums of the SRAM: the sum of the big-endian u16 words in bytes 0x0C..0x14, then its complement.
void seal_sram(uint8_t (&s)[64]) {
    uint32_t sum = 0;
    for (int i = 0x0C; i < 0x14; i += 2) sum += ((uint32_t)s[i] << 8) | s[i + 1];
    const uint16_t c = (uint16_t)(sum & 0xFFFF);
    s[0] = (uint8_t)(c >> 8);
    s[1] = (uint8_t)c;
    s[2] = (uint8_t)(~c >> 8);
    s[3] = (uint8_t)(~c);
}

// Default SRAM with valid checksums, English.
void default_sram(uint8_t (&s)[64]) {
    std::memset(s, 0, 64);
    s[0x13] = 0x01;  // flags byte
    seal_sram(s);
}

}  // namespace

namespace {
std::atomic<uint64_t> g_card_used{0};
}
uint64_t card_last_used() { return g_card_used.load(std::memory_order_relaxed); }

struct Channel {
    uint32_t csr = 0;
    uint32_t mar = 0;
    uint32_t length = 0;
    uint32_t cr = 0;
    uint32_t data = 0;
    // Command word of the transfer sequence in progress on the selected device.
    bool has_cmd = false;
    uint32_t cmd = 0;
    // Bytes of the current command already transferred.
    uint32_t pos = 0;
    // Memory card in this channel's device 0.
    bool has_card = false;
    MemCard card;
};

struct Exi::Impl {
    Channel ch[3];
    uint8_t sram[64];
    // Seconds since 2000-01-01 the RTC reports.
    uint32_t rtc = 0x2C000000;

    Impl() { default_sram(sram); }

    void set_language(uint8_t code) {
        sram[0x12] = code;
        seal_sram(sram);
    }

    uint32_t read(uint32_t off, uint32_t size) {
        const uint32_t c = off / STRIDE;
        const uint32_t reg = off % STRIDE;
        if (c >= 3) return 0;
        Channel& channel = ch[c];
        uint32_t word = 0;
        switch (reg & ~3u) {
            case CSR: {
                // EXT: a card is inserted; EXIINT mirrors the card's interrupt line.
                uint32_t v = channel.csr;
                if (channel.has_card) {
                    v |= CSR_EXT;
                    if (channel.card.interrupt_pending()) v |= CSR_EXIINT;
                }
                word = v;
                break;
            }
            case MAR: word = channel.mar; break;
            case LENGTH: word = channel.length; break;
            case CR: word = channel.cr; break;
            case DATA: word = channel.data; break;
            default: word = 0; break;
        }
        if (size == 0) return 0;
        if (size >= 4) return word;
        // Narrower accesses read the addressed bytes of the big-endian word.
        const uint32_t end = (reg & 3) + size;
        const uint32_t cap = end < 4 ? end : 4;
        const uint32_t shifted = word >> (32 - 8 * cap);
        return shifted & ((1u << (8 * size)) - 1);
    }

    void write(uint32_t off, uint32_t value, uint8_t* ram) {
        const uint32_t c = off / STRIDE;
        const uint32_t reg = off % STRIDE;
        if (c >= 3) return;
        Channel& channel = ch[c];
        switch (reg) {
            case CSR: {
                // EXT is read-only; interrupt flags clear on write of 1.
                const uint32_t old_cs = (channel.csr >> 7) & 7;
                const uint32_t plain = value & ~CSR_W1C & ~CSR_EXT;
                channel.csr = plain | (channel.csr & CSR_W1C & ~(value & CSR_W1C));
                const uint32_t new_cs = (channel.csr >> 7) & 7;
                if (channel.has_card) {
                    if (((old_cs | new_cs) & 1) != 0) g_card_used.store(profile_ns(), std::memory_order_relaxed);
                    if ((old_cs & 1) == 0 && (new_cs & 1) != 0) {
                        channel.card.set_cs(true);
                    } else if ((old_cs & 1) != 0 && (new_cs & 1) == 0) {
                        channel.card.set_cs(false);
                    }
                }
                if (new_cs == 0) {
                    channel.has_cmd = false;
                    channel.pos = 0;
                }
                break;
            }
            case MAR: channel.mar = value & 0x03FFFFE0u; break;
            case LENGTH: channel.length = value & 0x03FFFFE0u; break;
            case DATA: channel.data = value; break;
            case CR:
                channel.cr = value;
                if (value & 1) {
                    transfer(c, ram);
                    channel.cr &= ~1u;
                    channel.csr |= CSR_TCINT;
                }
                break;
            default: break;
        }
    }

    void transfer(uint32_t c, uint8_t* ram) {
        Channel& channel = ch[c];
        const uint32_t cr = channel.cr;
        const uint32_t cs = (channel.csr >> 7) & 7;
        const uint32_t rw = (cr >> 2) & 3;  // 0 read, 1 write, 2 read/write
        const bool dma = (cr & 2) != 0;
        const uint32_t len = dma ? channel.length : (((cr >> 4) & 3) + 1);
        const size_t ram_len = (size_t)kRamSize + kRamSlack;

        // Memory card: device 0 of channels 0 and 1.
        if (cs == 0b001 && channel.has_card) {
            if (dma) {
                const size_t mar = channel.mar;
                if (rw == 0) {
                    std::vector<uint8_t> bytes = channel.card.dma_read(len);
                    if (mar + bytes.size() > ram_len)
                        die("exi: card DMA read outside RAM (mar 0x%zx len 0x%zx)", mar, bytes.size());
                    std::memcpy(ram + mar, bytes.data(), bytes.size());
                    fepor::memory_written((uint32_t)mar, (uint32_t)bytes.size());
                } else {
                    if (mar + len > ram_len)
                        die("exi: card DMA write outside RAM (mar 0x%zx len 0x%zx)", mar, (size_t)len);
                    channel.card.dma_write(ram + mar, len);
                }
            } else {
                uint8_t w[4];
                put_be32(w, channel.data);
                for (uint32_t i = 0; i < len; i++) {
                    const uint8_t out = channel.card.transfer_byte(rw == 0 ? 0 : w[i]);
                    if (rw != 1) w[i] = out;
                }
                if (rw != 1) {
                    uint8_t r[4] = {0, 0, 0, 0};
                    std::memcpy(r, w, len);
                    channel.data = be32(r);
                }
            }
            return;
        }

        // Only the IPL device (channel 0, device 1) exists besides cards; empty slots read as all ones.
        if (!(c == 0 && cs == 0b010)) {
            if (rw != 1 && !dma) channel.data = 0xFFFFFFFFu;
            return;
        }

        if (dma) {
            const size_t mar = channel.mar;
            if (rw == 0) {
                std::vector<uint8_t> bytes = device_read(c, len);
                if (mar + bytes.size() > ram_len)
                    die("exi: IPL DMA read outside RAM (mar 0x%zx len 0x%zx)", mar, bytes.size());
                std::memcpy(ram + mar, bytes.data(), bytes.size());
                fepor::memory_written((uint32_t)mar, (uint32_t)bytes.size());
            } else {
                if (mar + len > ram_len) die("exi: IPL DMA write outside RAM (mar 0x%zx len 0x%zx)", mar, (size_t)len);
                device_write(c, ram + mar, len);
            }
        } else if (rw == 0) {
            std::vector<uint8_t> bytes = device_read(c, len);
            uint8_t w[4] = {0, 0, 0, 0};
            const size_t n = bytes.size() < 4 ? bytes.size() : 4;
            std::memcpy(w, bytes.data(), n);
            channel.data = be32(w);
        } else {
            uint8_t w[4];
            put_be32(w, channel.data);
            device_write(c, w, len);
        }
    }

    void insert_card(int slot, MemCard card) {
        if (slot < 0 || slot > 1) return;
        const std::array<uint8_t, 20> h = card.header();
        uint64_t rand = ((uint64_t)h[12] << 56) | ((uint64_t)h[13] << 48) | ((uint64_t)h[14] << 40) |
                        ((uint64_t)h[15] << 32) | ((uint64_t)h[16] << 24) | ((uint64_t)h[17] << 16) |
                        ((uint64_t)h[18] << 8) | (uint64_t)h[19];
        uint8_t sum = 0;
        for (int i = 0; i < 12; i++) {
            rand = rand * 0x41c64e6dULL + 0x3039ULL;
            rand >>= 16;
            const uint8_t v = (uint8_t)(h[i] - (uint8_t)rand);
            sram[0x14 + slot * 12 + i] = v;
            sum = (uint8_t)(sum + v);
            rand = ((rand * 0x41c64e6dULL + 0x3039ULL) >> 16) & 0x7FFF;
        }
        sram[0x3A + slot] = (uint8_t)(sum ^ 0xFF);
        ch[slot].card = std::move(card);
        ch[slot].has_card = true;
    }

    bool interrupt_pending() const {
        for (const Channel& channel : ch) {
            const bool dev = channel.has_card && channel.card.interrupt_pending();
            if ((dev && (channel.csr & 1) != 0) || ((channel.csr & CSR_TCINT) != 0 && (channel.csr & 4) != 0) ||
                ((channel.csr & CSR_EXTINT) != 0 && (channel.csr & (1 << 10)) != 0)) {
                return true;
            }
        }
        return false;
    }

    // Bytes the IPL device (RTC, SRAM, anything else reads as ones) sends for the current command.
    std::vector<uint8_t> device_read(size_t c, uint32_t len) {
        Channel& channel = ch[c];
        const uint32_t cmd = channel.has_cmd ? channel.cmd : 0;
        const size_t pos = channel.pos;
        channel.pos += len;
        uint8_t source[64];
        size_t source_len = 0;
        if ((cmd & 0x7FFFFFC0u) == RTC_CMD) {
            put_be32(source, rtc);
            source_len = 4;
        } else if ((cmd & 0x7FFFFFC0u) == SRAM_CMD) {
            std::memcpy(source, sram, 64);
            source_len = 64;
        }
        std::vector<uint8_t> out(len, 0xFF);
        for (size_t i = 0; i < len; i++) {
            if (pos + i < source_len) out[i] = source[pos + i];
        }
        return out;
    }

    void device_write(size_t c, const uint8_t* data, size_t len) {
        Channel& channel = ch[c];
        if (!channel.has_cmd) {
            uint8_t w[4] = {0, 0, 0, 0};
            const size_t n = len < 4 ? len : 4;
            std::memcpy(w, data, n);
            channel.cmd = be32(w);
            channel.has_cmd = true;
            channel.pos = 0;
            return;
        }
        if ((channel.cmd & CMD_WRITE) != 0 && (channel.cmd & 0x7FFFFFC0u) == SRAM_CMD) {
            for (size_t i = 0; i < len; i++) {
                const size_t at = (size_t)channel.pos + i;
                if (at < 64) sram[at] = data[i];
            }
            channel.pos += (uint32_t)len;
        } else {
            channel.pos += (uint32_t)len;
        }
    }
};

Exi::Exi() : impl_(std::make_unique<Impl>()) {}
Exi::~Exi() = default;

void Exi::set_language(uint8_t code) { impl_->set_language(code); }

uint32_t Exi::read(uint32_t off, uint32_t size) { return impl_->read(off, size); }

void Exi::write(uint32_t off, uint32_t value, uint8_t* ram) { impl_->write(off, value, ram); }

void Exi::insert_card(int slot, MemCard card) { impl_->insert_card(slot, std::move(card)); }

void Exi::state(StateIo& io) {
    for (Channel& c : impl_->ch) io(c.csr, c.mar, c.length, c.cr, c.data, c.has_cmd, c.cmd, c.pos);
    // The serial numbers of the cards in the SRAM belong to the cards.
    io(impl_->sram, impl_->rtc);
}

bool Exi::interrupt_pending() const { return impl_->interrupt_pending(); }

}  // namespace fepor::rt
