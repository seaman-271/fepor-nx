// SPDX-License-Identifier: GPL-2.0-or-later
// Disc image reader (ISO/GCM by disc offset; disc.rs IsoDisc, .rvz in rvz.cpp) and the boot
// environment (boot.rs, dol.rs): DOL sections, low-memory globals, FST/BI2 at
// the top of MEM1.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "fepor/disc_copy.h"
#include "fepor/port_hooks.h"
#include "fepor/rt.h"
#include "fepor/rvz.h"

bool fepor::wide_screen = true;

bool fepor::undub_available = false;

namespace fepor::rt {
namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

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
    if (japan_fd_ >= 0) ::close(japan_fd_);
}

bool Disc::open(const std::string& iso_path, std::string* err) {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    fd_ = ::open(iso_path.c_str(), O_RDONLY);
    if (fd_ < 0) return fail(err, "cannot open disc image " + iso_path);
    struct stat st{};
    if (fstat(fd_, &st) != 0) return fail(err, "cannot stat disc image " + iso_path);
    size_ = (uint64_t)st.st_size;
    path_ = iso_path;
    copy_ = std::make_unique<DiscCopy>();
    rvz_.reset();
    uint8_t magic[4] = {};
    if (read_file(fd_, 0, magic, sizeof magic) && Rvz::is_rvz(magic)) {
        rvz_ = std::make_unique<Rvz>();
        const auto file = [this, end = size_](uint64_t offset, uint8_t* buf, size_t len) {
            return offset <= end && len <= end - offset &&
                   ((copy_ && copy_->read(offset, buf, len)) || read_file(fd_, offset, buf, len));
        };
        if (!rvz_->open(file, err)) return false;
        size_ = rvz_->size();
    }
    disc_size_ = size_;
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

bool Disc::read_file(int fd, uint64_t offset, uint8_t* buf, size_t len) {
    size_t got = 0;
#ifdef __SWITCH__
    // newlib has no pread: seek and read under a lock (threads share the file).
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    while (got < len) {
        if (::lseek(fd, (off_t)(offset + got), SEEK_SET) < 0) return false;
        const ssize_t n = ::read(fd, buf + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
#else
    while (got < len) {
        const ssize_t n = ::pread(fd, buf + got, len - got, (off_t)(offset + got));
        if (n <= 0) return false;
        got += (size_t)n;
    }
#endif
    return true;
}

bool Disc::read_disc(uint64_t offset, uint8_t* buf, size_t len) const {
    if (offset + len > disc_size_) {  // the pieces after the end; nothing lies between them
        const size_t on_disc = offset < disc_size_ ? size_t(disc_size_ - offset) : 0;
        std::memset(buf + on_disc, 0, len - on_disc);
        len = on_disc;
    }
    if (len == 0) return true;
    if (rvz_) return rvz_->read_at(offset, buf, len);
    return (copy_ && copy_->read(offset, buf, len)) || read_file(fd_, offset, buf, len);
}

void Disc::start_copy() {
    std::vector<uint8_t> fst;
    if (!sys_file("fst.bin", fst, nullptr) || fst.size() < 12) return;
    const size_t n = be32(fst.data() + 8);
    if (n > fst.size() / 12) return;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    for (size_t i = 1; i < n; i++) {
        const uint8_t* const e = fst.data() + i * 12;
        const size_t name = n * 12 + (be32(e) & 0xFFFFFFu);
        if (e[0] != 0 || name >= fst.size()) continue;
        const uint8_t* const text = fst.data() + name;
        const uint8_t* const stop = std::find(text, static_cast<const uint8_t*>(fst.data()) + fst.size(), uint8_t{0});
        if (stop - text > 4 && (!std::memcmp(stop - 4, ".thp", 4) || !std::memcmp(stop - 4, ".stm", 4))) continue;
        const uint64_t at = be32(e + 4), size = be32(e + 8);
        if (!size || at + size > disc_size_) continue;
        if (rvz_) rvz_->where(at, size, ranges);
        else ranges.emplace_back(at, at + size);
    }
    // Neighbours become one part, with the small gaps between them.
    constexpr uint64_t kGap = 256u << 10;
    std::sort(ranges.begin(), ranges.end());
    std::vector<DiscCopy::Part> parts;
    for (const auto& [from, to] : ranges) {
        if (!parts.empty() && from <= parts.back().to + kGap) parts.back().to = std::max(parts.back().to, to);
        else parts.push_back({from, to});
    }
    copy_->start(path_, std::move(parts), [] { return machine().hw.disc_loading(); });
}

void Disc::stop_copy() {
    if (copy_) copy_->stop();
}

bool Disc::lay_japan(uint64_t offset, uint8_t* buf, size_t len) const {
    const uint64_t end = offset + len;
    auto first = std::upper_bound(japan_.begin(), japan_.end(), offset,
                                  [](uint64_t at, const Piece& p) { return at < (uint64_t)p.at + p.len; });
    auto last = first;
    while (last != japan_.end() && last->at < end) ++last;
    if (first == last) return true;
    // Neighbours on the disc are neighbours in the file: one read for all of them.
    const uint32_t from = first->from;
    std::vector<uint8_t> data(std::prev(last)->from + std::prev(last)->len - from);
    if (!read_file(japan_fd_, from, data.data(), data.size())) return false;
    for (; first != last; ++first) {
        const uint64_t a = std::max<uint64_t>(offset, first->at), b = std::min<uint64_t>(end, (uint64_t)first->at + first->len);
        std::memcpy(buf + (a - offset), data.data() + (first->from - from) + (a - first->at), size_t(b - a));
    }
    return true;
}

bool Disc::add_japan(const std::string& path, std::string* err) {
    constexpr size_t kHead = 24, kEntry = 12;
    constexpr uint32_t kManiac = 1, kVoices = 2;
    struct stat st{};
    japan_fd_ = ::open(path.c_str(), O_RDONLY);
    uint8_t head[kHead];
    if (japan_fd_ < 0 || fstat(japan_fd_, &st) != 0 || (uint64_t)st.st_size < kHead ||
        !read_file(japan_fd_, 0, head, sizeof head) || std::memcmp(head, "FEPORJP1", 8) != 0)
        return fail(err, "not made by this version's installer");
    const uint32_t flags = be32(head + 8), count = be32(head + 12);
    if (be32(head + 20) != (uint64_t)st.st_size || count > (st.st_size - kHead) / kEntry)
        return fail(err, "it is cut off; copy it again");
    std::vector<uint8_t> fst, table(count * kEntry);
    if (!sys_file("fst.bin", fst, err) || !read_file(japan_fd_, kHead, table.data(), table.size()))
        return fail(err, "cannot read it");
    uint32_t hash = 0x811c9dc5u;  // FNV-1a
    for (const uint8_t b : fst) hash = (hash ^ b) * 0x01000193u;
    if (hash != be32(head + 16)) return fail(err, "it was made with another USA disc");
    std::vector<Piece> pieces(count);
    uint64_t end = 0, from = kHead + table.size();
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* const e = table.data() + i * kEntry;
        const Piece p = pieces[i] = {be32(e), be32(e + 4), be32(e + 8)};
        if (p.at < end || p.from != from || p.len > (uint64_t)st.st_size - from) return fail(err, "it is damaged");
        end = (uint64_t)p.at + p.len;
        from += p.len;
    }
    japan_ = std::move(pieces);
    size_ = std::max<uint64_t>(size_, (end + 0xFFFF) & ~0xFFFFull);  // the game reads whole sectors, di.cpp whole blocks
    maniac_available = (flags & kManiac) != 0;
    undub_available = (flags & kVoices) != 0;
    log_printf("boot: japan.dat: %s%s%s\n", flags & kManiac ? "Maniac" : "", flags == (kManiac | kVoices) ? " and " : "",
               flags & kVoices ? "Japanese voices" : "");
    return true;
}

bool Disc::read_at(uint64_t offset, uint8_t* buf, size_t len) const {
    if (fd_ < 0) return false;
    if (offset + len > size_) return false;
    if (!read_disc(offset, buf, len) || !lay_japan(offset, buf, len)) return false;
    if (sword_fix_ && offset < sword_fix_ + 3 && offset + len > sword_fix_) {
        static constexpr uint8_t kReturn[3] = {0x19, 0x00, 0x39};  // push 0, return
        for (uint64_t i = 0; i < 3; i++)
            if (sword_fix_ + i >= offset && sword_fix_ + i < offset + len) buf[sword_fix_ + i - offset] = kReturn[i];
    }
    return true;
}

// Ike's extra Iron Swords. The US release left an event in chapter 1's
// script (function 28 of Scripts/C02.cmb) that hands him three more on turn 1,
// besides the one he gets after the prologue. Its body returns at once instead.
void Disc::find_sword_event(const std::vector<uint8_t>& fst) {
    sword_fix_ = 0;
    if (fst.size() < 12) return;
    const size_t n = be32(fst.data() + 8);
    if (n > fst.size() / 12) return;
    static constexpr uint8_t kEvent[43] = {0x07, 0x00, 0x1d, 0x05, 0x0b, 0x38, 0x08, 0x63, 0x01, 0x21, 0x01,
                                           0x00, 0x1d, 0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x01, 0x00,
                                           0x1d, 0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x01, 0x00, 0x1d,
                                           0x0b, 0x09, 0x38, 0x0b, 0x17, 0x02, 0x20, 0x19, 0x00, 0x39};
    for (size_t i = 1; i < n; i++) {
        const uint8_t* e = fst.data() + i * 12;
        const size_t name = n * 12 + (be32(e) & 0xFFFFFFu);
        if (e[0] != 0 || name + 8 > fst.size() || std::memcmp(fst.data() + name, "C02.cmb", 8) != 0) continue;
        const uint64_t at = (uint64_t)be32(e + 4) + 0x1fe4;
        uint8_t code[sizeof kEvent];
        if (read_at(at, code, sizeof code) && std::memcmp(code, kEvent, sizeof code) == 0) {
            sword_fix_ = at;
            log_printf("boot: chapter 1 no longer gives Ike three extra Iron Swords\n");
        }
        return;
    }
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

namespace {
// Based on the community's widescreen code, which makes the 2D picture 812 units
// wide and so 5% too wide on screen. 4:3 to 16:9 is 640 x 4/3 = 853.3 units,
// from -101.3 to 752, centred on the game's 304. Elements at the sides move.
constexpr struct WideWord {
    uint32_t addr, oldValue, value;
    bool check;
} kWideWords[] = {
    {0x80007b48u, 0x481faff5u, 0x4bffc0b9u, true}, {0x80007ffcu, 0x481fab41u, 0x4bffbc05u, true},
    {0x80008378u, 0x481fa7c5u, 0x4bffb889u, true}, {0x80008724u, 0x481fa419u, 0x4bffb4ddu, true},
    {0x80008a94u, 0x481fa0a9u, 0x4bffb16du, true}, {0x8004ddc8u, 0x7c7f1b78u, 0x3be0ffffu, true},
    {0x80056b38u, 0xc02285a8u, 0xc022b4a0u, true}, {0x800683fcu, 0xec010024u, 0xc002b398u, true},
    {0x800723d4u, 0x38600190u, 0x386001e9u, true}, {0x8007cb74u, 0xc02288b8u, 0xc022b4a0u, true},
    {0x8007cb7cu, 0xfc600890u, 0xc06288b8u, true}, {0x8007cb80u, 0xfc800890u, 0xfc801890u, true},
    {0x8007cbe0u, 0xc02288b8u, 0xc022b4a0u, true}, {0x800854ccu, 0xc02288b8u, 0xc022b4a0u, true},
    {0x80085538u, 0xc02288b8u, 0xc022b4a0u, true}, {0x8008f42cu, 0x7c7c1b78u, 0x3b801000u, true},
    {0x8009a714u, 0xc0428c84u, 0xc042b4a0u, true}, {0x8009a808u, 0xc0428c84u, 0xc042b4a0u, true},
    {0x800a60d0u, 0x20860260u, 0x38c001e8u, true}, {0x800a60d8u, 0x5484f87eu, 0x38800040u, true},
    {0x800a82d4u, 0xc0229000u, 0xc022b4a0u, true}, {0x800a82dcu, 0xfc400890u, 0xc0429000u, true},
    {0x800aeac8u, 0xc022911cu, 0xc022b4a0u, true}, {0x800aeb28u, 0xc022911cu, 0xc022b4a0u, true},
    {0x800b8bc4u, 0x7c791b78u, 0x3b230065u, true}, {0x800b8cccu, 0x7c7a1b78u, 0x3b43ffa7u, true},
    {0x800c6134u, 0x4813ca09u, 0x4bf3dacdu, true}, {0x800c64b0u, 0x4813c68du, 0x4bf3d751u, true},
    {0x800c6818u, 0x4813c325u, 0x4bf3d3e9u, true}, {0x800c6f14u, 0x4813bc29u, 0x4bf3ccedu, true},
    {0x800e27bcu, 0xc0229388u, 0xc022b4a0u, true}, {0x800e27ccu, 0xfc400890u, 0xc0429388u, true},
    {0x800e27d4u, 0xc082938cu, 0xc082b4a4u, true}, {0x8010a378u, 0xa87f000cu, 0x4bef9894u, true},
    {0x8011a35cu, 0x38e00260u, 0x38e0ff9au, true}, {0x8011a37cu, 0xb13f000au, 0xb0ff000au, true},
    {0x8011a384u, 0xb0ff000eu, 0xb09f000eu, true}, {0x8011a394u, 0xb0ff0016u, 0xb09f0016u, true},
    {0x801257bcu, 0xc02297acu, 0xc022b4a0u, true}, {0x801257c4u, 0xfc400890u, 0xc04297acu, true},
    {0x801257c8u, 0xc08297a8u, 0xc082b4a4u, true}, {0x801328b0u, 0x3860017cu, 0x386001e1u, true},
    {0x80142f34u, 0xb01d0114u, 0x4bec0cf0u, true}, {0x80165670u, 0x38600000u, 0x3860ff9au, true},
    {0x80165674u, 0xa8bf000eu, 0x38a00358u, true}, {0x8016e104u, 0xc0229ed4u, 0xc022b4a0u, true},
    {0x8016e10cu, 0xfc400890u, 0xc0429ed4u, true}, {0x8018e71cu, 0xc022a240u, 0xc022b4a0u, true},
    {0x8018e724u, 0xfc600890u, 0xc062a240u, true}, {0x8018e728u, 0xfc800890u, 0xfc801890u, true},
    {0x8018e788u, 0xc022a240u, 0xc022b4a0u, true}, {0x80190b40u, 0x3884fffeu, 0x3884ffc3u, true},
    {0x801b4444u, 0xc022a564u, 0xc022b4a0u, true}, {0x801b4448u, 0xfc400890u, 0xc042a564u, true},
    {0x801b444cu, 0xfc600890u, 0xfc601090u, true}, {0x801b4450u, 0xfc800890u, 0xfc801090u, true},
    {0x801eb9ecu, 0x38e00260u, 0x38e0ff9au, true}, {0x801eba0cu, 0xb13f000au, 0xb0ff000au, true},
    {0x801eba14u, 0xb0ff000eu, 0xb09f000eu, true}, {0x801eba24u, 0xb0ff0016u, 0xb09f0016u, true},
    {0x80236bb4u, 0xc882b4a0u, 0xc882b508u, true}, {0x80369138u, 0x44180000u, 0x44555555u, true},
    {0x80369420u, 0x44180000u, 0x44555555u, true}, {0x803697a4u, 0x43fa0000u, 0x44104000u, true},
    {0x803697a8u, 0x43d80000u, 0x43fd8000u, true}, {0x80369b6cu, 0x44180000u, 0x44555555u, true},
    {0x80369c9cu, 0x44200000u, 0x44555555u, true}, {0x8036ab24u, 0x44180000u, 0x44555555u, true},
    {0x8036ad98u, 0x441d8000u, 0x443e0000u, true}, {0x8036adb8u, 0x43ce0000u, 0x44004000u, true},
    {0x8036add8u, 0x44180000u, 0x44555555u, true}, {0x8036b0fcu, 0x44180000u, 0x44555555u, true},
    {0x8036c000u, 0x41700000u, 0xc2caaaabu, true}, {0x8036c004u, 0x00000000u, 0x443c0000u, true},
    {0x80003c00u, 0x00000000u, 0xc062b4a0u, true}, {0x80003c04u, 0x00000000u, 0xc082b4a4u, true},
    {0x80003c08u, 0x00000000u, 0x481fef34u, true}, {0x80003c0cu, 0x00000000u, 0xa87f000cu, true},
    {0x80003c10u, 0x00000000u, 0x28030260u, true}, {0x80003c14u, 0x00000000u, 0x4082000cu, true},
    {0x80003c18u, 0x00000000u, 0x3800ff9au, true}, {0x80003c1cu, 0x00000000u, 0x38600358u, true},
    {0x80003c20u, 0x00000000u, 0x4810675cu, true}, {0x80003c24u, 0x00000000u, 0x38e70059u, true},
    {0x80003c28u, 0x00000000u, 0x39800010u, true}, {0x80003c2cu, 0x00000000u, 0xb19d0114u, true},
    {0x80003c30u, 0x00000000u, 0x4813f308u, true}, {0x80056ba4u, 0xc02285a8u, 0xc022b4a0u, true},
    {0x80056ba8u, 0xfc400890u, 0xc04285a8u, true}, {0x80056bacu, 0xfc600890u, 0xfc601090u, true},
    {0x80056bb0u, 0xfc800890u, 0xfc801890u, true},
};

// The generated code asks wide_screen. The words in memory are for the constants in it, and
// for the interpreter that finishes the functions of a save state (interp.cpp).
void write_aspect(Machine& m) {
    for (const WideWord& w : kWideWords) m.write_u32(w.addr, wide_screen ? w.value : w.oldValue);
}

// Windows that are open in a save state from the other layout: the game works out their place
// once, when they open.
void move_open_windows(Machine& m) {
    constexpr uint32_t kProcesses = 0x802a0000u, kProcessesEnd = 0x802b0000u;
    constexpr uint32_t kTerrainInfo = 0x80289eb8u, kPopup = 0x80297ff8u;  // scripts of the processes
    constexpr uint32_t kWideLeft = 0xc2caaaabu;                          // -101.33f, the left edge in 16:9
    for (uint32_t at = kProcesses; at < kProcessesEnd; at += 4) {
        const uint32_t script = m.read_u32(at);
        if (script == kTerrainInfo) {  // terrain, goal and turn: how far they have slid in
            const uint32_t left = m.read_u32(at + 0x30);
            if (left == 0 || left == kWideLeft) m.write_u32(at + 0x30, wide_screen ? kWideLeft : 0);
        } else if (script == kPopup) {  // the notice at the top right (801328a4)
            const uint32_t place = m.read_u32(at + 0x3c);
            if (place == 0x01e10050u || place == 0x017c0050u)
                m.write_u32(at + 0x3c, wide_screen ? 0x01e10050u : 0x017c0050u);
        }
    }
    // The dark sheets behind menus (8011a2fc, 801eb98c): left/top, right/bottom, size.
    constexpr uint32_t kSheet = 0x802921e0u;
    for (uint32_t at = 0x80370000u; at < 0x817e0000u; at += 4) {
        if (m.read_u32(at) != kSheet) continue;
        const uint32_t left = m.read_u32(at + 0x8) & 0xffffu, right = m.read_u32(at + 0xc) & 0xffffu;
        const bool wasWide = left == 0xff9au && right == 0x316u, wasNarrow = left == 0 && right == 0x260u;
        if (wasWide == wide_screen || !(wasWide || wasNarrow)) continue;
        m.write_u32(at + 0x8, (m.read_u32(at + 0x8) & 0xffff0000u) | (wide_screen ? 0xff9au : 0u));
        m.write_u32(at + 0xc, wide_screen ? 0x316u : 0x260u);
        m.write_u32(at + 0x14, (m.read_u32(at + 0x14) & 0xffff0000u) | (wide_screen ? 0x316u : 0x260u));
    }
}
}  // namespace

std::atomic<bool> g_wide_wanted{true};

void aspect_after_state() {
    write_aspect(machine());
    move_open_windows(machine());
}

bool boot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err) {
    std::vector<uint8_t> dol, boot, bi2, fst;
    if (!disc.sys_file("main.dol", dol, err)) return false;
    if (!disc.sys_file("boot.bin", boot, err)) return false;
    if (!disc.sys_file("bi2.bin", bi2, err)) return false;
    if (!disc.sys_file("fst.bin", fst, err)) return false;
    if (dol.size() < kDolHeaderSize) return fail(err, "DOL is shorter than its header");
    disc.find_sword_event(fst);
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
    // Same GFEE01 revision as the generated wide code. Validate before applying.
    if (disc.game_id() != "GFEE01") return fail(err, "Wide build requires GFEE01");
    for (const WideWord& w : kWideWords)
        if (w.check && m.read_u32(w.addr) != w.oldValue) return fail(err, "Wrong disc revision for native widescreen");
    wide_screen = g_wide_wanted.load(std::memory_order_relaxed);
    write_aspect(m);
    log_printf("wide: %s\n", wide_screen ? "16:9" : "4:3, without the widescreen patch");
    // BSS (h+0xD8/h+0xDC) is already zero: MEM1 starts zeroed and was never used
    // (reboot_machine() clears it).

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
    m.write_u32(0x800000F8, 162000000u);  // bus clock
    m.write_u32(0x800000FC, 486000000u);  // CPU clock

    *entry = be32(h + 0xE0);
    m.hw.attach_disc(&disc);
    return true;
}

// Start again from power-on state, as the console does after a reset.
bool reboot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err) {
    m.hw.reset();
    std::fill(m.ram.begin(), m.ram.end(), 0);
    fepor::memory_written(0, kRamSize);
    std::fill(std::begin(m.cpu_sprs), std::end(m.cpu_sprs), 0);
    m.dec_armed = false;
    return boot_machine(m, disc, entry, err);
}

// The logos are steps of a command list in the game's data (GFEE01). Lists
// use words of (argument << 16 | command), some followed by an address. After its
// setup, E_OpeningLogo shows the health warning and three logos (0x8028d7d4).
// Replace them with the list's own remaining steps: wait for the background
// loading (0x8028d89c), then the clean-up (0x8028d8bc).
void skip_logos(Machine& m) {
    uint32_t to = 0x8028d7d4u;
    if (m.read_u32(to) != 0x0008100au || m.read_u32(0x8028d89cu) != 0x0000200fu || m.read_u32(0x8028d904u) != 0) return;
    for (uint32_t at = 0x8028d89cu; at < 0x8028d8acu; at += 4, to += 4) m.write_u32(to, m.read_u32(at));
    for (uint32_t at = 0x8028d8bcu; at < 0x8028d908u; at += 4, to += 4) m.write_u32(to, m.read_u32(at));
    log_printf("boot: intro logos skipped\n");
}

}  // namespace fepor::rt
