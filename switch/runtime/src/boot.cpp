// SPDX-License-Identifier: GPL-2.0-or-later
// Disc image reader (ISO/GCM by disc offset; disc.rs IsoDisc) and the boot
// environment (boot.rs, dol.rs): DOL sections, low-memory globals, FST/BI2 at
// the top of MEM1.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <mutex>

#include "fepor/rt.h"

namespace fepor::rt {
namespace {

uint32_t be32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

constexpr uint64_t kBootBinSize = 0x440;
constexpr uint64_t kBi2Offset = 0x440;
constexpr size_t kBi2Size = 0x2000;
constexpr uint64_t kApploaderOffset = 0x2440;
constexpr size_t kApploaderHeader = 0x20;
constexpr size_t kDolHeaderSize = 0x100;
constexpr int kDolSections = 18;  // 7 text + 11 data
constexpr uint32_t kGcmMagic = 0xC2339F3Du;

// boot.rs: TV format in 0x800000CC (0 NTSC, 1 PAL).
uint32_t video_mode(const std::string& game_id) {
    if (game_id.size() > 3) {
        const char c = game_id[3];
        if (c == 'P' || c == 'D' || c == 'F' || c == 'S' || c == 'I' || c == 'H' || c == 'U') return 1;
    }
    return 0;
}

bool fail(std::string* err, const std::string& msg) {
    if (err) *err = msg;
    return false;
}

}  // namespace

Disc::Disc() = default;

Disc::~Disc() {
    if (fd_ >= 0) ::close(fd_);
}

bool Disc::open(const std::string& iso_path, std::string* err) {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    fd_ = ::open(iso_path.c_str(), O_RDONLY);
    if (fd_ < 0) return fail(err, "cannot open disc image " + iso_path);
    struct stat st {};
    if (fstat(fd_, &st) != 0) return fail(err, "cannot stat disc image " + iso_path);
    size_ = (uint64_t)st.st_size;
    boot_.assign(kBootBinSize, 0);
    if (!read_at(0, boot_.data(), boot_.size())) return fail(err, "disc image too small");
    if (be32(boot_.data() + 0x1C) != kGcmMagic) return fail(err, "GCM magic not found: not a GameCube disc image");
    game_id_.assign((const char*)boot_.data(), 6);
    bi2_.assign(kBi2Size, 0);
    if (!read_at(kBi2Offset, bi2_.data(), bi2_.size())) return fail(err, "cannot read bi2.bin");
    dol_off_ = be32(boot_.data() + 0x420);
    fst_off_ = be32(boot_.data() + 0x424);
    fst_size_ = be32(boot_.data() + 0x428);
    if (fst_off_ == 0 || fst_size_ == 0 || (uint64_t)fst_off_ + fst_size_ > size_)
        return fail(err, "bad FST location in the disc header");
    return true;
}

bool Disc::read_at(uint64_t offset, uint8_t* buf, size_t len) const {
    if (fd_ < 0) return false;
    if (offset + len > size_) return false;
    size_t got = 0;
#ifdef __SWITCH__
    // newlib has no pread: seek and read under a lock (guest threads share the disc fd).
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    while (got < len) {
        if (::lseek(fd_, (off_t)(offset + got), SEEK_SET) < 0) return false;
        const ssize_t n = ::read(fd_, buf + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
#else
    while (got < len) {
        const ssize_t n = ::pread(fd_, buf + got, len - got, (off_t)(offset + got));
        if (n <= 0) return false;
        got += (size_t)n;
    }
#endif
    return true;
}

bool Disc::sys_file(const char* name, std::vector<uint8_t>& out, std::string* err) const {
    out.clear();
    if (std::strcmp(name, "boot.bin") == 0) {
        out = boot_;
        return true;
    }
    if (std::strcmp(name, "bi2.bin") == 0) {
        out = bi2_;
        return true;
    }
    if (std::strcmp(name, "fst.bin") == 0) {
        out.resize(fst_size_);
        if (!read_at(fst_off_, out.data(), out.size())) return fail(err, "cannot read fst.bin");
        return true;
    }
    if (std::strcmp(name, "apploader.img") == 0) {
        uint8_t hdr[kApploaderHeader];
        if (!read_at(kApploaderOffset, hdr, sizeof hdr)) return fail(err, "cannot read the apploader header");
        const size_t len = kApploaderHeader + be32(hdr + 0x14) + be32(hdr + 0x18);
        out.resize(len);
        if (!read_at(kApploaderOffset, out.data(), len)) return fail(err, "cannot read apploader.img");
        return true;
    }
    if (std::strcmp(name, "main.dol") == 0) {
        uint8_t hdr[kDolHeaderSize];
        if (!read_at(dol_off_, hdr, sizeof hdr)) return fail(err, "cannot read the DOL header");
        uint32_t size = kDolHeaderSize;
        for (int i = 0; i < kDolSections; i++) {
            const uint32_t off = be32(hdr + i * 4);
            const uint32_t len = be32(hdr + 0x90 + i * 4);
            if (len != 0) {
                const uint64_t end = (uint64_t)off + len;
                if (end > size) size = (uint32_t)end;
            }
        }
        out.resize(size);
        if (!read_at(dol_off_, out.data(), size)) return fail(err, "cannot read main.dol");
        return true;
    }
    return fail(err, std::string("unknown system file ") + name);
}

bool boot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err) {
    std::vector<uint8_t> dol, boot, bi2, fst;
    if (!disc.sys_file("main.dol", dol, err)) return false;
    if (!disc.sys_file("boot.bin", boot, err)) return false;
    if (!disc.sys_file("bi2.bin", bi2, err)) return false;
    if (!disc.sys_file("fst.bin", fst, err)) return false;
    if (dol.size() < kDolHeaderSize) return fail(err, "DOL is shorter than its header");
    const uint8_t* h = dol.data();

    // Copy the section bytes into MEM1 (big-endian on the guest side, raw in memory).
    for (int i = 0; i < kDolSections; i++) {
        const uint32_t off = be32(h + i * 4);
        const uint32_t addr = be32(h + (i < 7 ? 0x48 : 0x64) + (i < 7 ? i : i - 7) * 4);
        const uint32_t size = be32(h + 0x90 + i * 4);
        if (size == 0) continue;
        if ((uint64_t)off + size > dol.size()) return fail(err, "DOL section outside the file");
        m.write_bytes(addr, dol.data() + off, size);
    }
    // BSS (h+0xD8/h+0xDC) is already zero: MEM1 starts zeroed and was never used.

    const uint32_t top = 0x80000000u + kRamSize;
    const uint32_t fst_size = ((uint32_t)fst.size() + 31u) & ~31u;
    const uint32_t fst_addr = top - fst_size;
    const uint32_t bi2_addr = fst_addr - (uint32_t)kBi2Size;

    m.write_bytes(0x80000000, boot.data(), 0x20);  // disc header head: ID, maker, disc number, version, magic
    m.write_bytes(0x80003180, boot.data(), 4);     // disc info block mirror
    m.write_bytes(fst_addr, fst.data(), fst.size());
    m.write_bytes(bi2_addr, bi2.data(), bi2.size() < kBi2Size ? bi2.size() : kBi2Size);

    const uint32_t mode = video_mode(disc.game_id());
    m.write_u32(0x80000020, 0x0D15EA5Eu);  // boot kind: normal
    m.write_u32(0x80000024, 1);            // version
    m.write_u32(0x80000028, kRamSize);     // physical memory size
    m.write_u32(0x8000002C, 1);            // console type: retail
    m.write_u32(0x80000030, 0);            // arena low (OSInit sets it)
    m.write_u32(0x80000034, bi2_addr);     // arena high
    m.write_u32(0x80000038, fst_addr);
    m.write_u32(0x8000003C, fst_size);
    m.write_u32(0x800000CC, mode);
    m.hw.set_video_mode(mode == 1);
    m.write_u32(0x800000D0, (uint32_t)kAramSize);  // ARAM size
    m.write_u32(0x800000EC, top);                  // top of RAM
    m.write_u32(0x800000F0, kRamSize);             // simulated memory size
    m.write_u32(0x800000F4, bi2_addr);
    m.write_u32(0x800000F8, 162000000u);           // bus clock
    m.write_u32(0x800000FC, 486000000u);           // CPU clock

    *entry = be32(h + 0xE0);
    m.hw.attach_disc(&disc);
    return true;
}

}  // namespace fepor::rt
