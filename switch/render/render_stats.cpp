// SPDX-License-Identifier: GPL-2.0-or-later
// GPU timing, and the lines the renderer adds to the log every two seconds.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "renderer.h"
#include "fepor/disc_copy.h"

namespace fepor_nx {

using fepor::rt::log_printf;
using ull = unsigned long long;

static double ms(uint64_t ns) { return (double)ns / 1e6; }
static ull whole_ms(uint64_t ns) { return ns / 1000000ull; }

// GPU time of the frame this slot ended with. Called after the slot fence, so
// the reports written by its last list are complete.
void Renderer::read_gpu_timing(Slot& s) {
    if (!s.timedPresent) return;
    s.timedPresent = false;
    const uint8_t* reports = timerCpu_ + kTimerSlotBytes * (uint32_t)(&s - slots_);
    const auto report_ns = [&](uint32_t report) {
        uint64_t ticks;
        std::memcpy(&ticks, reports + 16 * report + 8, 8);
        // Maxwell timestamps count 384 ticks per 625 ns.
        return ticks / 384u * 625u + (ticks % 384u) * 625u / 384u;
    };
    const uint64_t presentStart = report_ns(1), end = report_ns(2);
    const uint64_t start = std::max(report_ns(0), gpuLastEnd_);
    gpuLastEnd_ = end;
    if (!s.timedStart) {
        ++stats_.gpuSplit;  // the frame started in the other slot's list
        return;
    }
    if (end <= start || end - start >= 1000000000ull) return;
    const uint64_t busy = end - start;
    uint64_t gaps = 0;  // between chunks, waiting for the game or the display
    for (uint32_t k = 0; k < s.chunkStamps; k++) {
        const uint64_t chunkEnd = std::max(report_ns(kTimerChunks + 2 * k), start);
        const uint64_t nextStart = std::min(report_ns(kTimerChunks + 2 * k + 1), end);
        const uint64_t gap = nextStart > chunkEnd ? nextStart - chunkEnd : 0;
        gaps += gap;
        gpuDisplayWaitNs_ = gap;  // the last gap is the wait for the display image
    }
    const uint64_t work = busy > gaps ? busy - gaps : 0;
    stats_.gpuBusyNs += busy;
    stats_.gpuPeakNs = std::max(stats_.gpuPeakNs, busy);
    stats_.gpuWorkNs += work;
    gpuTypicalNs_ += (int64_t(work) - gpuTypicalNs_) / 8;
    stats_.gpuWorkPeakNs = std::max(stats_.gpuWorkPeakNs, work);
    if (end > presentStart) stats_.gpuPresentNs += end - presentStart;
    ++stats_.gpuFrames;
}

void Renderer::update_fps(double seconds) {
    MenuState& menu = menu_state();
    const unsigned fps = unsigned(double(stats_.presents) / seconds + 0.5);
    if (menu.fps.exchange(fps, std::memory_order_relaxed) != fps && (menu.open.load() || menu.counter.load()))
        menu.revision.fetch_add(1, std::memory_order_relaxed);
}

void Renderer::poll_stats(bool force) {
    const uint64_t now = armGetSystemTick();
    const uint64_t ns = armTicksToNs(now - statTick_);
    if (!force && ns < 2000000000ull) return;
    if (omittedSwaps_) log_printf("latency: bypassed %u stale swaps with 2+ newer frames ready\n", omittedSwaps_);
    if (drainedSwaps_) log_printf("latency: skipped %u swaps to empty the display queue\n", drainedSwaps_);
    omittedSwaps_ = drainedSwaps_ = 0;
    const double seconds = (double)ns / 1e9;
    if (!force) update_fps(seconds);

    const auto& byKind = stats_.shaderDraws;
    const uint64_t tevDraws = byKind[kTev5] + byKind[kTev4] + byKind[kTev3] + byKind[kTev2] + byKind[kTev3b];
    log_printf(
        "render: %.1f fps, %llu draws, %llu copies, %u textures (+%llu new, %llu hits), %u image descs, "
        "%llu tex resets, %llu copy clobbers, %llu skipped, %llu multi-stage draws, queue %zu, "
        "paths %llu/%llu/%llu/%llu, tev %llu, copy fp miss %llu, spec %llu/%llu\n",
        seconds > 0 ? (double)stats_.presents / seconds : 0.0, (ull)stats_.draws, (ull)stats_.copies,
        (unsigned)texImages_, (ull)stats_.newTextures, (ull)stats_.texHits, (unsigned)(nextDesc_ - kDescTexBase),
        (ull)texResets_, (ull)copyClobbers_, (ull)skippedDraws_, (ull)stats_.multiStageDraws,
        queue_ ? queue_->pending() : (size_t)0, (ull)byKind[kFast], (ull)byKind[kOneStage], (ull)byKind[kShadow],
        (ull)byKind[kGeneric], (ull)tevDraws, (ull)fepor::rt::frame_queue_copy_fp_misses_and_reset(),
        (ull)stats_.specDraws, (ull)stats_.specMisses);
    uint64_t looked[3];
    fepor::rt::frame_queue_hash_stats_and_reset(looked);
    log_printf("memory-v1: %llu MB of textures unchanged, %llu MB looked at, %llu changed without a word\n",
               (ull)(looked[0] >> 20), (ull)(looked[1] >> 20), (ull)looked[2]);
    fepor::rt::DiscStats& disc = fepor::rt::g_disc_stats;
    if (const uint32_t reads = disc.reads.exchange(0))
        log_printf("disc: %u reads, %u KB, %u ms, longest %u ms\n", reads, disc.bytes.exchange(0) >> 10,
                   disc.microseconds.exchange(0) / 1000, disc.longest.exchange(0) / 1000);
    log_timing(ns);
    log_draw_paths();
    log_gpu_timing();
    if (stats_.keptInRun || stats_.keptInPanel)
        log_printf("wide-v7: kept %llu cells in panels, %llu in centred runs\n", (ull)stats_.keptInPanel,
                   (ull)stats_.keptInRun);
    if (stats_.mipTextures || stats_.mipDraws)
        log_printf("mip-v9: %llu new mipmapped textures, %llu draws sampled with mips\n", (ull)stats_.mipTextures,
                   (ull)stats_.mipDraws);
    if (stats_.photoDraws || stats_.directDraws)
        log_printf("map-fast: area photos %llu, direct TEV %llu of %llu\n", (ull)stats_.photoDraws,
                   (ull)stats_.directDraws, (ull)tevDraws);
    log_printf("scene-v2: state reuse %llu/%llu, counter %d\n", (ull)stats_.directHits, (ull)stats_.directDraws,
               menu_state().counter.load());
    statTick_ = now;
    stats_ = Stats{};
}

void Renderer::log_timing(uint64_t ns) {
    const uint64_t busy = armTicksToNs(stats_.busyTicks), fence = armTicksToNs(stats_.fenceTicks);
    const uint64_t present = armTicksToNs(stats_.presentTicks), vsync = armTicksToNs(stats_.vsyncTicks);
    const uint64_t queueWait = fepor::rt::frame_queue_wait_ns_and_reset();
    const unsigned percent = ns > 0 ? std::min(100u, (unsigned)((double)busy * 100.0 / (double)ns)) : 0;
    log_printf(
        "render: timing: renderer busy %u%% (fence wait %llu ms), guest blocked in queue %llu ms, present %llu ms\n",
        percent, whole_ms(fence), whole_ms(queueWait), whole_ms(present));

    const uint64_t gxFeed = fepor::rt::g_guest_perf.gx_feed_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t gxWait = fepor::rt::g_guest_perf.flush_wait_ns.exchange(0, std::memory_order_relaxed);
    const uint64_t switches = fepor::rt::sched_switches();
    log_printf("render: guest timing: gx feed %llu ms, guest waits for gx %llu ms, guest switches %llu\n",
               whole_ms(gxFeed), whole_ms(gxWait), (ull)(switches - statSwitches_));
    statSwitches_ = switches;
    log_guest_sites();

    const double perFrame = stats_.presents ? 1.0 / (double)stats_.presents : 0.0;
    log_printf(
        "render: per frame (avg of %llu): queue wait %.2f ms, present %.2f ms (vsync %.2f ms), "
        "texture upload %.2f ms (%.0f KB), fence wait %.2f ms\n",
        (ull)stats_.presents, ms(queueWait) * perFrame, ms(present) * perFrame, ms(vsync) * perFrame,
        ms(stats_.texUploadNs) * perFrame, (double)stats_.texUploadBytes * perFrame / 1024.0, ms(fence) * perFrame);
}

// Where the game's code spends its time, from samples of the link register:
// return addresses, not the exact instructions.
void Renderer::log_guest_sites() {
    static uint32_t sites[fepor::rt::GuestPerf::capacity];
    const uint32_t samples = fepor::rt::g_guest_perf.drain(sites);
    if (!samples) return;
    std::sort(sites, sites + samples);
    struct Site {
        uint32_t addr, hits;
    };
    Site top[10]{};
    for (uint32_t i = 0, next; i < samples; i = next) {
        next = i + 1;
        while (next < samples && sites[next] == sites[i]) ++next;
        Site site{sites[i], next - i};
        for (Site& best : top)
            if (site.hits > best.hits) std::swap(site, best);
    }
    char line[400];
    int at = std::snprintf(line, sizeof line, "guest lr: %u samples", samples);
    for (const Site& site : top)
        if (site.hits) at += std::snprintf(line + at, sizeof line - (size_t)at, " %08x/%u", site.addr, site.hits);
    log_printf("%s\n", line);
}

void Renderer::log_draw_paths() {
    if (const GlowRun::Report glow = glow_.take_report(); glow.sprites)
        log_printf("glow: %u sprites, %u left out\n", glow.sprites, glow.dropped);
    log_printf("map gpu: %u draws, %u reused\n", (unsigned)stats_.mapDraws, (unsigned)stats_.mapReused);
    if (!stats_.meshInput) return;
    log_printf("geometry-v3: %llu input, %llu hidden (%llu draws), %llu repeats (%llu indexed draws)\n",
               (ull)stats_.meshInput, (ull)stats_.meshHidden, (ull)stats_.meshRejected, (ull)stats_.meshRepeated,
               (ull)stats_.meshIndexed);
    log_printf("gpu-v4: rigid %llu, affine %llu, direct %llu\n", (ull)stats_.rigidDraws, (ull)stats_.affineDraws,
               (ull)stats_.directDraws);
}

void Renderer::log_gpu_timing() {
    if (stats_.longestFence)
        log_printf("dialogue-v5: safe peak fence %.2f ms\n", ms(armTicksToNs(stats_.longestFence)));
    if (!stats_.gpuFrames && !stats_.gpuSplit) return;
    const double perFrame = stats_.gpuFrames ? 1.0 / double(stats_.gpuFrames) : 0.0;
    log_printf(
        "gpu-v7: %u frames, busy avg %.2f ms (present pass %.2f ms), peak %.2f ms, %u split; "
        "gpu-v23 work avg %.2f ms, peak %.2f ms\n",
        stats_.gpuFrames, ms(stats_.gpuBusyNs) * perFrame, ms(stats_.gpuPresentNs) * perFrame, ms(stats_.gpuPeakNs),
        stats_.gpuSplit, ms(stats_.gpuWorkNs) * perFrame, ms(stats_.gpuWorkPeakNs));
}

}  // namespace fepor_nx
