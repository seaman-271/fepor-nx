// SPDX-License-Identifier: GPL-2.0-or-later
// Portable hand-off between the guest thread (GX sink) and the Switch renderer
// thread. No deko3d code here: the sink decodes textures into immutable
// snapshots on the guest thread (the game may rewrite texture RAM right after a
// draw) and the renderer turns the items into GPU work and presents them.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fepor/rt.h"
#include "fepor/state.h"

namespace fepor::rt {

constexpr int kEfbW = 640;
constexpr int kEfbH = 528;

// Allocator for decoded texture pixels: resize() leaves the bytes uninitialised
// instead of zero-filling them, because decode_texture_to() overwrites every
// pixel. A 608x448 frame (1.6 MB) skipped a full zero-fill write per plane set.
template <class T>
struct NoInitAlloc {
    using value_type = T;
    NoInitAlloc() = default;
    template <class U>
    constexpr NoInitAlloc(const NoInitAlloc<U>&) noexcept {}
    T* allocate(size_t n) { return static_cast<T*>(::operator new(n * sizeof(T))); }
    void deallocate(T* p, size_t) noexcept { ::operator delete(p); }
    template <class U>
    struct rebind {
        using other = NoInitAlloc<U>;
    };
    using is_always_equal = std::true_type;
    template <class U>
    void construct(U* p) noexcept {
        ::new ((void*)p) U;  // default-initialise: no zero fill for trivial types
    }
    template <class U, class... Args>
    void construct(U* p, Args&&... args) {
        ::new ((void*)p) U(std::forward<Args>(args)...);
    }
    template <class U>
    void destroy(U* p) noexcept {
        p->~U();
    }
    bool operator==(const NoInitAlloc&) const noexcept { return true; }
    bool operator!=(const NoInitAlloc&) const noexcept { return false; }
};

// The player's texture for one in the game's memory, or -1 (texture_pack.cpp).
int find_replacement(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size,
                     const std::vector<uint8_t>* palette) noexcept;

// Which picture of a GameCube button it is, or -1 (button_pictures.h).
int find_button_picture(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) noexcept;

// Immutable RGBA8 snapshot, or a compact tiled I8 movie plane.
struct TexSnap {
    uint32_t w = 0, h = 0;
    bool tiled_i8 = false;
    std::vector<uint8_t, NoInitAlloc<uint8_t>> rgba;  // Tiled source bytes when tiled_i8 is set.
    // Unique id (never reused, also across TexSnap objects): the GPU texture
    // cache is keyed by it, so a freed snapshot's address cannot alias a new one.
    uint64_t uid = 0;
    int replacement = -1;  // in the texture_pack()
    int button = -1;       // in button_pictures()
    TexSnap() {
        static std::atomic<uint64_t> next{1};
        uid = next.fetch_add(1, std::memory_order_relaxed);
    }
};

enum class EventKind : uint8_t { Draw, Copy, Clear, Present, Finish, SaveShot, LoadShot };

struct Event {
    std::shared_ptr<const MapMesh> map;     // vertices the GPU transforms,
    std::shared_ptr<const MapSetup> setup;  // and with what
    EventKind kind = EventKind::Finish;

    // Draw
    GxPrim prim = GxPrim::Triangles;
    // Shared, immutable snapshot of the GX state for this draw (the producer
    // keeps one per state change, so repeated draws cost one pointer copy).
    std::shared_ptr<const GxRenderState> state;
    std::vector<GxVertex> verts;
    uint32_t used_tex = 0;  // bit m: texture map m is sampled by a TEV stage
    std::shared_ptr<const TexSnap> snap[8];
    int32_t efb_tex[8] = {-1, -1, -1, -1, -1, -1, -1, -1};  // >= 0: EFB copy id to sample

