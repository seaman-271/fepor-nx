// SPDX-License-Identifier: GPL-2.0-or-later
// GX sink -> event queue for the Switch renderer. The draw/copy/clear rules
// mirror the software renderer (switch/runtime/src/render.cpp): EFB-to-texture
// copies are looked up by destination address and RAM fingerprint, textures are
// decoded once into snapshots keyed by content, and the vertex list is copied
// as decoded by gx.cpp.
#include "frame_queue.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fepor/port_hooks.h"
#include "fepor/state_io.h"
#include "fepor/tex.h"

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define FEPOR_CRC_HASH 1
#elif defined(__x86_64__) && defined(__SSE4_2__)
#include <nmmintrin.h>
#define FEPOR_CRC_HASH 1
#else
#define FEPOR_CRC_HASH 0
#endif

namespace fepor::rt {

namespace {

// The see-through pixels of the game's pictures are often bright pink, and those
// of its windows bright green (AADD77). Bilinear sampling mixes these hidden
// colours in before blending, which drew thin lines along the edges. Borrow RGB from a visible
// neighbour, preserving every alpha value, including translucent pixels.
static void clean_hidden_colours(uint8_t* p, unsigned w, unsigned h) {
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            uint8_t* a = p + 4 * (y * w + x);
            if (a[3]) continue;
            const bool pink = a[0] >= 112 && a[2] >= 90 && a[0] >= a[1] + 45 && a[2] >= a[1] + 35;
            const bool green = a[0] == 0xAA && a[1] == 0xDD && a[2] == 0x77;
            if (!pink && !green) continue;
            const uint8_t* best = nullptr;
            for (unsigned j = y ? y - 1 : 0; j < h && j <= y + 1; ++j)
                for (unsigned i = x ? x - 1 : 0; i < w && i <= x + 1; ++i) {
                    const uint8_t* b = p + 4 * (j * w + i);
                    if (b[3] && (!best || b[3] > best[3])) best = b;
                }
            if (best) std::memcpy(a, best, 3);
        }
}

// The class-name panel of the level-up screen is one 152 x 56 picture drawn
// twice, mirrored, so that both last solid columns (147) meet. Scaled up, the
// pixel on that joint mixed in the transparent column 148 from both sides and
// showed the background as a line. Repeat the last solid column once, where the
// halves overlap, and give the transparent rest its colour.
static void close_panel_joint(uint8_t* p) {
    constexpr unsigned w = 152, h = 56, last = 147;
    bool solid = false;
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = last + 1; x < w; ++x)
            if (p[4 * (y * w + x) + 3]) return;
        solid |= p[4 * (y * w + last) + 3] == 255;
    }
    if (!solid) return;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = last + 1; x < w; ++x) {
            uint8_t* q = p + 4 * (y * w + x);
            std::memcpy(q, p + 4 * (y * w + last), 4);
            if (x > last + 1) q[3] = 0;  // colour only: the black of these pixels darkened the joint
        }
}

std::atomic<uint64_t> g_copy_fp_miss{0};
std::atomic<uint64_t> g_hash_saved{0}, g_hash_done{0}, g_hash_stale{0};  // bytes, bytes, textures
constexpr size_t kRamLimit = kRamSize + kRamSlack;
constexpr size_t kTexCacheLimit = 96u << 20;

#if FEPOR_CRC_HASH
#if defined(__aarch64__)
inline uint32_t crc32c_u64(uint32_t c, uint64_t w) { return __crc32cd(c, w); }
#else
inline uint32_t crc32c_u64(uint32_t c, uint64_t w) { return (uint32_t)_mm_crc32_u64(c, w); }
#endif
#endif
// Internal content hash for RAM fingerprints and the snapshot cache key: 8 bytes
// per step instead of FNV-1a's one byte (the game rewrites big textures often).
uint64_t hash_bytes(const uint8_t* d, size_t n) {
    constexpr uint64_t kP = 0x100000001b3ull;
    if (n < 32) {
        uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)n;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t w;
            std::memcpy(&w, d + i, 8);
            h ^= w;
            h *= kP;
            h ^= h >> 29;
        }
        for (; i < n; i++) h = (h ^ d[i]) * kP;
        return h;
    }
#if FEPOR_CRC_HASH
    // Four CRC32C lanes, one 8-byte crc32cx per cycle on the A57 against ~3 cycles for
    // a 64-bit multiply: textures are re-hashed every frame.
    if (n >= 64) {
        uint32_t c0 = ~0u ^ (uint32_t)(n * 0x9e3779b1u), c1 = ~0u ^ (uint32_t)(n * 0x85ebca6bu);
        uint32_t c2 = ~0u ^ (uint32_t)(n * 0xc2b2ae35u), c3 = ~0u ^ (uint32_t)(n * 0x27d4eb2fu);
        size_t i = 0;
        for (; i + 32 <= n; i += 32) {
            uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, d + i, 8);
            std::memcpy(&w1, d + i + 8, 8);
            std::memcpy(&w2, d + i + 16, 8);
            std::memcpy(&w3, d + i + 24, 8);
            c0 = crc32c_u64(c0, w0);
            c1 = crc32c_u64(c1, w1);
            c2 = crc32c_u64(c2, w2);
            c3 = crc32c_u64(c3, w3);
        }
        uint64_t h = ((uint64_t)c1 << 32 | c0) ^ (((uint64_t)c3 << 32 | c2) * 0x9e3779b97f4a7c15ull);
        for (; i + 8 <= n; i += 8) {
            uint64_t w;
            std::memcpy(&w, d + i, 8);
            h = (h ^ w) * kP;
            h ^= h >> 29;
        }
        for (; i < n; i++) h = (h ^ d[i]) * kP;
        h ^= h >> 33;  // murmur3 fmix64
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 33;
        return h;
    }
