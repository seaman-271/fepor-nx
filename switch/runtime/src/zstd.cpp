// SPDX-License-Identifier: GPL-2.0-or-later
// Zstandard decompression, written from RFC 8878. One frame, no dictionary; the output
// buffer holds the whole frame, so it is also the window. Checksums are skipped.
#include "fepor/zstd.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>

static_assert(std::endian::native == std::endian::little);

namespace fepor::rt {
namespace {

constexpr size_t kBlockMax = 128u << 10;
constexpr int kHuffmanLog = 11;

uint64_t load64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
uint32_t little(const uint8_t* p, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}
int high_bit(uint32_t v) { return 31 - std::countl_zero(v); }

// Read from the end towards the start. Below the start there are zeros.
struct Backwards {
    const uint8_t* p = nullptr;
    int64_t left = 0;  // bits not read yet; negative: read too many

    bool open(const uint8_t* data, size_t n) {
        if (n == 0 || data[n - 1] == 0) return false;
        p = data;
        left = (int64_t)n * 8 - 8 + high_bit(data[n - 1]);
        return true;
    }
    uint32_t read(int n) {
        left -= n;
        const uint64_t mask = (1ull << n) - 1;
        if (__builtin_expect(left >= 0, 1)) return (uint32_t)(load64(p + (left >> 3)) >> (left & 7) & mask);
        return left <= -64 ? 0 : (uint32_t)(load64(p) << -left & mask);
    }
};

struct State {
    uint16_t next;
    uint8_t symbol, bits;
};
template <int Log>
struct Fse {
    State at[1 << Log];
    int log = -1;  // -1: none yet
};

template <int Log>
bool build(Fse<Log>& t, const int16_t* share, int symbols, int log) {
    const int size = 1 << log;
    uint16_t seen[256];
    int high = size;
    for (int s = 0; s < symbols; s++)
        if (share[s] == -1) {
            if (high == 0) return false;
            t.at[--high].symbol = (uint8_t)s;
            seen[s] = 1;
        }
    const int step = (size >> 1) + (size >> 3) + 3;
    int at = 0;
    for (int s = 0; s < symbols; s++) {
        if (share[s] <= 0) continue;
        seen[s] = (uint16_t)share[s];
        for (int i = 0; i < share[s]; i++) {
            t.at[at].symbol = (uint8_t)s;
            do at = (at + step) & (size - 1);
            while (at >= high);
        }
    }
    if (at != 0) return false;
    for (int i = 0; i < size; i++) {
        const uint32_t x = seen[t.at[i].symbol]++;
        t.at[i].bits = (uint8_t)(log - high_bit(x));
        t.at[i].next = (uint16_t)((x << t.at[i].bits) - size);
    }
    t.log = log;
    return true;
}

// The description of a table: how often each symbol occurs. Returns its length, 0: damaged.
template <int Log>
size_t read_table(Fse<Log>& t, const uint8_t* in, size_t size, int most, int maxLog) {
    size_t bit = 0;
    const auto read = [&](int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++, bit++)
            if (bit / 8 < size) v |= (uint32_t)(in[bit / 8] >> (bit % 8) & 1) << i;
        return (int)v;
    };
    const int log = read(4) + 5;
    if (log > maxLog) return 0;
    int16_t share[256];
    int symbols = 0;
    for (int left = 1 << log; left > 0;) {
        if (symbols >= most) return 0;
        const int bits = high_bit((uint32_t)left + 1) + 1;
        int v = read(bits);
        const int low = (1 << (bits - 1)) - 1, extra = (1 << bits) - 2 - left;
        if ((v & low) < extra) {
            bit--;
            v &= low;
        } else if (v > low) {
            v -= extra;
        }
        const int n = v - 1;  // -1: less than one
        left -= n < 0 ? 1 : n;
        if (left < 0) return 0;
        share[symbols++] = (int16_t)n;
        if (n == 0) {
            for (int more = 3; more == 3;) {
                more = read(2);
                if (symbols + more > most) return 0;
                for (int i = 0; i < more; i++) share[symbols++] = 0;
            }
        }
    }
    const size_t used = (bit + 7) / 8;
    return used <= size && build(t, share, symbols, log) ? used : 0;
}

constexpr uint32_t kLiteralBase[36] = {0,  1,  2,  3,  4,  5,  6,  7,   8,   9,   10,   11,   12,   13,   14,    15,    16,   18,
                                       20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
constexpr uint8_t kLiteralBits[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  1,  1,
                                      1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr uint32_t kMatchBase[53] = {3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,  17,  18,  19,   20,
                                     21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34,  35,  37,  39,   41,
                                     43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
constexpr uint8_t kMatchBits[53] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0,  0,  0,  0, 0,
                                    0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr int16_t kLiteralShare[36] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1,  2,  2,
                                       2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
constexpr int16_t kMatchShare[53] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,
                                     1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
constexpr int16_t kOffsetShare[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};

struct Letter {
    uint8_t symbol, bits;
};

struct Unpacker {
    uint8_t *begin, *out, *end;
    Letter letters[1 << kHuffmanLog];
    int lettersLog = 0;  // 0: none yet
    Fse<9> literal, match;
    Fse<8> offset;
    uint32_t last[3] = {1, 4, 8};
    uint8_t literals[kBlockMax + 32];

    bool copy_in(const uint8_t* p, size_t n) {
        if (n > size_t(end - out)) return false;
        std::memcpy(out, p, n);
        out += n;
        return true;
    }

    // How many bits each byte has. Returns the length of the description, 0: damaged.
    size_t read_letters(const uint8_t* in, size_t size) {
        if (size < 1) return 0;
        uint8_t weight[256] = {};
        int n = 0;
        size_t used = 1;
        if (in[0] >= 128) {
            n = in[0] - 127;
            used += size_t(n + 1) / 2;
            if (used > size) return 0;
            for (int i = 0; i < n; i++) weight[i] = i & 1 ? in[1 + i / 2] & 15 : in[1 + i / 2] >> 4;
        } else {
            used += in[0];
            if (used > size) return 0;
            Fse<6> t;
            const size_t table = read_table(t, in + 1, in[0], 256, 6);
            Backwards b;
            if (!table || !b.open(in + 1 + table, in[0] - table)) return 0;
            uint32_t a[2] = {b.read(t.log), 0};
            a[1] = b.read(t.log);
            for (int k = 0;; k ^= 1) {
                if (n >= 254) return 0;
                const State s = t.at[a[k]];
                weight[n++] = s.symbol;
                a[k] = s.next + b.read(s.bits);
                if (b.left < 0) {
                    weight[n++] = t.at[a[k ^ 1]].symbol;
                    break;
                }
            }
        }
        uint32_t sum = 0;
        for (int i = 0; i < n; i++) {
            if (weight[i] > kHuffmanLog) return 0;
            if (weight[i]) sum += 1u << (weight[i] - 1);
        }
        if (sum == 0) return 0;
        const int log = high_bit(sum) + 1;
        const uint32_t rest = (1u << log) - sum;
        if (log > kHuffmanLog || !std::has_single_bit(rest)) return 0;
        weight[n++] = (uint8_t)(high_bit(rest) + 1);
        uint32_t at = 0;
        for (int w = 1; w <= log; w++)
            for (int s = 0; s < n; s++) {
                if (weight[s] != w) continue;
                std::fill_n(letters + at, 1u << (w - 1), Letter{(uint8_t)s, (uint8_t)(log + 1 - w)});
                at += 1u << (w - 1);
            }
        lettersLog = log;
        return at == 1u << log ? used : 0;
    }

    bool read_stream(const uint8_t* in, size_t size, uint8_t* to, size_t n) const {
        Backwards b;
        if (!b.open(in, size)) return false;
        uint8_t* const stop = to + n;
        const int log = lettersLog;
        const uint32_t mask = (1u << log) - 1;
        while (stop - to >= 4 && b.left >= 64) {
            const int64_t at = (b.left - 56) >> 3;
            const uint64_t v = load64(b.p + at);
            int left = (int)(b.left - at * 8);  // 56 to 63, and four letters take up to 44
            for (int i = 0; i < 4; i++) {
                const Letter l = letters[v >> (left - log) & mask];
                left -= l.bits;
                *to++ = l.symbol;
            }
            b.left = at * 8 + left;
        }
        while (to < stop) {
            const Letter l = letters[b.read(log)];
            b.left += log - l.bits;
            *to++ = l.symbol;
        }
        return b.left == 0;
    }

    // Returns the section's length, 0: damaged. The bytes are at `from`.
    size_t read_literals(const uint8_t* in, size_t size, const uint8_t*& from, size_t& count) {
        if (size < 1) return 0;
        const int kind = in[0] & 3, form = in[0] >> 2 & 3;
        if (kind < 2) {  // as they are, or one repeated
            const size_t head = form == 1 ? 2 : form == 3 ? 3 : 1;
            if (size < head) return 0;
            count = little(in, (int)head) >> (head == 1 ? 3 : 4);
            const size_t stored = kind == 0 ? count : 1;
            if (count > kBlockMax || size - head < stored) return 0;
            from = in + head;
            if (kind == 1) {
                std::memset(literals, in[head], count);
                from = literals;
            }
            return head + stored;
        }
        const size_t head = form < 2 ? 3 : (size_t)form + 2;
        const int bits = form < 2 ? 10 : form == 2 ? 14 : 18;
        if (size < head) return 0;
        const uint64_t v = (uint64_t)little(in, (int)std::min<size_t>(head, 4)) | (head == 5 ? (uint64_t)in[4] << 32 : 0);
        count = v >> 4 & ((1u << bits) - 1);
        const size_t stored = v >> (4 + bits) & ((1u << bits) - 1);
        if (count > kBlockMax || size - head < stored) return 0;
        const uint8_t* p = in + head;
        size_t left = stored;
        if (kind == 2) {
            const size_t n = read_letters(p, left);
            if (!n) return 0;
            p += n;
            left -= n;
        } else if (!lettersLog) {
            return 0;
        }
        from = literals;
        if (form == 0) return read_stream(p, left, literals, count) ? head + stored : 0;
        if (left < 6) return 0;
        const size_t part = (count + 3) / 4;
        size_t sizes[4] = {little(p, 2), little(p + 2, 2), little(p + 4, 2), 0};
        p += 6;
        left -= 6;
        if (sizes[0] + sizes[1] + sizes[2] > left || part * 3 > count) return 0;
        sizes[3] = left - sizes[0] - sizes[1] - sizes[2];
        for (int i = 0; i < 4; i++) {
            if (!read_stream(p, sizes[i], literals + part * i, i < 3 ? part : count - part * 3)) return 0;
            p += sizes[i];
        }
        return head + stored;
    }

    template <int Log>
    static bool choose(Fse<Log>& t, int mode, const uint8_t*& in, const uint8_t* stop, const int16_t* usual, int usualLog,
                       int symbols) {
        if (mode == 0) return build(t, usual, Log == 8 ? 29 : symbols, usualLog);
        if (mode == 1) {
            if (in == stop || *in >= symbols) return false;
            t.at[0] = {0, *in++, 0};
            t.log = 0;
            return true;
        }
        if (mode == 2) {
            const size_t n = read_table(t, in, size_t(stop - in), symbols, Log);
            in += n;
            return n != 0;
        }
        return t.log >= 0;
    }

    bool block(const uint8_t* in, size_t size) {
        const uint8_t* const stop = in + size;
        const uint8_t* from = nullptr;
        size_t count = 0;
        const size_t used = read_literals(in, size, from, count);
        if (!used || used == size) return false;
        in += used;
        size_t n = *in++;
        if (n == 0) return in == stop && copy_in(from, count);
        if (n >= 128) {
            const int more = n == 255 ? 2 : 1;
            if (stop - in < more) return false;
            n = n == 255 ? little(in, 2) + 0x7F00u : ((n - 128) << 8) + in[0];
            in += more;
        }
        if (in == stop) return false;
        const int modes = *in++;
        if (modes & 3 || !choose(literal, modes >> 6, in, stop, kLiteralShare, 6, 36) ||
            !choose(offset, modes >> 4 & 3, in, stop, kOffsetShare, 5, 32) ||
            !choose(match, modes >> 2 & 3, in, stop, kMatchShare, 6, 53))
            return false;
        Backwards b;
        if (!b.open(in, size_t(stop - in))) return false;
        uint32_t ls = b.read(literal.log), os = b.read(offset.log), ms = b.read(match.log);
        while (n--) {
            const State l = literal.at[ls], o = offset.at[os], m = match.at[ms];
            const uint32_t value = (1u << o.symbol) + b.read(o.symbol);
            const size_t length = kMatchBase[m.symbol] + b.read(kMatchBits[m.symbol]);
            const size_t plain = kLiteralBase[l.symbol] + b.read(kLiteralBits[l.symbol]);
            uint32_t back;
            if (value > 3) {
                back = value - 3;
                last[2] = last[1];
                last[1] = last[0];
                last[0] = back;
            } else {
                const uint32_t which = value - 1 + (plain == 0);
                back = which == 3 ? last[0] - 1 : last[which];
                if (which > 1) last[2] = last[1];
                if (which > 0) last[1] = last[0];
                last[0] = back;
            }
            if (n) {
                ls = l.next + b.read(l.bits);
                ms = m.next + b.read(m.bits);
                os = o.next + b.read(o.bits);
            }
            if (b.left < 0 || plain > count || !copy_in(from, plain)) return false;
            from += plain;
            count -= plain;
            if (back == 0 || back > size_t(out - begin) || length > size_t(end - out)) return false;
            const uint8_t* p = out - back;
            if (back >= length) {
                std::memcpy(out, p, length);
                out += length;
            } else {
                for (size_t i = 0; i < length; i++) *out++ = *p++;
            }
        }
        return b.left == 0 && copy_in(from, count);
    }
};
}  // namespace

size_t zstd_unpack(const uint8_t* in, size_t size, uint8_t* out, size_t room) {
    const uint8_t* const stop = in + size;
    if (size < 6 || little(in, 4) != 0xFD2FB528u) return kZstdError;
    const int head = in[4];
    const bool single = head & 0x20;
    if (head & 3) return kZstdError;  // needs a dictionary
    const int sizeBytes = head >> 6 ? 1 << (head >> 6) : single;
    const int skip = 5 + !single + sizeBytes;
    if (stop - in < skip) return kZstdError;
    in += skip;
    const auto u = std::make_unique<Unpacker>();
    u->begin = u->out = out;
    u->end = out + room;
    for (bool last = false; !last;) {
        if (stop - in < 3) return kZstdError;
        const uint32_t b = little(in, 3);
        in += 3;
        last = b & 1;
        const uint32_t n = b >> 3, kind = b >> 1 & 3;
        const size_t stored = kind == 1 ? 1 : n;
        if (kind == 3 || size_t(stop - in) < stored) return kZstdError;
        bool ok = false;
        if (kind == 0) {
            ok = u->copy_in(in, n);
        } else if (kind == 1) {
            ok = n <= size_t(u->end - u->out);
            if (ok) std::memset(u->out, *in, n), u->out += n;
        } else {
            ok = n <= kBlockMax && u->block(in, n);
        }
        if (!ok) return kZstdError;
        in += stored;
    }
    return size_t(u->out - out);
}

}  // namespace fepor::rt
