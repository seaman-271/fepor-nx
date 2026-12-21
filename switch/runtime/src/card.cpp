// SPDX-License-Identifier: GPL-2.0-or-later
// GameCube memory card on an EXI channel: the card's command protocol over a raw image file
// (card.rs). The image is Dolphin's raw format: the card contents byte for byte, no header,
// size = megabits * 131072. The command set and status behaviour follow Dolphin's EXI memory
// card device (GPL-2.0-or-later) so saves made here load in Dolphin and the other way round.
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "fepor/rt.h"

namespace fepor::rt {
namespace {

constexpr uint8_t STATUS_BUSY = 0x80;
constexpr uint8_t STATUS_UNLOCKED = 0x40;
constexpr uint8_t STATUS_ERASE_ERROR = 0x10;
constexpr uint8_t STATUS_PROGRAM_ERROR = 0x08;
constexpr uint8_t STATUS_READY = 0x01;

// Bytes per megabit of card capacity.
constexpr size_t kMbit = 1024 * 8 * 16;
// Erase unit (one card block).
constexpr size_t kBlock = 0x2000;

namespace cmd {
constexpr uint8_t NINTENDO_ID = 0x00;
constexpr uint8_t READ_ARRAY = 0x52;
constexpr uint8_t SET_INTERRUPT = 0x81;
constexpr uint8_t READ_STATUS = 0x83;
constexpr uint8_t READ_ID = 0x85;
constexpr uint8_t CLEAR_STATUS = 0x89;
constexpr uint8_t SECTOR_ERASE = 0xF1;
constexpr uint8_t PAGE_PROGRAM = 0xF2;
constexpr uint8_t CHIP_ERASE = 0xF4;
}  // namespace cmd

}  // namespace

struct MemCard::Impl {
    FILE* file = nullptr;
    std::vector<uint8_t> data;
    uint8_t status = STATUS_BUSY | STATUS_UNLOCKED | STATUS_READY;
    uint8_t interrupt_switch = 0;
    bool interrupt_set = false;
    uint8_t command = cmd::NINTENDO_ID;
    uint32_t position = 0;
    uint32_t address = 0;
    uint8_t buffer[128] = {};

    ~Impl() {
        if (file) std::fclose(file);
    }

    size_t mask() const { return data.size() - 1; }

    void persist(size_t from, size_t len) {
        if (!file) return;
        if (std::fseek(file, (long)from, SEEK_SET) != 0) return;
        std::fwrite(data.data() + from, 1, len, file);
        std::fflush(file);
    }

    void read_at(size_t addr, uint8_t* out, size_t out_len) const {
        const size_t m = mask();
        for (size_t i = 0; i < out_len; i++) out[i] = data[(addr + i) & m];
    }

    void write_at(size_t addr, const uint8_t* bytes, size_t n) {
        const size_t total = data.size();
        size_t count = n < total ? n : total;
        const size_t m = mask();
        for (size_t i = 0; i < count; i++) {
            const size_t a = (addr + i) & m;
            data[a] &= bytes[i];
        }
        const size_t start = addr & m;
        const size_t len = count < total - start ? count : total - start;
        persist(start, len);
    }

    void clear_block(size_t addr) {
        const size_t start = addr & ~(kBlock - 1) & mask();
        std::memset(data.data() + start, 0xFF, kBlock);
        persist(start, kBlock);
    }

    void command_done() {
        status |= STATUS_READY;
        status &= (uint8_t)~STATUS_BUSY;
        interrupt_set = true;
    }

    uint32_t card_id() const { return (uint32_t)(data.size() / kMbit); }
};

std::array<uint8_t, 20> MemCard::header() const {
    std::array<uint8_t, 20> h{};
    if (impl_ && impl_->data.size() >= 20) std::memcpy(h.data(), impl_->data.data(), 20);
    return h;
}

MemCard::MemCard() = default;
MemCard::~MemCard() = default;
MemCard::MemCard(MemCard&&) noexcept = default;
MemCard& MemCard::operator=(MemCard&&) noexcept = default;

bool MemCard::open(const std::string& path, size_t default_mbit, std::string* err) {
    auto im = std::make_unique<Impl>();
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) f = std::fopen(path.c_str(), "w+b");
    if (!f) {
        if (err) *err = path + ": cannot open: " + std::strerror(errno);
        return false;
    }
    std::vector<uint8_t> data;
    uint8_t chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) data.insert(data.end(), chunk, chunk + n);
    if (std::ferror(f)) {
        if (err) *err = path + ": read error";
        std::fclose(f);
        return false;
    }
    if (data.empty()) {
        if (default_mbit < 4 || default_mbit > 128) {
            if (err) *err = path + ": bad default card size " + std::to_string(default_mbit) + " Mbit";
            std::fclose(f);
            return false;
        }
        data.assign(default_mbit * kMbit, 0xFF);
        if (std::fseek(f, 0, SEEK_SET) != 0 || std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
            if (err) *err = path + ": cannot write blank card";
            std::fclose(f);
            return false;
        }
        std::fflush(f);
    } else if (data.size() % kMbit != 0 || data.size() / kMbit < 4 || data.size() / kMbit > 128) {
        if (err) {
            *err = path + ": not a raw memory card image (" + std::to_string(data.size()) + " bytes)";
        }
        std::fclose(f);
        return false;
    }
    im->file = f;
    im->data = std::move(data);
    impl_ = std::move(im);
    return true;
}