#endif
    // Four independent 64-bit lanes hide the multiply latency on the small
    // in-order core; large texture hashes run about 3x faster than one chain.
    uint64_t a = 0xcbf29ce484222325ull ^ (uint64_t)n;
    uint64_t b = 0x9e3779b97f4a7c15ull ^ (uint64_t)n;
    uint64_t c = 0xbf58476d1ce4e5b9ull ^ (uint64_t)n;
    uint64_t e = 0x94d049bb133111ebull ^ (uint64_t)n;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        std::memcpy(&w0, d + i, 8);
        std::memcpy(&w1, d + i + 8, 8);
        std::memcpy(&w2, d + i + 16, 8);
        std::memcpy(&w3, d + i + 24, 8);
        a = (a ^ w0) * kP;
        b = (b ^ w1) * kP;
        c = (c ^ w2) * kP;
        e = (e ^ w3) * kP;
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, d + i, 8);
        a = (a ^ w) * kP;
        b = (b ^ (w >> 7)) * kP;
    }
    uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ull) ^ (c * 0xbf58476d1ce4e5b9ull) ^ (e * 0x94d049bb133111ebull);
    h ^= h >> 29;
    h *= kP;
    h ^= h >> 32;
    for (; i < n; i++) h = (h ^ d[i]) * kP;
    return h;
}

