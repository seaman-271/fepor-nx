// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/state_file.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "fepor/rt.h"
#include "jpeg.h"

namespace fepor::rt {
namespace {

constexpr uint32_t kBlock = 1u << 20;
constexpr uint32_t kVersion = 1;
constexpr uint32_t kPreviewW = 480, kPreviewH = 270;

struct Header {
    char magic[8] = {'F', 'E', 'P', 'O', 'R', 'S', 'S', '\n'};
    char disc[8] = {'G', 'F', 'E', 'E', '0', '1', 0, 0};
    uint32_t version = kVersion, reserved = 0;
    int64_t time = 0;
    bool good() const {
        const Header h;
        return !std::memcmp(magic, h.magic, sizeof magic) && !std::memcmp(disc, h.disc, sizeof disc);
    }
};
struct BlockHeader {
    uint32_t size, packed, check;
};

uint32_t checksum(const uint8_t* p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        h = (h ^ v) * 0xD6E8FEB86659FD93ull;
        h ^= h >> 32;
    }
    for (; n; n--) h = (h ^ *p++) * 0x100000001B3ull;
    return uint32_t(h ^ h >> 32);
}

uint32_t load32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// ---- Packing: runs of plain bytes and repeats from the last 64 KiB, as in LZ4.

/// Returns the packed size, or 0 if it would not be smaller than `room`.
size_t pack(const uint8_t* in, size_t n, uint8_t* out, size_t room, std::vector<uint32_t>& table) {
    constexpr int kBits = 14;
    table.assign(size_t(1) << kBits, 0);
    const uint8_t* const outEnd = out + room;
    uint8_t* o = out;
    size_t at = 0, plain = 0;
    const auto put = [&](size_t length, size_t back, size_t repeat) {  // back 0: the end
        if (size_t(outEnd - o) < length + length / 255 + repeat / 255 + 8) return false;
        const size_t m = back ? repeat - 4 : 0;
        *o++ = uint8_t(std::min<size_t>(length, 15) << 4 | std::min<size_t>(m, 15));
        const auto more = [&](size_t v) {
            if (v < 15) return;
            for (v -= 15; v >= 255; v -= 255) *o++ = 255;
            *o++ = uint8_t(v);
        };
        more(length);
        std::memcpy(o, in + plain, length);
        o += length;
        if (back) {
            *o++ = uint8_t(back);
            *o++ = uint8_t(back >> 8);
            more(m);
        }
        return true;
    };
    while (at + 12 < n) {
        const uint32_t v = load32(in + at), slot = v * 2654435761u >> (32 - kBits);
        const size_t before = table[slot];  // position + 1
        table[slot] = uint32_t(at + 1);
        if (!before || at - (before - 1) > 0xFFFF || at == before - 1 || load32(in + before - 1) != v) {
            at += 1 + ((at - plain) >> 6);  // hurry through what does not repeat
            continue;
        }
        const size_t from = before - 1;
        size_t length = 4;
        while (at + length < n && in[from + length] == in[at + length]) length++;
        if (!put(at - plain, at - from, length)) return 0;
        at += length;
        plain = at;
    }
    return put(n - plain, 0, 0) ? size_t(o - out) : 0;
}

bool unpack(const uint8_t* in, size_t n, uint8_t* out, size_t size) {
    const uint8_t* const end = in + n;
    size_t at = 0;
    while (in < end) {
        const uint8_t token = *in++;
        const auto more = [&](size_t v) {
            if (v < 15) return v;
            uint8_t b = 255;
            while (b == 255 && in < end) v += b = *in++;
            return v;
        };
        const size_t length = more(token >> 4);
        if (length > size_t(end - in) || length > size - at) return false;
        std::memcpy(out + at, in, length);
        in += length;
        at += length;
        if (in == end) return at == size;
        if (end - in < 2) return false;
        const size_t back = in[0] | in[1] << 8;
        in += 2;
        const size_t repeat = more(token & 15) + 4;
        if (!back || back > at || repeat > size - at) return false;
        if (back >= 16 && size - at >= repeat + 16) {
            for (size_t i = 0; i < repeat; i += 16) std::memcpy(out + at + i, out + at + i - back, 16);
        } else {
            for (size_t i = 0; i < repeat; i++) out[at + i] = out[at + i - back];
        }
        at += repeat;
    }
    return false;
}

struct File {
    FILE* f;
    File(const std::string& path, const char* mode) : f(std::fopen(path.c_str(), mode)) {
        if (f) std::setvbuf(f, nullptr, _IONBF, 0);
    }
    ~File() { close(); }
    bool close() {
        const bool ok = f && std::fclose(f) == 0;
        f = nullptr;
        return ok;
    }
};

class Packer {
public:
    explicit Packer(FILE* f) : f_(f), in_(kBlock), out_(sizeof(BlockHeader) + kBlock) {}
    void bytes(const void* data, size_t n) {
        const auto* p = static_cast<const uint8_t*>(data);
        while (n && ok_) {
            const size_t part = std::min(n, size_t(kBlock) - used_);
            std::memcpy(&in_[used_], p, part);
            used_ += part;
            p += part;
            n -= part;
            if (used_ == kBlock) flush();
        }
    }
    template <class T>
    void value(const T& v) { bytes(&v, sizeof v); }
    bool finish() {
        if (used_) flush();
        flush();  // an empty block is the end
        return ok_;
    }

private:
    void flush() {
        uint8_t* const body = &out_[sizeof(BlockHeader)];
        BlockHeader h{uint32_t(used_), 0, checksum(in_.data(), used_)};
        if (used_) h.packed = uint32_t(pack(in_.data(), used_, body, used_ - used_ / 32, table_));
        if (!h.packed && used_) {
            std::memcpy(body, in_.data(), used_);
            h.packed = uint32_t(used_);
        }
        std::memcpy(out_.data(), &h, sizeof h);
        const size_t total = sizeof h + h.packed;
        ok_ = ok_ && std::fwrite(out_.data(), 1, total, f_) == total;
        used_ = 0;
    }
    FILE* f_;
    std::vector<uint8_t> in_, out_;
    std::vector<uint32_t> table_;
    size_t used_ = 0;
    bool ok_ = true;
};

class Unpacker {
public:
    explicit Unpacker(FILE* f) : f_(f), out_(kBlock), in_(kBlock) {}
    bool bytes(void* data, size_t n) {
        auto* p = static_cast<uint8_t*>(data);
        while (n) {
            if (at_ == size_ && !next()) return false;
            const size_t part = std::min(n, size_ - at_);
            std::memcpy(p, &out_[at_], part);
            at_ += part;
            p += part;
            n -= part;
        }
        return true;
    }
    template <class T>
    bool value(T& v) { return bytes(&v, sizeof v); }

private:
    bool next() {
        BlockHeader h{};
        at_ = size_ = 0;
        if (std::fread(&h, 1, sizeof h, f_) != sizeof h || !h.size || h.size > kBlock || h.packed > h.size) return false;
        if (h.packed == h.size) {
            if (std::fread(out_.data(), 1, h.size, f_) != h.size) return false;
        } else if (std::fread(in_.data(), 1, h.packed, f_) != h.packed || !unpack(in_.data(), h.packed, out_.data(), h.size)) {
            return false;
        }
        if (checksum(out_.data(), h.size) != h.check) return false;
        size_ = h.size;
        return true;
    }
    FILE* f_;
    std::vector<uint8_t> out_, in_;
    size_t at_ = 0, size_ = 0;
};

bool write_state(const std::string& path, const SavedState& state, int64_t time) {
    File file(path, "wb");
    if (!file.f) return false;
    Header header;
    header.time = time;
    if (std::fwrite(&header, 1, sizeof header, file.f) != sizeof header) return false;
    Packer out(file.f);
    out.value(uint32_t(state.shot->copies.size()));
    for (const StateShot::Copy& c : state.shot->copies) {
        const bool filled = !c.picture.rgba.empty();
        const uint32_t w = filled ? c.picture.w : 0, h = filled ? c.picture.h : 0;
        out.value(c.id);
        for (const float v : {c.guestX, c.guestY, c.guestW, c.guestH}) out.value(v);
        out.value(w);
        out.value(h);
        out.bytes(c.picture.rgba.data(), c.picture.rgba.size());
    }
    out.value(uint64_t(state.guest.size()));
    out.bytes(state.guest.data(), state.guest.size());
    const bool ok = out.finish();
    return file.close() && ok;
}

bool write_preview(const std::string& path, const StatePicture& screen) {
    if (screen.rgba.empty()) return false;
    std::vector<uint8_t> small(size_t(kPreviewW) * kPreviewH * 4);
    state_scale(screen, kPreviewW, kPreviewH, small.data());
    const std::vector<uint8_t> jpeg = jpeg_encode(small.data(), kPreviewW, kPreviewH, 88);
    File file(path, "wb");
    const bool ok = file.f && std::fwrite(jpeg.data(), 1, jpeg.size(), file.f) == jpeg.size();
    return file.close() && ok;
}

}  // namespace

