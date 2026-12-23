// SPDX-License-Identifier: GPL-2.0-or-later
// Optional SaltyNX publisher. SaltyNX's "SaltySD" service hands out a 4 KiB
// shared page; the NX-FPS block inside it (magic 0x465053) is what Status
// Monitor Overlay reads for the frame rate and resolution of the running app.
// This file implements the small public protocol directly (no SaltyNX code):
//   command 7: shared-memory handle, command 6: reserve a block (size in,
//   offset out), command 0: end the session. The block is mapped once and then
//   written directly; the service session is closed after attachment.
// The SaltyNX fields we do not own (FPS lock, buffers) are left as they are. Without SaltyNX the attach fails once, is logged, and retried
// once a second while the renderer runs.
#include "saltynx.h"

#include <switch.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "fepor/rt.h"

namespace fepor_nx {
namespace {

constexpr uint32_t kMagic = 0x00465053u;  // NX-FPS magic 0x465053 ("FPS" in the low bytes)
constexpr size_t kPageSize = 0x1000;
constexpr uint64_t kTickRate = 19200000ull;  // system tick per second
constexpr size_t kBins = 8;
constexpr uint64_t kPublishNs = 50000000ull;  // 50 ms: faster than the overlay's 100 ms heartbeat check
constexpr uint8_t kApiEgl = 2;                // NX-FPS API id for homebrew (EGL/OpenGL)

struct __attribute__((packed)) ResolutionCalls {
    uint16_t width, height, calls;
};

// NxFpsSharedBlock, the packed 174-byte block shared with SaltyNX and the
// overlay. Field offsets are fixed by that protocol.
struct __attribute__((packed)) FpsBlock {
    uint32_t magic;
    uint8_t fps;
    float fps_avg;
    uint8_t plugin_active, fps_locked, fps_mode, zero_sync, patch_applied, api;
    uint32_t ticks[10];
    uint8_t buffers, set_buffers, active_buffers, set_active_buffers, display_sync;
    ResolutionCalls render[kBins];
    ResolutionCalls viewport[kBins];
    uint8_t force_original_refresh_rate, dont_force_60_in_docked, force_suspend, current_refresh_rate;
    float read_speed_per_second;
    uint8_t fps_locked_docked;
    uint64_t frame_number;
    int8_t expected_set_buffers;
};
static_assert(sizeof(FpsBlock) == 174, "NX-FPS shared block layout");
static_assert(offsetof(FpsBlock, fps_avg) == 5, "NX-FPS fps_avg offset");
static_assert(offsetof(FpsBlock, plugin_active) == 9, "NX-FPS plugin_active offset");
static_assert(offsetof(FpsBlock, api) == 14, "NX-FPS api offset");
static_assert(offsetof(FpsBlock, ticks) == 15, "NX-FPS ticks offset");
static_assert(offsetof(FpsBlock, render) == 60, "NX-FPS render offsets");
static_assert(offsetof(FpsBlock, viewport) == 108, "NX-FPS viewport offsets");
static_assert(offsetof(FpsBlock, frame_number) == 165, "NX-FPS frame_number offset");

SharedMemory g_mem{};
volatile uint8_t* g_block = nullptr;  // mapped NX-FPS block, or null while not attached
Mutex g_lock{};                       // protects the capture fields below
Thread g_thread{};
UEvent g_wake{};
uint32_t g_stop = 0;
bool g_running = false;

bool g_attempted = false;
uint64_t g_next_retry = 0;
unsigned g_fail_stage = 0;
Result g_fail_result = 0;

// Present-side timing (under g_lock).
uint64_t g_prev_tick = 0, g_window_tick = 0, g_frame_number = 0;
uint32_t g_ticks[10] = {};
uint64_t g_tick_sum = 0;
unsigned g_tick_index = 0;
uint32_t g_window_frames = 0;
uint8_t g_fps = 0;
float g_fps_avg = 0;
bool g_have_prev = false;
uint16_t g_vp_w = 0, g_vp_h = 0;
bool g_vp_valid = false;

// Publisher-side state (publisher thread only).
bool g_published = false;

void put_bytes(size_t off, const void* value, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(value);
    for (size_t i = 0; i < n; i++) g_block[off + i] = b[i];
}

uint32_t read_magic() {
    uint8_t b[4];
    for (size_t i = 0; i < 4; i++) b[i] = g_block[i];
    uint32_t v;
    std::memcpy(&v, b, sizeof v);
    return v;
}

void reset_clock_locked() {
    g_prev_tick = g_window_tick = g_frame_number = 0;
    g_window_frames = 0;
    g_tick_index = 0;
    g_tick_sum = 0;
    g_have_prev = false;
    std::memset(g_ticks, 0, sizeof g_ticks);
    g_fps = 0;
    g_fps_avg = 0;
}

void close_mapping() {
    g_block = nullptr;
    g_published = false;
    // A failed shmemMap() leaves handle set and map_addr null; shmemClose()
    // releases whichever of the two the shared memory holds.
    if (g_mem.handle) shmemClose(&g_mem);
    std::memset(&g_mem, 0, sizeof g_mem);
}

void report_failure(unsigned stage, const char* name, Result rc, uint64_t detail) {
    if (g_fail_stage == stage && g_fail_result == rc) return;  // log one line per distinct failure
    g_fail_stage = stage;
    g_fail_result = rc;
    fepor::rt::log_printf("saltynx: %s failed: 0x%08x (%llu); retry every 1 s\n", name, (unsigned)rc,
                          (unsigned long long)detail);
}

void close_session(Service* service) {
    uint64_t zero = 0;
    serviceDispatchIn(service, 0, zero, .in_send_pid = true);
    svcCloseHandle(service->session);
    service->session = 0;
}

volatile uint8_t* find_block(volatile uint8_t* page) {
    for (size_t off = 0; off + sizeof(FpsBlock) <= kPageSize; off += 4) {
        uint8_t b[4];
        for (size_t i = 0; i < 4; i++) b[i] = page[off + i];
        uint32_t v;
        std::memcpy(&v, b, sizeof v);
        if (v == kMagic) return page + off;
    }
    return nullptr;
}

Result attach(const char*& fail_name, uint64_t& fail_detail, unsigned& fail_stage) {
    Service service{};
    Handle handle = 0;
    const uint64_t size = sizeof(FpsBlock);
    uint64_t offset = 0;

    Result rc = svcConnectToNamedPort(&service.session, "SaltySD");
    if (R_FAILED(rc)) {
        fail_stage = 1, fail_name = "connect SaltySD", fail_detail = 0;
        return rc;
    }
    rc = serviceDispatch(&service, 7, .in_send_pid = true, .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
                         .out_handles = &handle);
    if (R_FAILED(rc) || handle == 0) {
        if (handle) svcCloseHandle(handle);
        close_session(&service);
        fail_stage = 2, fail_name = "shared-memory handle", fail_detail = handle;
        return R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    shmemLoadRemote(&g_mem, handle, kPageSize, Perm_Rw);
    rc = shmemMap(&g_mem);
    if (R_FAILED(rc)) {
        close_session(&service);
        close_mapping();
        fail_stage = 3, fail_name = "map shared memory", fail_detail = handle;
        return rc;
    }
    volatile uint8_t* page = static_cast<volatile uint8_t*>(g_mem.map_addr);
    g_block = find_block(page);
    if (!g_block) {
        // No block yet: reserve one (the reservation API has no release call,
        // so an existing block is always reused).
        rc = serviceDispatchInOut(&service, 6, size, offset, .in_send_pid = true);
        if (R_SUCCEEDED(rc) && (offset & 3) == 0 && offset <= kPageSize - size) {
            g_block = page + (size_t)offset;
            uint8_t zero[sizeof(FpsBlock)] = {};
            put_bytes(0, zero, sizeof zero);
            const uint32_t magic = kMagic;
            put_bytes(offsetof(FpsBlock, magic), &magic, sizeof magic);
        } else {
            fail_stage = 4, fail_name = "reserve shared block", fail_detail = offset;
            if (R_SUCCEEDED(rc)) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
            g_block = nullptr;
        }
    }
    close_session(&service);
    if (!g_block) {
        close_mapping();
        return rc;
    }
    // Announce the publisher; the overlay looks for this byte to know that
    // the block is live. Telemetry fields follow every 50 ms.
    const uint8_t api = kApiEgl;
    put_bytes(offsetof(FpsBlock, api), &api, sizeof api);
    g_fail_stage = 0;
    g_fail_result = 0;
    g_published = false;
    fepor::rt::log_printf("saltynx: attached (NX-FPS block at offset %u, %u bytes)\n",
                          (unsigned)(g_block - page), (unsigned)sizeof(FpsBlock));
    return 0;
}

void try_attach(uint64_t now) {
    g_attempted = true;
    g_next_retry = now + kTickRate;
    const char* name = "";
    uint64_t detail = 0;
    unsigned stage = 0;
    // Leave the process-wide service manager alone, including on retries.
    const Result rc = attach(name, detail, stage);
    if (stage == 1 && rc == 0x10801 && g_fail_result != rc)
        fepor::rt::log_printf("saltynx: session limit reached, overlay pending\n");
    if (R_FAILED(rc)) report_failure(stage, name, rc, detail);
}

// One short session per check, like attach(): the service allows only a few.
void publish_step() {
    const uint64_t now = armGetSystemTick();
    if (g_block && read_magic() != kMagic) {
        // SaltyNX can recreate the block at a different offset. Stop writing
        // immediately, but retain the page while the replacement appears.
        g_block = nullptr;
        g_published = false;
        g_next_retry = now + 2 * kTickRate;
        fepor::rt::log_printf("saltynx: block reset, scanning mapped page\n");
    }
    if (!g_block && g_mem.map_addr) {
        auto* page = static_cast<volatile uint8_t*>(g_mem.map_addr);
        g_block = find_block(page);
        if (g_block) {
            fepor::rt::log_printf("saltynx: recovered block at offset %u\n",
                                  unsigned(g_block - page));
        } else {
            if (now < g_next_retry) return;
            close_mapping();
            g_attempted = false;
        }
    }
    if (!g_block && (!g_attempted || now >= g_next_retry)) try_attach(now);
    if (!g_block) return;

    const uint8_t api = kApiEgl;
    put_bytes(offsetof(FpsBlock, api), &api, sizeof api);
    uint8_t fps;
    float avg;
    uint32_t ticks[10];
    uint64_t frames;
    uint16_t vp_w, vp_h;
    bool vp_valid;
    mutexLock(&g_lock);
    const bool recent = g_have_prev && armGetSystemTick() - g_prev_tick < kTickRate;
    fps = recent ? g_fps : 0;
    avg = recent ? g_fps_avg : 0;
    frames = g_frame_number;
    std::memcpy(ticks, g_ticks, sizeof ticks);
    vp_w = g_vp_w;
    vp_h = g_vp_h;
    vp_valid = g_vp_valid;
    mutexUnlock(&g_lock);
    if (!recent) std::memset(ticks, 0, sizeof ticks);

    // Telemetry first, then the heartbeat byte, so the overlay never sees a
    // live block with stale data.
    put_bytes(offsetof(FpsBlock, fps), &fps, sizeof fps);
    put_bytes(offsetof(FpsBlock, fps_avg), &avg, sizeof avg);
    put_bytes(offsetof(FpsBlock, ticks), ticks, sizeof ticks);
    put_bytes(offsetof(FpsBlock, frame_number), &frames, sizeof frames);
    uint8_t no_depth[sizeof(FpsBlock::render)] = {};
    put_bytes(offsetof(FpsBlock, render), no_depth, sizeof no_depth);
    uint8_t viewports[sizeof(FpsBlock::viewport)] = {};
    if (vp_valid) {
        ResolutionCalls bin{vp_w, vp_h, 1};
        std::memcpy(viewports, &bin, sizeof bin);
    }
    put_bytes(offsetof(FpsBlock, viewport), viewports, sizeof viewports);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint8_t active = recent ? 1 : 0;  // the overlay clears this byte; refresh it every step
    put_bytes(offsetof(FpsBlock, plugin_active), &active, sizeof active);
    if (active && !g_published) {
        g_published = true;
        fepor::rt::log_printf("saltynx: publishing (frame %llu)\n", (unsigned long long)frames);
    }
}

void publisher_main(void*) {
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        publish_step();
        waitSingle(waiterForUEvent(&g_wake), g_mem.map_addr ? kPublishNs : 1000000000ull);
    }
}

void publish_timing_locked(uint64_t now) {
    if (g_have_prev && (now <= g_prev_tick || now - g_prev_tick > UINT32_MAX)) reset_clock_locked();
    if (!g_have_prev) {
        g_window_tick = now;
        g_have_prev = true;
    } else {
        const uint32_t delta = (uint32_t)(now - g_prev_tick);
        if (g_tick_sum == 0) {
            for (auto& tick : g_ticks) tick = delta;
            g_tick_sum = uint64_t(delta) * 10;
        }
        g_tick_sum -= g_ticks[g_tick_index];
        g_tick_sum += delta;
        g_ticks[g_tick_index] = delta;
        g_tick_index = (g_tick_index + 1) % 10;
        g_fps_avg = float(kTickRate * 10) / float(g_tick_sum);
        ++g_window_frames;
        if (now - g_window_tick >= kTickRate) {
            const uint64_t dt = now - g_window_tick;
            uint64_t measured = ((uint64_t)g_window_frames * kTickRate + dt / 2) / dt;
            if (measured > 255) measured = 255;
            g_fps = (uint8_t)measured;
            g_window_tick = now;
            g_window_frames = 0;
        }
    }
    g_prev_tick = now;
    ++g_frame_number;
}

}  // namespace

bool saltynx_prepare() {
    // The launcher may provide only one session. Retry once at boot while
    // no port worker can be using the service manager. Never do this from
    // the background publisher, and never change kernel resource limits.
    if (g_running || g_block) return true;
    const char* name = "";
    uint64_t detail = 0;
    unsigned stage = 0;
    Result rc = attach(name, detail, stage);
    if (stage == 1 && rc == 0x10801 && serviceIsActive(smGetServiceSession())) {
        smExit();
        stage = 0;
        rc = attach(name, detail, stage);
        const Result restore = smInitialize();
        if (R_FAILED(restore)) {
            close_mapping();
            fepor::rt::log_printf("saltynx: service manager restore failed %08x\n", unsigned(restore));
            return false;
        }
        fepor::rt::log_printf("saltynx: startup retry %08x, service manager restored\n", unsigned(rc));
    }
    if (R_FAILED(rc)) report_failure(stage, name, rc, detail);
    return true;
}

void saltynx_start() {
    if (g_running) return;
    mutexInit(&g_lock);
    ueventCreate(&g_wake, true);
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELEASE);
    g_attempted = false;
    if (!g_block) try_attach(armGetSystemTick());
    Result rc = threadCreate(&g_thread, publisher_main, nullptr, nullptr, 0x8000, 0x3B, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_thread);
        if (R_FAILED(rc)) threadClose(&g_thread);
    }
    if (R_FAILED(rc)) {
        fepor::rt::log_printf("saltynx: publisher thread failed: 0x%08x\n", (unsigned)rc);
        close_mapping();
        return;
    }
    g_running = true;
}