bool MemCard::create_blank(size_t mbit, std::string* err) {
    if (mbit < 4 || mbit > 128) {
        if (err) *err = "bad card size " + std::to_string(mbit) + " Mbit";
        return false;
    }
    auto im = std::make_unique<Impl>();
    im->data.assign(mbit * kMbit, 0xFF);
    impl_ = std::move(im);
    return true;
}

bool MemCard::valid() const {
    return impl_ && !impl_->data.empty();
}

uint32_t MemCard::card_id() const {
    return impl_ ? impl_->card_id() : 0;
}

bool MemCard::interrupt_pending() const {
    return impl_ && impl_->interrupt_switch != 0 && impl_->interrupt_set;
}

void MemCard::set_cs(bool selected) {
    if (!impl_) return;
    Impl& im = *impl_;
    if (selected) {
        im.position = 0;
        return;
    }
    switch (im.command) {
        case cmd::SECTOR_ERASE:
            if (im.position > 2) {
                const size_t a = (size_t)im.address & im.mask();
                im.clear_block(a);
                im.command_done();
            }
            break;
        case cmd::CHIP_ERASE:
            if (im.position > 2) {
                std::memset(im.data.data(), 0xFF, im.data.size());
                im.persist(0, im.data.size());
                im.status &= (uint8_t)~STATUS_BUSY;
            }
            break;
        case cmd::PAGE_PROGRAM:
            if (im.position >= 5) {
                // Bytes clocked in one at a time (the SDK normally uses DMA, which writes directly).
                const size_t count = (size_t)im.position - 5;
                size_t addr = (size_t)im.address;
                for (size_t i = 0; i < count; i++) {
                    const uint8_t b = im.buffer[i & 127];
                    im.write_at(addr, &b, 1);
                    addr = (addr & ~(size_t)0x1FF) | ((addr + 1) & 0x1FF);
                }
                im.address = (uint32_t)addr;
                im.command_done();
            }
            break;
        default:
            break;
    }
}

uint8_t MemCard::transfer_byte(uint8_t byte) {
    if (!impl_) return 0xFF;
    Impl& im = *impl_;
    if (im.position == 0) {
        im.command = byte;
        byte = 0xFF;
        if (im.command == cmd::CLEAR_STATUS) {
            im.status &= (uint8_t)~(STATUS_PROGRAM_ERROR | STATUS_ERASE_ERROR);
            im.status |= STATUS_READY;
            im.interrupt_set = false;
            im.position = 0;
            return 0xFF;
        }
    } else {
        switch (im.command) {
            case cmd::NINTENDO_ID:
                byte = im.position == 1 ? 0x80
                                        : (uint8_t)(im.card_id() >> (24 - (((im.position - 2) & 3) * 8)));
                break;
            case cmd::READ_ARRAY: {
                switch (im.position) {
                    case 1:
                        im.address = (uint32_t)byte << 17;
                        byte = 0xFF;
                        break;
                    case 2:
                        im.address |= (uint32_t)byte << 9;
                        break;
                    case 3:
                        im.address |= ((uint32_t)(byte & 3)) << 7;
                        break;
                    case 4:
                        im.address |= (uint32_t)(byte & 0x7F);
                        break;
                    default:
                        break;
                }
                if (im.position > 1) {
                    uint8_t b = 0;
                    im.read_at(im.address, &b, 1);
                    byte = b;
                    if (im.position >= 9) {
                        im.address = (im.address & ~0x1FFu) | ((im.address + 1) & 0x1FFu);
                    }
                }
                break;
            }
            case cmd::READ_STATUS:
                byte = im.status;
                break;
            case cmd::READ_ID: {
                const uint16_t id = 0xC221u;
                if (im.position == 1) {
                    byte = (uint8_t)(id >> 8);
                } else if (im.position & 1) {
                    byte = (uint8_t)id;
                } else {
                    byte = (uint8_t)(id >> 8);
                }
                break;
            }
            case cmd::SECTOR_ERASE:
                if (im.position == 1) {
                    im.address = (uint32_t)byte << 17;
                } else if (im.position == 2) {
                    im.address |= (uint32_t)byte << 9;
                }
                byte = 0xFF;
                break;
            case cmd::SET_INTERRUPT:
                if (im.position == 1) im.interrupt_switch = byte;
                byte = 0xFF;
                break;
            case cmd::CHIP_ERASE:
                byte = 0xFF;
                break;
            case cmd::PAGE_PROGRAM:
                switch (im.position) {
                    case 1:
                        im.address = (uint32_t)byte << 17;
                        break;
                    case 2:
                        im.address |= (uint32_t)byte << 9;
                        break;
                    case 3:
                        im.address |= ((uint32_t)(byte & 3)) << 7;
                        break;
                    case 4:
                        im.address |= (uint32_t)(byte & 0x7F);
                        break;
                    default:
                        break;
                }
                if (im.position >= 5) im.buffer[(im.position - 5) & 0x7F] = byte;
                byte = 0xFF;
                break;
            default:
                byte = 0xFF;
                break;
        }
    }
    im.position += 1;
    return byte;
}

std::vector<uint8_t> MemCard::dma_read(size_t len) {
    std::vector<uint8_t> out(len, 0);
    if (impl_ && !impl_->data.empty()) impl_->read_at(impl_->address, out.data(), len);
    return out;
}

void MemCard::dma_write(const uint8_t* bytes, size_t len) {
    if (impl_ && !impl_->data.empty()) impl_->write_at(impl_->address, bytes, len);
}

}  // namespace fepor::rt