void state_scale(const StatePicture& from, uint32_t w, uint32_t h, uint8_t* rgba) {
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t y0 = y * from.h / h, y1 = std::max(y0 + 1, (y + 1) * from.h / h);
        for (uint32_t x = 0; x < w; x++, rgba += 4) {
            const uint32_t x0 = x * from.w / w, x1 = std::max(x0 + 1, (x + 1) * from.w / w);
            uint32_t sum[3] = {};
            for (uint32_t v = y0; v < y1; v++) {
                const uint8_t* p = &from.rgba[(size_t(v) * from.w + x0) * 4];
                for (uint32_t u = x0; u < x1; u++, p += 4)
                    for (int k = 0; k < 3; k++) sum[k] += p[k];
            }
            const uint32_t n = (x1 - x0) * (y1 - y0);
            for (int k = 0; k < 3; k++) rgba[k] = uint8_t((sum[k] + n / 2) / n);
            rgba[3] = 255;
        }
    }
}

bool state_write(const std::string& path, const SavedState& state, int64_t time) {
    const std::string fresh = path + ".tmp", file = path + ".state", picture = path + ".jpg";
    if (!write_state(fresh, state, time)) {
        std::remove(fresh.c_str());
        return false;
    }
    std::remove(picture.c_str());
    std::remove(file.c_str());  // the SD card's file system does not replace files
    if (std::rename(fresh.c_str(), file.c_str()) != 0) return false;
    if (!write_preview(picture, state.shot->screen)) log_printf("state: no preview for %s\n", file.c_str());
    return true;
}