// Eight places of 8 bytes, spread evenly, and the last one.
uint64_t hash_spots(const uint8_t* d, size_t n) {
    if (n < 128) return hash_bytes(d, n);
    uint64_t h = n;
    for (size_t i = 0; i <= 8; i++) {
        uint64_t w;
        std::memcpy(&w, d + (n - 8) * i / 8, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

// Small open-addressing map: the draw path looks up two of these per texture
// map per draw, where std::unordered_map's node walks and bucket pointers cost
// more than the work itself.
template <class V>
class FlatMap {
public:
    FlatMap() : slots_(1024) {}
    void clear() {
        for (auto& s : slots_) {
            s.used = 0;
            s.val = V{};
        }
        count_ = 0;
    }
    V* find(uint64_t key) {
        const size_t mask = slots_.size() - 1;
        size_t i = mix(key) & mask;
        while (slots_[i].used) {
            if (slots_[i].key == key) return &slots_[i].val;
            i = (i + 1) & mask;
        }
        return nullptr;
    }
    void emplace(uint64_t key, const V& val) {
        if ((count_ + 1) * 2 >= slots_.size()) rehash(slots_.size() * 2);
        const size_t mask = slots_.size() - 1;
        size_t i = mix(key) & mask;
        while (slots_[i].used) {
            if (slots_[i].key == key) {
                slots_[i].val = val;
                return;
            }
            i = (i + 1) & mask;
        }
        slots_[i].key = key;
        slots_[i].val = val;
        slots_[i].used = 1;
        count_ += 1;
    }

private:
    struct Slot {
        uint64_t key = 0;
        V val{};
        uint8_t used = 0;
    };
    static size_t mix(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdull;
        k ^= k >> 33;
        k *= 0xc4ceb9fe1a85ec53ull;
        k ^= k >> 33;
        return (size_t)k;
    }
    void rehash(size_t cap) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(cap, Slot{});
        count_ = 0;
        for (const auto& s : old)
            if (s.used) emplace(s.key, s.val);
    }
    std::vector<Slot> slots_;
    size_t count_ = 0;
};

struct EfbCopy {
    uint32_t addr = 0;
    uint32_t width = 0, height = 0;  // texture size the game samples with (half_scale halves these)
    uint8_t format = 0;              // GX copy format (low nibble of the GXSetTexCopyDst format)
    size_t ram_len = 0;
    uint64_t ram_fp = 0;
    int64_t id = 0;
};
struct KnownCopy : EfbCopy {  // EfbCopy itself goes into save states
    uint64_t used = 0;       // when a draw last showed it, see new_copy_id()
    uint64_t ram_spots = 0;  // fingerprint of a few places only
    uint32_t checked = 0;    // all of it was compared in this generation of the memos
};

// The game's word with its frame flags, big-endian. Bit 0: 30 frames per second.
constexpr uint32_t kFrameFlags = 0x003682A4u;

class FrameSink final : public GxSink {
public:
    explicit FrameSink(std::shared_ptr<FrameQueue> q) : q_(std::move(q)) {
        auto w = std::make_shared<TexSnap>();
        w->w = 1;
        w->h = 1;
        w->rgba.assign(4, 255);
        white_ = w;
    }

    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        if (q_->stopped()) return;
        sync_efb_epoch();
        if (cache_bytes_ > kTexCacheLimit) {
            cache_.clear();
            cache_bytes_ = 0;
            bump_snap_gen();
        }
        if (!cur_state_valid_ || d.state_serial != cur_state_serial_) {
            update_state_snapshot(d.state);
            cur_state_serial_ = d.state_serial;
            cur_state_valid_ = true;
        }
        if (tlut_serial_ != d.tlut_serial) {
            tlut_serial_ = d.tlut_serial;
            pal_hash_cache_.clear();
            invalidate_maps();
        }
        const GxRenderState& s = *cur_state_;
        const uint32_t used = s.used_tex & 0xFFu;
        Event& ev = q_->next_draw();
        ev.kind = EventKind::Draw;
        ev.map = std::move(d.map);
        ev.setup = std::move(d.setup);
        ev.prim = d.prim;
        ev.state = cur_state_;
        ev.used_tex = used;
        // snap[] is null after the move of the previous Event; clear the ids so
        // unused slots stay at the documented -1 default.
        for (int m = 0; m < 8; m++) ev.efb_tex[m] = -1;
        for (int m = 0; m < 8; m++)
            if ((used & (1u << m)) != 0) resolve_map(m, s, ram, tluts, ev);
        q_->push_draw(d.vertices);
    }

    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        (void)tluts;
        if (q_->stopped()) return;
        sync_efb_epoch();
        if (c.to_xfb) {
            Event ev;
            ev.kind = EventKind::Present;
            ev.keep_picture = state_wants_picture();
            ev.wide = wide_screen;
            ev.half_rate = (ram[kFrameFlags + 3] & 1u) != 0;
            ev.x = c.x;
            ev.y = c.y;
            ev.w = c.width;
            ev.h = c.height;
            q_->push(std::move(ev));
            g_stats.game_frames += 1;
            clear_memos();
        } else {
            const uint32_t w0 = std::min<uint32_t>(std::max<uint32_t>(c.width, 1), (uint32_t)kEfbW);
            const uint32_t h0 = std::min<uint32_t>(std::max<uint32_t>(c.height, 1), (uint32_t)kEfbH);
            const uint32_t x = std::min<uint32_t>(c.x, (uint32_t)kEfbW - 1);
            const uint32_t y = std::min<uint32_t>(c.y, (uint32_t)kEfbH - 1);
            const uint32_t w = std::min<uint32_t>(w0, (uint32_t)kEfbW - x);
            const uint32_t h = std::min<uint32_t>(h0, (uint32_t)kEfbH - y);
            Event ev;
            ev.kind = EventKind::Copy;
            efb_.erase(std::remove_if(efb_.begin(), efb_.end(), [&](const EfbCopy& e) { return e.addr == c.dest; }),
                       efb_.end());
            ev.copy_id = new_copy_id();
            ev.x = x;
            ev.y = y;
            ev.w = w;
            ev.h = h;
            ev.format = c.format;
            ev.pe_control = c.pe_control;
            KnownCopy t;
            t.used = ++copy_clock_;
            t.addr = c.dest;
            t.width = c.half_scale ? w / 2 : w;
            t.height = c.half_scale ? h / 2 : h;
            t.id = ev.copy_id;
            t.format = c.format;
            t.ram_len = copy_image_size(c.format, t.width, t.height);
            const uint32_t a = c.dest & 0x01FFFFFFu;
            if (a <= kRamLimit && t.ram_len <= kRamLimit - a) {
                t.ram_fp = content_hash(ram, a, (uint32_t)t.ram_len);
                t.ram_spots = hash_spots(ram + a, t.ram_len);
            }
            efb_.push_back(t);
            efb_rebuild();
            const uint32_t dest = c.dest & 0x01FFFFFFu;
            for (int m = 0; m < 8; m++) {
                if (map_res_[m].valid && (map_res_[m].addr & 0x01FFFFFFu) == dest) invalidate_map(m);
            }
            q_->push(std::move(ev));
        }
        if (c.clear) {
            Event ev;
            ev.kind = EventKind::Clear;
            if (c.color_update || c.alpha_update) {
                ev.clear_color = true;
                std::memcpy(ev.rgba, c.clear_color, 4);
            }
            if (c.z_update) {
                ev.clear_depth = true;
                ev.z = c.clear_z;
            }
            if (ev.clear_color || ev.clear_depth) {
                if (ev.clear_color) {
                    static int cc = 0;
                    if (cc < 6) {
                        cc++;
                        log_printf("clear: rgba %u %u %u %u depth %d z %u\n", ev.rgba[0], ev.rgba[1], ev.rgba[2],
                                   ev.rgba[3], (int)ev.clear_depth, ev.z);
                    }
                }
                q_->push(std::move(ev));
            }
        }
    }

    // A copy counts while the game has not written over its place in memory. The
    // pictures travel in the shot; memory only holds what was there before the copy.
    void state(StateIo& io, const std::shared_ptr<StateShot>& shot) override {
        const uint8_t* ram = machine().ram_ptr();
        const auto valid = [&](const EfbCopy& t) {
            const uint32_t a = t.addr & 0x01FFFFFFu;
            return a <= kRamLimit && t.ram_len <= kRamLimit - a &&
                   hash_bytes(ram + a, t.ram_len) == t.ram_fp;
        };
        sync_efb_epoch();
        std::vector<EfbCopy> kept;
        if (io.saving())
            for (const EfbCopy& t : efb_)
                if (valid(t)) kept.push_back(t);
        io.list(kept, 64);
        if (!io.saving()) {
            // Everything remembered here was about the other memory.
            hash_memo_.clear();
            cur_state_valid_ = false;
            tlut_serial_ = 0xFFFFFFFFu;
            pal_hash_cache_.clear();
            clear_memos();
            efb_.clear();
            for (EfbCopy& t : kept) {
                const uint32_t a = t.addr & 0x01FFFFFFu;
                const int64_t old = t.id;
                t.id = next_copy_id_++;
                // The hash depends on the processor's instructions, so work it out again.
                if (a > kRamLimit || t.ram_len > kRamLimit - a) continue;
                t.ram_fp = hash_bytes(ram + a, t.ram_len);
                KnownCopy known{t};
                known.ram_spots = hash_spots(ram + a, t.ram_len);
                if (shot)
                    for (auto& c : shot->copies)
                        if (c.id == old && !c.picture.rgba.empty()) {
                            c.id = t.id;
                            efb_.push_back(known);
                            break;
                        }
            }
            efb_rebuild();
        } else if (shot) {
            for (const EfbCopy& t : kept) {
                shot->copies.emplace_back();
                shot->copies.back().id = t.id;
            }
        }
        if (!shot || q_->stopped()) return;
        Event ev;
        ev.kind = io.saving() ? EventKind::SaveShot : EventKind::LoadShot;
        ev.shot = shot;
        q_->push(std::move(ev));
    }

    void on_idle() override { q_->flush(); }
    void on_finish() override { clear_memos(); }  // reference clears it on SET_DRAW_DONE too

private:
    // Direct-mapped cache of resolved texture snapshots for the current frame.
    // It has the same "texture bytes do not change within a frame" assumption as
    // the vertex list; clear_memos() ends it.
    struct SnapCacheEntry {
        uint32_t addr = 0, width = 0, height = 0, format = 0, tlut_offset = 0;
        uint64_t pal_hash = 0;
        uint32_t gen = 0;
        bool indexed = false;
        std::shared_ptr<const TexSnap> snap;
        bool valid = false;
    };
    static constexpr uint32_t kSnapCacheSize = 1024;
    SnapCacheEntry snap_cache_[kSnapCacheSize];
    uint32_t snap_gen_ = 1;
    uint32_t seen_efb_epoch_ = 0;
    int fp_miss_logs_ = 0;
    static constexpr int64_t kKeptCopies = 32;  // the renderer has this many images for them (kCopySlots)

    // Bumping the generation invalidates every snap-cache entry in O(1).
    void bump_snap_gen() {
        if (++snap_gen_ == 0) {
            for (auto& e : snap_cache_) e.valid = false;
            snap_gen_ = 1;
        }
    }
    // The renderer keeps a copy in image number id % kKeptCopies. The game can show a copy for
    // minutes (the map on the Conditions screen is drawn once) while others are made every
    // frame. So take the next image whose copy is gone, or the one not shown for longest.
    int64_t new_copy_id() {
        bool taken[kKeptCopies] = {};
        for (const KnownCopy& t : efb_) taken[t.id % kKeptCopies] = true;
        int64_t id = next_copy_id_;
        while (id < next_copy_id_ + kKeptCopies && taken[id % kKeptCopies]) ++id;
        if (id == next_copy_id_ + kKeptCopies) {
            const auto oldest = std::min_element(efb_.begin(), efb_.end(), [](const KnownCopy& a, const KnownCopy& b) {
                return a.used < b.used;
            });
            id = next_copy_id_;
            while (id % kKeptCopies != oldest->id % kKeptCopies) ++id;
            const uint32_t addr = oldest->addr & 0x01FFFFFFu;
            efb_.erase(oldest);
            for (int m = 0; m < 8; m++)
                if (map_res_[m].valid && (map_res_[m].addr & 0x01FFFFFFu) == addr) invalidate_map(m);
        }
        next_copy_id_ = id + 1;
        return id;
    }
    void sync_efb_epoch() {
        const uint32_t e = q_->efb_epoch();
        if (e == seen_efb_epoch_) return;
        seen_efb_epoch_ = e;
        efb_.clear();
        efb_rebuild();
        invalidate_maps();
    }
    void clear_memos() {
        bump_snap_gen();
        invalidate_maps();
    }
    void invalidate_map(int m) {
        map_res_[m].valid = false;
        map_res_[m].snap.reset();
    }
    void invalidate_maps() {
        for (auto& r : map_res_) {
            r.valid = false;
            r.snap.reset();
        }
    }

    // Per-map resolved texture cache: survives TEV/BP state changes, so a
    // texture is looked up again only when its descriptor or TLUT changes.
    // EFB copies are still checked against the RAM fingerprint on every draw.
    struct MapRes {
        bool valid = false;
        uint32_t addr = 0, width = 0, height = 0, tlut_offset = 0;
        uint8_t format = 0, tlut_format = 0;
        int32_t efb = -1;
        std::shared_ptr<const TexSnap> snap;
    };
    MapRes map_res_[8];

    // Reuse state snapshot storage when no queued event still references it.
    // The pool is as large as the event ring: when the renderer is behind, a
    // deep queue can hold one distinct state per draw, and a small pool forced
    // a heap allocation and 700-byte copy for almost every draw. Reuse the
    // next slot in order; only scan a bounded window if that slot is still in
    // a batch the renderer has taken but not recycled yet.
    // Larger than the queue (4096) plus the renderer's batch (128), or slots are
    // missed and snapshots fall back to a heap allocation per draw.
    static constexpr size_t kStatePool = 4608;
    void update_state_snapshot(const GxRenderState& st) {
        cur_state_.reset();
        // Stay in the first slots while the queue is short (see free_packet in gx.cpp).
        if (state_pool_next_ >= 256 && state_pool_[0].use_count() == 1 && state_pool_[128].use_count() == 1)
            state_pool_next_ = 0;
        for (size_t tries = 0; tries < 128; tries++) {
            const size_t k = state_pool_next_;
            state_pool_next_ = (state_pool_next_ + 1) % kStatePool;
            if (k >= state_pool_.size()) {
                auto sp = std::make_shared<GxRenderState>(st);
                state_pool_.push_back(sp);
                cur_state_ = std::move(sp);
                return;
            }
            auto& sp = state_pool_[k];
            if (sp.use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
                *sp = st;
                cur_state_ = sp;
                return;
            }
        }
        if (state_pool_.size() < kStatePool) {
            // Pool is not at its limit yet: grow it instead of allocating a
            // throwaway snapshot that can never be reused.
            auto sp = std::make_shared<GxRenderState>(st);
            state_pool_.push_back(sp);
            cur_state_ = std::move(sp);
            return;
        }
        cur_state_ = std::make_shared<GxRenderState>(st);
    }

    // hash_bytes() of guest memory, remembered until the game says it wrote there
    // (memory_written). A few places are looked at every time and everything now and then,
    // in case something writes without saying so: "memory-v1" in the log counts those.
    uint64_t content_hash(const uint8_t* ram, uint32_t a, uint32_t size) {
        const uint64_t stamp = memory_stamp(a, size);
        const uint64_t spots = hash_spots(ram + a, size);
        const uint64_t key = ((uint64_t)a << 32) | size;
        Content* c = hash_memo_.find(key);
        const bool same = c && c->stamp == stamp && c->spots == spots;
        if (same && !check_all_ && (int32_t)(snap_gen_ - c->due) < 0) {
            g_hash_saved.fetch_add(size, std::memory_order_relaxed);
            return c->hash;
        }
        const uint64_t hash = hash_bytes(ram + a, size);
        g_hash_done.fetch_add(size, std::memory_order_relaxed);
        if (c && c->stamp == stamp && c->hash != hash) {
            const uint64_t n = g_hash_stale.fetch_add(1, std::memory_order_relaxed);
            if (n < 8) log_printf("memory-v1: %08x + %#x changed without a word\n", a, size);
        }
        // Spread the complete looks over the frames.
        const uint32_t due = snap_gen_ + 32 + (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 59);
        if (c) {
            *c = {hash, stamp, spots, due};
        } else {
            if (++contents_ > 8192) hash_memo_.clear(), contents_ = 1;
            hash_memo_.emplace(key, {hash, stamp, spots, due});
        }
        return hash;
    }

    // Whether the memory of an EFB copy still holds what it held at the copy. Hundreds of
    // draws sample the same copy (the shadows on the ground), so all of it is compared once
    // per frame, like textures, and the later draws look at a few places.
    bool copy_intact(KnownCopy& t, uint32_t a, const uint8_t* ram) {
        if (a > kRamLimit || t.ram_len > kRamLimit - a) return t.ram_fp == 0;
        if (t.checked == snap_gen_) return hash_spots(ram + a, t.ram_len) == t.ram_spots;
        if (content_hash(ram, a, (uint32_t)t.ram_len) != t.ram_fp) return false;
        t.checked = snap_gen_;
        return true;
    }

    // Count a dropped EFB copy and log the first few (address, format, sampled
    // size and hashed length) so a hardware log shows which copy failed.
    void note_copy_fp_miss(const EfbCopy& t) {
        g_copy_fp_miss.fetch_add(1, std::memory_order_relaxed);
        if (fp_miss_logs_ < 4) {
            fp_miss_logs_ += 1;
            log_printf("render: copy fp miss: addr %08x fmt %u %ux%u len %u\n", t.addr & 0x01FFFFFFu,
                       (unsigned)t.format, (unsigned)t.width, (unsigned)t.height, (unsigned)t.ram_len);
        }
    }

    void resolve_map(int m, const GxRenderState& s, const uint8_t* ram, const GxTluts& tluts, Event& ev) {
        const GxTextureDesc& td = s.textures[m];
        MapRes& mr = map_res_[m];
        const bool same = mr.valid && mr.addr == td.addr && mr.width == td.width && mr.height == td.height &&
                          mr.format == td.format && mr.tlut_offset == td.tlut_offset &&
                          mr.tlut_format == td.tlut_format;
        if (same && mr.efb >= 0) {
            const uint32_t a = td.addr & 0x01FFFFFFu;
            const int ei = efb_find(td.addr);
            if (ei >= 0) {
                KnownCopy& t = efb_[(size_t)ei];
                if (t.id == mr.efb && t.width == td.width && t.height == td.height) {
                    if (copy_intact(t, a, ram)) {
                        ev.efb_tex[m] = mr.efb;
                        t.used = ++copy_clock_;
                        ev.snap[m].reset();
                        return;
                    }
                    note_copy_fp_miss(t);
                    efb_.erase(efb_.begin() + ei);
                    efb_rebuild();
                }
            }
            invalidate_map(m);
        } else if (same) {
            ev.efb_tex[m] = -1;
            ev.snap[m] = mr.snap;
            return;
        }
        ev.snap[m].reset();
        ev.efb_tex[m] = -1;
        auto store = [&](int32_t efb_id, const std::shared_ptr<const TexSnap>& sn) {
            mr.valid = true;
            mr.addr = td.addr;
            mr.width = td.width;
            mr.height = td.height;
            mr.format = td.format;
            mr.tlut_offset = td.tlut_offset;
            mr.tlut_format = td.tlut_format;
            mr.efb = efb_id;
            mr.snap = sn;
        };
        if (td.width == 0 || td.height == 0 || td.width > 1024 || td.height > 1024) {
            ev.snap[m] = white_;
            store(-1, white_);
            return;
        }
        const uint32_t a = td.addr & 0x01FFFFFFu;
        const int ei = efb_find(td.addr);
        if (ei >= 0) {
            KnownCopy& t = efb_[(size_t)ei];
            if (t.width == td.width && t.height == td.height) {
                if (copy_intact(t, a, ram)) {
                    ev.efb_tex[m] = (int32_t)t.id;
                    t.used = ++copy_clock_;
                    store((int32_t)t.id, nullptr);
                    return;
                }
                note_copy_fp_miss(t);
                efb_.erase(efb_.begin() + ei);
                efb_rebuild();
            }
        }
        auto sn = snapshot(td, ram, tluts);
        ev.snap[m] = sn;
        store(-1, std::move(sn));
    }

    // The EFB copies are at most kKeptCopies entries with unique destination addresses.
    // Open-addressed index (slot holds index + 1) avoids a linear scan per map.
    int16_t efb_map_[128] = {};
    static size_t efb_slot(uint32_t addr) { return (size_t)(((addr >> 5) * 2654435761u) >> 25) & 127u; }
    void efb_rebuild() {
        std::memset(efb_map_, 0, sizeof efb_map_);
        for (size_t i = 0; i < efb_.size(); i++) {
            size_t k = efb_slot(efb_[i].addr);
            while (efb_map_[k] != 0) k = (k + 1) & 127u;
            efb_map_[k] = (int16_t)(i + 1);
        }
    }
    int efb_find(uint32_t addr) const {
        size_t k = efb_slot(addr);
        while (efb_map_[k] != 0) {
            const int i = efb_map_[k] - 1;
            if (efb_[i].addr == addr) return i;
            k = (k + 1) & 127u;
        }
        return -1;
    }

    std::shared_ptr<const TexSnap> snapshot(const GxTextureDesc& d, const uint8_t* ram, const GxTluts& tluts) {
        const size_t size = image_size(d.format, d.width, d.height);
        const uint32_t a = d.addr & 0x01FFFFFFu;
        if (a > kRamLimit || size > kRamLimit - a) return white_;

        // palette lookup only for palette (indexed) formats: exact TMEM offset,
        // else nearest below it, else any loaded table
        const bool indexed = d.format >= 8 && d.format <= 10;
        const std::vector<uint8_t>* pal = nullptr;
        uint64_t pal_hash = 0;
        if (indexed) {
            for (const auto& kv : tluts) {
                if (kv.first == d.tlut_offset) {
                    pal = &kv.second;
                    break;
                }
            }
            if (!pal) {
                uint32_t best = 0;
                for (const auto& kv : tluts) {
                    if (kv.first <= d.tlut_offset && (!pal || kv.first > best)) {
                        pal = &kv.second;
                        best = kv.first;
                    }
                }
                if (!pal && !tluts.empty()) pal = &tluts.begin()->second;
            }
            if (pal) {
                bool found = false;
                for (const auto& kv : pal_hash_cache_) {
                    if (kv.first == d.tlut_offset) {
                        pal_hash = kv.second;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    pal_hash = fnv1a(pal->data(), pal->size());
                    pal_hash_cache_.push_back({d.tlut_offset, pal_hash});
                }
            }
        }

        SnapCacheEntry* sc = nullptr;
        {
            const uint32_t h =
                ((a >> 2) ^ (d.width * 0x9E3779B1u) ^ (d.height * 0x85EBCA6Bu) ^ ((uint32_t)d.format * 0xC2B2AE35u) ^
                 (indexed ? (d.tlut_offset * 0x27D4EB2Fu) ^ (uint32_t)pal_hash ^ (uint32_t)(pal_hash >> 32) : 0u)) &
                (kSnapCacheSize - 1);
            sc = &snap_cache_[h];
            if (sc->valid && sc->gen == snap_gen_ && sc->addr == a && sc->width == d.width && sc->height == d.height &&
                sc->format == d.format && sc->indexed == indexed &&
                (!indexed || (sc->tlut_offset == d.tlut_offset && sc->pal_hash == pal_hash)))
                return sc->snap;
        }

        const uint64_t content = content_hash(ram, a, (uint32_t)size);

        uint64_t key = 0xcbf29ce484222325ull;
        auto mix = [&](uint64_t v) { key = (key ^ v) * 0x100000001b3ull; };
        mix(d.addr);
        mix(d.width);
        mix(d.height);
        mix(d.format);
        mix(d.tlut_offset);
        mix(d.tlut_format);
        mix(content);
        mix(pal_hash);
        if (const std::shared_ptr<const TexSnap>* hit = cache_.find(key)) {
            if (sc) {
                sc->addr = a;
                sc->width = d.width;
                sc->height = d.height;
                sc->format = d.format;
                sc->indexed = indexed;
                sc->tlut_offset = d.tlut_offset;
                sc->pal_hash = pal_hash;
                sc->snap = *hit;
                sc->gen = snap_gen_;
                sc->valid = true;
            }
            return *hit;
        }

        auto snap = std::make_shared<TexSnap>();
        snap->w = d.width;
        snap->h = d.height;
        // Keep the guest bytes immutable, but expand movie planes only
        // when the renderer actually uploads them. Avoid an extra RGBA copy.
#ifdef __SWITCH__
        snap->tiled_i8 = d.format == 1 && ((d.width == 608 && d.height == 448) || (d.width == 304 && d.height == 224) ||
                                           (d.width == 640 && d.height == 480) ||  // story movies too
                                           (d.width == 320 && d.height == 240));
#endif
        if (snap->tiled_i8) {
            snap->rgba.assign(ram + a, ram + a + size);
        } else {
            snap->rgba.resize((size_t)d.width * d.height * 4);
            if (!snap->rgba.empty())
                decode_texture_to(snap->rgba.data(), d.format, d.width, d.height, ram + a, size,
                                  indexed ? pal : nullptr, d.tlut_format);
        }
        if (!snap->tiled_i8 && d.width <= 256 && d.height <= 256 &&
            (indexed || d.format == 5 || d.format == 6) &&  // CMPR's transparent texels are black
            snap->rgba.size() == size_t(d.width) * d.height * 4)
            clean_hidden_colours(snap->rgba.data(), d.width, d.height);
        if (d.format == 14 && d.width == 152 && d.height == 56 && snap->rgba.size() == 152u * 56 * 4)
            close_panel_joint(snap->rgba.data());
        snap->button = find_button_picture(d.format, d.width, d.height, ram + a, size);
        snap->replacement = find_replacement(d.format, d.width, d.height, ram + a, size, pal);
        cache_bytes_ += snap->rgba.size();
        cache_.emplace(key, snap);
        if (sc) {
            sc->addr = a;
            sc->width = d.width;
            sc->height = d.height;
            sc->format = d.format;
            sc->indexed = indexed;
            sc->tlut_offset = d.tlut_offset;
            sc->pal_hash = pal_hash;
            sc->snap = snap;
            sc->gen = snap_gen_;
            sc->valid = true;
        }
        return snap;
    }

    std::shared_ptr<FrameQueue> q_;
    std::shared_ptr<GxRenderState> cur_state_;
    std::vector<std::shared_ptr<GxRenderState>> state_pool_;
    size_t state_pool_next_ = 0;
    uint32_t cur_state_serial_ = 0;
    bool cur_state_valid_ = false;
    std::vector<KnownCopy> efb_;
    int64_t next_copy_id_ = 1;
    uint64_t copy_clock_ = 0;
    uint32_t tlut_serial_ = 0xFFFFFFFFu;
    std::vector<std::pair<uint32_t, uint64_t>> pal_hash_cache_;
    FlatMap<std::shared_ptr<const TexSnap>> cache_;
    struct Content {
        uint64_t hash = 0, stamp = 0, spots = 0;
        uint32_t due = 0;  // the generation to look at everything again
    };
    FlatMap<Content> hash_memo_;
    size_t contents_ = 0;
    const bool check_all_ = std::getenv("FEPOR_CHECK_MEMORY") != nullptr;
    size_t cache_bytes_ = 0;
    std::shared_ptr<const TexSnap> white_;
};

}  // namespace