    // Copy (EFB -> texture). id is also used by later Draw items.
    int64_t copy_id = 0;
    bool half_rate = false;  // Present: the game waits for every second refresh (big spells)
    bool keep_picture = false;  // Present: a save state wants it
    bool wide = true;           // Present: the game lays its pictures out for 16:9
    bool omit_swap = false;  // still execute all rendering and copy commands
    // Copy, Clear and Present rectangle
    uint32_t x = 0, y = 0, w = 0, h = 0;
    uint8_t format = 0;       // Copy: GX copy format
    uint32_t pe_control = 0;  // Copy: BP 0x43 (EFB pixel format in bits 0-2)
    // Clear
    bool clear_color = false, clear_depth = false;
    uint8_t rgba[4] = {0, 0, 0, 0};
    uint32_t z = 0;
    // SaveShot, LoadShot: the pictures of a save state
    std::shared_ptr<StateShot> shot;
};

// One queue per run. Producers push; the renderer (one thread) pops.
class FrameQueue {
public:
    FrameQueue() {
        free_.reserve(kMaxPending);
        spare_.reserve(kMaxPending);
    }
    // Guest thread: add an event, blocking while too many are pending.
    void push(Event&& ev);
    // GX worker: draws go to the renderer in groups. A lock for every single one made
    // the two threads wait for each other whenever the renderer kept pace, and each
    // of these waits is a system call: scenes with 1800 draws took three times as long.
    // They are written straight into the ring, behind what the renderer may see.
    Event& next_draw() {
        if (!grouped_) start_group();
        Event& ev = dropping_ ? spill_ : ring_[(tail_ + grouped_) % kMaxPending];
        if (ev.kind != EventKind::Draw) ev = Event{};
        return ev;
    }
    // Add next_draw(), with its decoded vertices, to the group; `verts` receives a
    // recycled buffer (empty) for the next decode.
    void push_draw(std::vector<GxVertex>& verts);
    // Hand over what has been collected. push() does this too.
    void flush();
    // Renderer thread: give processed events back (their vertex buffers are reused).
    void recycle(std::vector<Event>& evs);
    // Renderer thread: move all pending events into `out`. Returns true when at least one was moved.
    bool take(std::vector<Event>& out);
    // Renderer thread: wait until an event is pending or `timeout_ms` passes (for input polling).
    void wait(int timeout_ms);
    // Stop all producers and wake the renderer.
    void stop();
    bool stopped() const { return stopped_.load(std::memory_order_acquire); }
    size_t pending() const;
    // Number of events ever enqueued. The renderer uses a mark from this
    // counter to wait for the events of an old video mode before switching.
    uint64_t enqueued() const { return enqueued_.load(std::memory_order_relaxed); }
    // Bumped when the renderer recreates EFB copies (resolution change). The
    // sink then drops its EFB-copy cache so old copy ids are not sampled.
    uint32_t efb_epoch() const { return efb_epoch_.load(std::memory_order_acquire); }
    void bump_efb_epoch() { efb_epoch_.fetch_add(1, std::memory_order_release); }

private:
    static constexpr size_t kGroup = 64;
    void start_group();
    void publish();  // with mu_ held

    // The GX worker's own. A draw never waits here while the worker is idle.
    size_t grouped_ = 0;     // draws after tail_ that the renderer cannot see yet
    size_t tail_ = 0;        // where the next group starts: head_ + count_
    bool dropping_ = false;  // stopped without room: the group goes nowhere
    Event spill_;
    std::vector<std::vector<GxVertex>> spare_;  // recycled vertex buffers

    alignas(64) mutable std::mutex mu_;
    size_t queued_presents_ = 0;  // protected by mu_
    unsigned consecutive_omitted_ = 0;
    bool sleeping_ = false;  // guarded by mu_, one render consumer
    bool full_ = false;      // guarded by mu_: the GX worker waits for space
    std::condition_variable cv_;
    std::condition_variable space_cv_;
    // More than two battle frames of ~1600 draws. While the renderer waits for a
    // display image (up to one vsync) the GX worker keeps filling the ring; if it
    // got full, the game would stall at its draw sync.
    static constexpr size_t kMaxPending = 4096;
    // Fixed ring of event slots (no per-event block allocation like std::deque).
    std::vector<Event> ring_ = std::vector<Event>(kMaxPending);
    std::vector<std::vector<GxVertex>> free_;  // recycled vertex buffers, guarded by mu_
    size_t head_ = 0, count_ = 0;              // guarded by mu_
    std::atomic<size_t> in_ring_{0};           // count_, for a look without the lock
    std::atomic<bool> stopped_{false};
    std::atomic<uint64_t> enqueued_{0};
    std::atomic<uint32_t> efb_epoch_{0};
};

// The GX sink for the Switch renderer: converts draws and EFB copies to events
// (texture decode + snapshot cache, EFB-copy lookup and RAM fingerprint checks,
// same rules as the software renderer in render.cpp). Lives as long as the
// process: the renderer stops consuming at exit, the sink then drops events.
std::unique_ptr<GxSink> make_frame_sink(std::shared_ptr<FrameQueue> queue);

// Guest thread: total time (ns) spent blocked in FrameQueue::push since the last call.
uint64_t frame_queue_wait_ns_and_reset();
// Guest thread: EFB copies dropped because the RAM at the copy destination
// changed after the copy; the renderer reads and resets the count.
uint64_t frame_queue_copy_fp_misses_and_reset();
// Bytes of textures not looked at again, bytes looked at, textures that changed unannounced.
void frame_queue_hash_stats_and_reset(uint64_t (&out)[3]);

}  // namespace fepor::rt