bool state_peek(const std::string& path, int64_t& time) {
    File file(path + ".state", "rb");
    Header header;
    if (!file.f || std::fread(&header, 1, sizeof header, file.f) != sizeof header || !header.good()) return false;
    time = header.time;
    return true;
}

std::shared_ptr<SavedState> state_read(const std::string& path) {
    File file(path + ".state", "rb");
    Header header;
    if (!file.f || std::fread(&header, 1, sizeof header, file.f) != sizeof header || !header.good() ||
        header.version != kVersion)
        return nullptr;
    Unpacker in(file.f);
    auto state = std::make_shared<SavedState>();
    state->shot = std::make_shared<StateShot>();
    uint32_t copies = 0;
    if (!in.value(copies) || copies > 64) return nullptr;
    for (uint32_t i = 0; i < copies; i++) {
        StateShot::Copy c;
        if (!in.value(c.id)) return nullptr;
        for (float* v : {&c.guestX, &c.guestY, &c.guestW, &c.guestH})
            if (!in.value(*v)) return nullptr;
        if (!in.value(c.picture.w) || !in.value(c.picture.h) || c.picture.w > 4096 || c.picture.h > 4096) return nullptr;
        c.picture.rgba.resize(size_t(c.picture.w) * c.picture.h * 4);
        if (!in.bytes(c.picture.rgba.data(), c.picture.rgba.size())) return nullptr;
        state->shot->copies.push_back(std::move(c));
    }
    uint64_t size = 0;
    if (!in.value(size) || size > (64u << 20)) return nullptr;
    state->guest.resize(size);
    return in.bytes(state->guest.data(), size) ? state : nullptr;
}

bool state_preview(const std::string& path, StatePicture& out) {
    File file(path + ".jpg", "rb");
    if (!file.f) return false;
    std::vector<uint8_t> data(1u << 20);
    data.resize(std::fread(data.data(), 1, data.size(), file.f));
    return jpeg_decode(data.data(), data.size(), out.rgba, out.w, out.h);
}

bool state_remove(const std::string& path) {
    std::remove((path + ".jpg").c_str());
    return std::remove((path + ".state").c_str()) == 0;
}

}  // namespace fepor::rt