namespace {
std::atomic<uint64_t> g_wait_ns{0};
}

uint64_t frame_queue_wait_ns_and_reset() { return g_wait_ns.exchange(0, std::memory_order_relaxed); }

void frame_queue_hash_stats_and_reset(uint64_t (&out)[3]) {
    out[0] = g_hash_saved.exchange(0, std::memory_order_relaxed);
    out[1] = g_hash_done.exchange(0, std::memory_order_relaxed);
    out[2] = g_hash_stale.exchange(0, std::memory_order_relaxed);
}

uint64_t frame_queue_copy_fp_misses_and_reset() { return g_copy_fp_miss.exchange(0, std::memory_order_relaxed); }

// Before the first draw of a group: wait until there is room for a whole one.
void FrameQueue::start_group() {
    const size_t pending = in_ring_.load(std::memory_order_acquire);
    dropping_ = false;
    if (pending == 0 && tail_ >= 4 * kGroup) {
        // The renderer keeps pace: reuse the entries still in the cache.
        std::lock_guard<std::mutex> lk(mu_);
        if (count_ == 0) head_ = tail_ = 0;
        return;
    }
    if (pending + kGroup < kMaxPending) return;
    std::unique_lock<std::mutex> lk(mu_);
    const auto room = [&] { return stopped_.load(std::memory_order_acquire) || count_ + kGroup < kMaxPending; };
    if (!room()) {
        const uint64_t t0 = profile_ns();
        full_ = true;
        space_cv_.wait(lk, room);
        full_ = false;
        g_wait_ns.fetch_add(profile_ns() - t0, std::memory_order_relaxed);
    }
    dropping_ = count_ + kGroup >= kMaxPending;
}