void saltynx_stop() {
    if (g_running) {
        __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
        ueventSignal(&g_wake);
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
        g_running = false;
    }
    if (g_block && read_magic() == kMagic) {
        const uint8_t off = 0;
        put_bytes(offsetof(FpsBlock, plugin_active), &off, sizeof off);
    }
    close_mapping();
    mutexLock(&g_lock);
    reset_clock_locked();
    g_vp_w = g_vp_h = 0;
    g_vp_valid = false;
    g_window_frames = 0;
    mutexUnlock(&g_lock);
    g_attempted = false;
    g_next_retry = 0;
    g_fail_stage = 0;
    g_fail_result = 0;
    g_published = false;
}

void saltynx_present(unsigned width, unsigned height) {
    if (!g_running) return;
    // Only landscape picture sizes that the overlay accepts are reported.
    const bool ok = width != 0 && width <= 0xFFFF && height >= 160 && height <= 1440 && width * 5u > height * 3u &&
                    width * 5u < height * 9u;
    mutexLock(&g_lock);
    publish_timing_locked(armGetSystemTick());
    if (ok) {
        g_vp_w = (uint16_t)width;
        g_vp_h = (uint16_t)height;
    }
    g_vp_valid = ok;
    mutexUnlock(&g_lock);
}

}  // namespace fepor_nx
