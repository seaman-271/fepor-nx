// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/rvz.h"

#include <algorithm>
#include <cstring>

#include "fepor/zstd.h"

namespace fepor::rt {
namespace {

constexpr uint32_t kNone = 0, kZstd = 5;
constexpr uint32_t kCompressed = 1u << 31;
constexpr size_t kFileHead = 0x48, kDiscHead = 0xDC;
constexpr uint32_t kSector = 0x8000;
constexpr uint32_t kMaxChunk = 2u << 20;  // Dolphin's largest
constexpr uint32_t kMostChunks = 1u << 18;
constexpr size_t kKeep = 2u << 20;        // memory for unpacked chunks

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

// The numbers that fill the unused parts of a GameCube disc: a lagged Fibonacci generator,
// started anew in every sector. An .rvz has only its seed.
class Padding {
public:
    static constexpr size_t kSeed = 17 * 4;

    explicit Padding(const uint8_t* seed) {
        for (int i = 0; i < 17; i++) words_[i] = be32(seed + 4 * i);
        for (int i = 17; i < kWords; i++) words_[i] = words_[i - 17] << 23 ^ words_[i - 16] >> 9 ^ words_[i - 1];
        for (int i = 0; i < 4; i++) next();
    }
    void skip(size_t n) {
        for (at_ += n; at_ >= sizeof bytes_; at_ -= sizeof bytes_) next();
    }
    void write(uint8_t* out, size_t n) {
        while (n) {
            const size_t part = std::min(n, sizeof bytes_ - at_);
            std::memcpy(out, bytes_ + at_, part);
            out += part;
            n -= part;
            skip(part);
        }
    }

private:
    static constexpr int kWords = 521;
    void next() {
        for (int i = 0; i < 32; i++) words_[i] ^= words_[i + kWords - 32];
        for (int i = 32; i < kWords; i++) words_[i] ^= words_[i - 32];
        for (int i = 0; i < kWords; i++) {
            const uint32_t w = words_[i];
            bytes_[4 * i] = (uint8_t)(w >> 24);
            bytes_[4 * i + 1] = (uint8_t)(w >> 18);  // not 16
            bytes_[4 * i + 2] = (uint8_t)(w >> 8);
            bytes_[4 * i + 3] = (uint8_t)w;
        }
    }
    uint32_t words_[kWords];
    uint8_t bytes_[kWords * 4];
    size_t at_ = 0;
};

// Stored bytes and stretches of padding in turn, each with its length.
bool fill_padding(const std::vector<uint8_t>& in, uint64_t offset, uint8_t* out, size_t len) {
    size_t p = 0, done = 0;
    while (done < len && in.size() - p >= 4) {
        const uint32_t word = be32(&in[p]);
        p += 4;
        const size_t n = word & ~kCompressed;
        if (n > len - done) return false;
        if (word & kCompressed) {
            if (in.size() - p < Padding::kSeed) return false;
            Padding padding(&in[p]);
            p += Padding::kSeed;
            padding.skip((offset + done) % kSector);
            padding.write(out + done, n);
        } else {
            if (in.size() - p < n) return false;
            std::memcpy(out + done, &in[p], n);
            p += n;
        }
        done += n;
    }
    return done == len;
}

bool fail(std::string* err, const std::string& msg) {
    if (err) *err = msg;
    return false;
}

const char* method_name(uint32_t method) {
    static constexpr const char* kNames[] = {"", "purge", "bzip2", "LZMA", "LZMA2"};
    return method < std::size(kNames) ? kNames[method] : "an unknown method";
}

}  // namespace

bool Rvz::is_rvz(const uint8_t (&head)[4]) { return std::memcmp(head, "RVZ\1", 4) == 0; }

bool Rvz::unpack(bool compressed, const std::vector<uint8_t>& in, size_t size, std::vector<uint8_t>& out, size_t room) {
    if (!compressed || !zstd_) {
        out.assign(in.begin(), in.begin() + (ptrdiff_t)std::min(size, room));
        return true;
    }
    out.resize(room);
    const size_t n = zstd_unpack(in.data(), size, out.data(), room);
    if (n == kZstdError) return false;
    out.resize(n);
    return true;
}

bool Rvz::table(uint64_t at, uint32_t stored, size_t size, std::vector<uint8_t>& out) {
    raw_.resize(stored + kZstdSlack);
    return file_(at, raw_.data(), stored) && unpack(true, raw_, stored, out, size) && out.size() == size;
}

bool Rvz::open(ReadFile file, std::string* err) {
    file_ = std::move(file);
    uint8_t h[kFileHead + kDiscHead];
    if (!file_(0, h, sizeof h)) return fail(err, "the .rvz file is cut off");
    const uint8_t* const d = h + kFileHead;
    if (be32(d) != 1) return fail(err, "this .rvz file is not a GameCube disc");
    const uint32_t method = be32(d + 4);
    if (method != kNone && method != kZstd)
        return fail(err, std::string("this .rvz file is compressed with ") + method_name(method) +
                             "; convert it again in Dolphin and choose Zstandard");
    zstd_ = method == kZstd;
    size_ = be64(h + 0x24);
    chunkSize_ = be32(d + 0x0C);
    if (chunkSize_ < kSector || chunkSize_ > kMaxChunk) return fail(err, "the .rvz file is damaged");
    std::memcpy(head_, d + 0x10, sizeof head_);
    const uint32_t runs = be32(d + 0xB4), chunks = be32(d + 0xC4);
    std::vector<uint8_t> t;
    if (runs > 4096 || chunks > kMostChunks || !table(be64(d + 0xB8), be32(d + 0xC0), runs * size_t{24}, t))
        return fail(err, "the .rvz file is damaged");
    runs_.resize(runs);
    for (uint32_t i = 0; i < runs; i++) {
        const uint8_t* const e = &t[i * size_t{24}];
        const uint64_t offset = be64(e), into = offset % kSector;  // the first run leaves out the disc's header
        runs_[i] = {offset - into, be64(e + 8) + into, be32(e + 16), be32(e + 20)};
    }
    if (!table(be64(d + 0xC8), be32(d + 0xD0), chunks * size_t{12}, t)) return fail(err, "the .rvz file is damaged");
    chunks_.resize(chunks);
    for (uint32_t i = 0; i < chunks; i++) {
        const uint8_t* const e = &t[i * size_t{12}];
        chunks_[i] = {be32(e), be32(e + 4), be32(e + 8)};
    }
    kept_.assign(std::clamp<size_t>(kKeep / chunkSize_, 2, 16), {});
    return true;
}

const uint8_t* Rvz::chunk(uint32_t number, uint64_t offset, size_t len) {
    if (number >= chunks_.size()) return nullptr;
    Kept* slot = &kept_[0];
    for (Kept& k : kept_) {
        if (k.chunk == number && k.data.size() >= len) {
            k.used = ++clock_;
            return k.data.data();
        }
        if (k.used < slot->used) slot = &k;
    }
    const Chunk& c = chunks_[number];
    const uint32_t stored = c.stored & ~kCompressed;
    slot->chunk = UINT32_MAX;
    if (stored == 0) {
        slot->data.assign(len, 0);
    } else {
        if (stored > 2 * kMaxChunk || c.packed > 2 * kMaxChunk) return nullptr;
        raw_.resize(stored + kZstdSlack);
        if (!file_(uint64_t{c.at} * 4, raw_.data(), stored)) return nullptr;
        const bool compressed = c.stored & kCompressed;
        if (c.packed) {
            if (!unpack(compressed, raw_, stored, packed_, c.packed)) return nullptr;
            slot->data.resize(len);
            if (!fill_padding(packed_, offset, slot->data.data(), len)) return nullptr;
        } else if (!unpack(compressed, raw_, stored, slot->data, len) || slot->data.size() != len) {
            return nullptr;
        }
    }
    slot->chunk = number;
    slot->used = ++clock_;
    return slot->data.data();
}

void Rvz::where(uint64_t offset, uint64_t len, std::vector<std::pair<uint64_t, uint64_t>>& out) const {
    for (const Run& r : runs_) {
        const uint64_t from = std::max(offset, r.offset), to = std::min(offset + len, r.offset + r.size);
        if (from >= to) continue;
        for (uint64_t k = (from - r.offset) / chunkSize_; k <= (to - 1 - r.offset) / chunkSize_ && k < r.count; k++) {
            if (r.first + k >= chunks_.size()) return;
            const Chunk& c = chunks_[size_t(r.first + k)];
            if (const uint32_t stored = c.stored & ~kCompressed) out.emplace_back(uint64_t{c.at} * 4, uint64_t{c.at} * 4 + stored);
        }
    }
}

bool Rvz::read_at(uint64_t offset, uint8_t* buf, size_t len) {
    std::lock_guard<std::mutex> lk(mu_);
    while (len) {
        size_t n = len;
        if (offset < sizeof head_) {
            n = std::min(n, sizeof head_ - (size_t)offset);
            std::memcpy(buf, head_ + offset, n);
        } else {
            uint64_t next = UINT64_MAX;
            const Run* run = nullptr;
            for (const Run& r : runs_) {
                if (offset >= r.offset && offset - r.offset < r.size) run = &r;
                else if (r.offset > offset) next = std::min(next, r.offset);
            }
            if (run) {
                const uint64_t k = (offset - run->offset) / chunkSize_, start = run->offset + k * chunkSize_;
                const size_t size = (size_t)std::min<uint64_t>(chunkSize_, run->offset + run->size - start);
                const uint8_t* const data = k < run->count ? chunk(run->first + (uint32_t)k, start, size) : nullptr;
                if (!data) return false;
                n = std::min(n, size - (size_t)(offset - start));
                std::memcpy(buf, data + (offset - start), n);
            } else {  // not stored: zeros
                n = (size_t)std::min<uint64_t>(n, next - offset);
                std::memset(buf, 0, n);
            }
        }
        buf += n;
        offset += n;
        len -= n;
    }
    return true;
}

}  // namespace fepor::rt