// Show the group to the renderer.
void FrameQueue::publish() {
    if (!dropping_) {
        tail_ = (tail_ + grouped_) % kMaxPending;
        count_ += grouped_;
        in_ring_.store(count_, std::memory_order_release);
        enqueued_.store(enqueued_.load(std::memory_order_relaxed) + grouped_, std::memory_order_relaxed);
    }
    grouped_ = 0;
    if (spare_.empty()) spare_.swap(free_);
}

void FrameQueue::push(Event&& ev) {
    std::unique_lock<std::mutex> lk(mu_);
    publish();
    const auto room = [&] { return stopped_.load(std::memory_order_acquire) || count_ < kMaxPending; };
    if (!room()) {
        const uint64_t t0 = profile_ns();
        full_ = true;
        space_cv_.wait(lk, room);
        full_ = false;
        g_wait_ns.fetch_add(profile_ns() - t0, std::memory_order_relaxed);
    }
    if (stopped_.load(std::memory_order_acquire)) return;
    if (ev.kind == EventKind::Present) ++queued_presents_;
    ring_[tail_] = std::move(ev);
    tail_ = (tail_ + 1) % kMaxPending;
    count_ += 1;
    in_ring_.store(count_, std::memory_order_release);
    enqueued_.store(enqueued_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (sleeping_) {
        sleeping_ = false;
        lk.unlock();
        cv_.notify_one();
    }
}

void FrameQueue::flush() {
    if (!grouped_) return;
    std::unique_lock<std::mutex> lk(mu_);
    publish();
    // Not worth waking for a few draws: more follow, and the renderer looks by itself every millisecond.
    if (sleeping_ && count_ >= 16) {
        sleeping_ = false;
        lk.unlock();
        cv_.notify_one();
    }
}

void FrameQueue::push_draw(std::vector<GxVertex>& verts) {
    if (!verts.empty()) {  // the GPU transforms the others from their mesh
        (dropping_ ? spill_ : ring_[(tail_ + grouped_) % kMaxPending]).verts.swap(verts);
        if (!spare_.empty()) {
            verts.swap(spare_.back());
            spare_.pop_back();
        }
    }
    if (++grouped_ == kGroup) flush();
}

bool FrameQueue::take(std::vector<Event>& out) {
    std::unique_lock<std::mutex> lk(mu_);
    if (count_ == 0) return false;
    // Take a bounded batch so the guest thread does not wait on the lock while
    // the renderer moves a whole frame's events (600+ byte state each).
    size_t n = 0;
    while (count_ != 0 && n < 128) {
        Event& front = ring_[head_];
        if (front.kind == EventKind::Present) {
            // Count completed frames, not draws. A single large scene can fill
            // this ring by itself. Leave the newest two frames intact.
            --queued_presents_;
            front.omit_swap = queued_presents_ >= 2 && consecutive_omitted_ < 2;
            consecutive_omitted_ = front.omit_swap ? consecutive_omitted_ + 1 : 0;
        }
        out.push_back(std::move(front));
        head_ = (head_ + 1) % kMaxPending;
        count_ -= 1;
        n += 1;
    }
    in_ring_.store(count_, std::memory_order_release);
    const bool full = full_;
    lk.unlock();
    if (full) space_cv_.notify_all();
    return true;
}

void FrameQueue::recycle(std::vector<Event>& evs) {
    // Release shared snapshots and map packets outside the producer lock.
    for (auto& e : evs) {
        for (auto& snap : e.snap) snap.reset();
        e.map.reset();
        e.setup.reset();
        e.state.reset();
        e.shot.reset();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& e : evs) {
            if (free_.size() == kMaxPending) break;
            if (e.verts.capacity()) {
                e.verts.clear();
                free_.push_back(std::move(e.verts));
            }
        }
    }
    evs.clear();
}

void FrameQueue::wait(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    sleeping_ = true;
    cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                 [&] { return count_ != 0 || stopped_.load(std::memory_order_acquire); });
    sleeping_ = false;
}

void FrameQueue::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopped_.store(true, std::memory_order_release);
    }
    cv_.notify_all();
    space_cv_.notify_all();
}

size_t FrameQueue::pending() const {
    std::lock_guard<std::mutex> lk(mu_);
    return count_;
}

std::unique_ptr<GxSink> make_frame_sink(std::shared_ptr<FrameQueue> queue) {
    return std::make_unique<FrameSink>(std::move(queue));
}

}  // namespace fepor::rt
