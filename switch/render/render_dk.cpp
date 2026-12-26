// SPDX-License-Identifier: GPL-2.0-or-later
// deko3d renderer for FEPoR-Switch (see render_dk.h). One process, two guest
// roles: the guest thread decodes GX commands into FrameQueue events with
// texture snapshots; this thread (Switch main thread) turns the events into
// deko3d commands. The state mapping follows the software renderer in
// runtime/src/render.cpp. This file has the main loop and the frame slots;
// renderer.h lists the other parts.
#include "render_dk.h"

#include <algorithm>
#include <cstring>

#include "button_pictures.h"
#include "in_between.h"
#include "input.h"
#include "renderer.h"
#include "saltynx.h"
#include "state_slots.h"

namespace fepor_nx {

using fepor::rt::log_printf;

std::atomic<uint64_t> g_render_events{0};
std::atomic<uint64_t> g_render_presents{0};
std::atomic<int> g_render_last_kind{-1};
std::atomic<uint32_t> g_render_last_stages{0};
std::atomic<uint32_t> g_render_last_shader{0};
std::atomic<int> g_render_phase{0};

// Commands and data are recorded into the current slot. A slot is used again
// once its fence says that the GPU is done with it.
bool Renderer::begin_frame() {
    if (frameActive_) return true;
    Slot& s = slots_[curSlot_];
    g_render_phase.store(1, std::memory_order_relaxed);
    const uint64_t waitStart = armGetSystemTick();
    dkFenceWait(&s.fence, -1);
    const uint64_t waited = armGetSystemTick() - waitStart;
    stats_.fenceTicks += waited;
    stats_.longestFence = std::max(stats_.longestFence, waited);
    g_render_phase.store(0, std::memory_order_relaxed);

    if (!menu_state().open.load() && textureMode_ != menu_state().custom.load()) {
        textureMode_ = menu_state().custom.load();
        menu_state().loaded = 0;
        needTexReset_ = true;
    }
    if (const uint64_t setting = ButtonPictures::setting(); !menu_state().open.load() && buttonSetting_ != setting) {
        buttonSetting_ = setting;
        needTexReset_ = true;
    }
    const bool precache = textureMode_ && menu_state().precache.load();
    if (precache_ != precache) {
        precache_ = precache;
        texture_pack().precache(precache);
    }
    if (needTexReset_) reset_textures();
    ++framesSinceReset_;
    replacedInFrame_ = 0;
    for (DkMemBlock& block : s.largeUploads) destroy_block(block);
    s.largeUploads.clear();
    if (!waiting_.empty()) show_replacements();
    planeMask_ = 0;
    read_gpu_timing(s);

    DkCmdBuf cb = s.cb;
    dkCmdBufClear(cb);
    dkCmdBufAddMemory(cb, s.cmdMem, 0, kCmdMemSize);
    s.timedPresent = false;
    s.timedStart = !gameFrameOpen_;
    s.chunkStamps = 0;
    if (s.timedStart && timerMem_) dkCmdBufReportCounter(cb, DkCounter_TimestampPipelineTop, timer_addr(s, 0));
    gameFrameOpen_ = true;
    chunkDraws_ = 0;

    s.uboUsed = s.vtxUsed = s.stagingUsed = 0;
    s.uboFlushed = s.vtxFlushed = s.stagingFlushed = s.mapFlushed = 0;
    s.mapUsed = s.dirtyMapEnd = 0;
    s.meshNumber = 0;
    ++s.meshGeneration;
    if (s.meshCache.empty()) s.meshCache.reserve(1024);
    s.prevMapUbo = nullptr;
    s.hasFog = false;
    for (DirectEntry& entry : s.directCache) entry.valid = false;

    dkCmdBufBindImageDescriptorSet(cb, miscGpu_ + kMiscImageSet, kMaxImageDescs);
    dkCmdBufBindSamplerDescriptorSet(cb, miscGpu_ + kMiscSamplerSet, kNumSamplers);
    DkMultisampleState multisample{};
    dkMultisampleStateDefaults(&multisample);
    dkCmdBufBindMultisampleState(cb, &multisample);
    DkRasterizerState rasterizer{};
    dkRasterizerStateDefaults(&rasterizer);
    DkColorState color{};
    dkColorStateDefaults(&color);
    DkColorWriteState colorWrite{};
    dkColorWriteStateDefaults(&colorWrite);
    DkDepthStencilState depth{};
    dkDepthStencilStateDefaults(&depth);
    dkCmdBufBindRasterizerState(cb, &rasterizer);
    dkCmdBufBindColorState(cb, &color);
    dkCmdBufBindColorWriteState(cb, &colorWrite);
    dkCmdBufBindDepthStencilState(cb, &depth);
    restore_efb_state(cb);
    invalidate_draw_cache(s);
    s.hasScissor = true;
    s.scissor = DkScissor{0, 0, efbW_, efbH_};
    frameActive_ = true;
    return true;
}

// Make sure the slot has room for a draw, in a new command list if need be.
bool Renderer::reserve(uint32_t uboBytes, uint32_t vtxBytes) {
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!frameActive_) begin_frame();
        Slot& s = slots_[curSlot_];
        if (s.uboUsed + uboBytes <= kUboSize && s.vtxUsed + vtxBytes <= kVtxSize) return true;
        if (!warnedUbo_) {
            warnedUbo_ = true;
            log_printf("render: frame data full (ubo %u, vtx %u): starting a new command list mid-frame\n",
                       (unsigned)s.uboUsed, (unsigned)s.vtxUsed);
        }
        flush_list();
    }
    return false;
}

uint8_t* Renderer::alloc_ubo(uint32_t bytes, DkGpuAddr& addr) {
    Slot& s = slots_[curSlot_];
    const uint32_t offset = kUboOff + s.uboUsed;
    s.uboUsed += (bytes + 255u) & ~255u;
    addr = s.gpu + offset;
    return s.cpu + offset;
}

// The next draw binds everything again.
void Renderer::invalidate_draw_cache(Slot& s) {
    s.hasShaders = false;
    s.hasLayout = false;
    s.boundCull = s.boundBlend = s.boundDepth = kUnbound;
    s.hasScissor = false;
    s.stateUboBound = false;
    s.fogBound = false;
    s.hasStateKey = false;  // the canvas size in the state block may have changed
    s.hasVertexUbo = false;
    s.vertexUboBound = false;
    s.hasTex = false;
}

void Renderer::bind_efb_targets(DkCmdBuf cb) {
    DkImageView const* targets[1] = {&efbColorView_};
    dkCmdBufBindRenderTargets(cb, targets, 1, &efbDepthView_);
}

void Renderer::restore_efb_state(DkCmdBuf cb) {
    bind_efb_targets(cb);
    const DkViewport viewport{0.0f, 0.0f, efbWf_, efbHf_, 0.0f, 1.0f};
    const DkScissor scissor{0, 0, efbW_, efbH_};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    dkCmdBufSetScissors(cb, 0, &scissor, 1);
}

// Plain overwriting, for full-rectangle passes.
void Renderer::bind_copy_states(DkCmdBuf cb) {
    DkRasterizerState rasterizer;
    dkRasterizerStateDefaults(&rasterizer);
    rasterizer.cullMode = DkFace_None;
    DkColorState color;
    dkColorStateDefaults(&color);
    DkColorWriteState colorWrite;
    dkColorWriteStateDefaults(&colorWrite);
    DkDepthStencilState depth;
    dkDepthStencilStateDefaults(&depth);
    depth.depthTestEnable = false;
    depth.depthWriteEnable = false;
    depth.stencilTestEnable = false;
    dkCmdBufBindRasterizerState(cb, &rasterizer);
    dkCmdBufBindColorState(cb, &color);
    dkCmdBufBindColorWriteState(cb, &colorWrite);
    dkCmdBufBindDepthStencilState(cb, &depth);
}

// Every region is filled front to back within a frame, so only the bytes
// written since the previous flush need to leave the CPU cache.
void Renderer::flush_data(Slot& s) {
    const auto flush = [&](uint32_t region, uint32_t& flushed, uint32_t used) {
        if (used <= flushed) return;
        dkMemBlockFlushCpuCache(s.dataMem, region + flushed, used - flushed);
        flushed = used;
    };
    flush(kMapOff, s.mapFlushed, s.dirtyMapEnd);
    flush(kUboOff, s.uboFlushed, s.uboUsed);
    flush(kVtxOff, s.vtxFlushed, s.vtxUsed);
    flush(kStagingOff, s.stagingFlushed, s.stagingUsed);
}

// Make new textures and descriptors visible to the commands that follow.
void Renderer::record_barriers(DkCmdBuf cb) {
    if (texBarrier_) dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    if (descDirty_) dkCmdBufBarrier(cb, DkBarrier_None, DkInvalidateFlags_Descriptors);
    texBarrier_ = descDirty_ = false;
}

void Renderer::submit_chunk() {
    chunkDraws_ = 0;
    if (!frameActive_ || !chunkOn_) return;
    Slot& s = slots_[curSlot_];
    // GPU state carries over between lists on the queue; pending barriers stay
    // flagged and are recorded before the next draw that needs them.
    flush_data(s);
    // End of this chunk's work / start of the next one, so the GPU time
    // between chunks (waiting for the game to produce more) can be subtracted.
    const bool timed = timerMem_ && s.timedStart && s.chunkStamps < kMaxChunkStamps;
    const uint32_t report = kTimerChunks + 2 * s.chunkStamps;
    if (timed) dkCmdBufReportCounter(s.cb, DkCounter_Timestamp, timer_addr(s, report));
    dkQueueSubmitCommands(gpuQueue_, dkCmdBufFinishList(s.cb));
    dkQueueFlush(gpuQueue_);
    if (timed) {
        dkCmdBufReportCounter(s.cb, DkCounter_TimestampPipelineTop, timer_addr(s, report + 1));
        s.chunkStamps++;
    }
}

void Renderer::flush_list() {
    if (!frameActive_) return;
    Slot& s = slots_[curSlot_];
    // The next list (other slot) may sample images or descriptors written here.
    record_barriers(s.cb);
    dkCmdBufSignalFence(s.cb, &s.fence, false);
    flush_data(s);
    dkQueueSubmitCommands(gpuQueue_, dkCmdBufFinishList(s.cb));
    curSlot_ = (curSlot_ + 1) % kFrames;
    frameActive_ = false;
}

bool Renderer::on_clear(const Event& ev) {
    if (!begin_frame()) return false;
    Slot& s = slots_[curSlot_];
    restore_efb_state(s.cb);
    s.hasVertexUbo = false;
    s.vertexUboBound = false;
    s.hasScissor = true;
    s.scissor = DkScissor{0, 0, efbW_, efbH_};
    if (ev.clear_color) {
        marks_ = {.known = true, .base = ev.rgba[3], .box = {1e6f, -1e6f, 1e6f, -1e6f}};
        dkCmdBufClearColorFloat(s.cb, 0, DkColorMask_RGBA, ev.rgba[0] / 255.0f, ev.rgba[1] / 255.0f,
                                ev.rgba[2] / 255.0f, ev.rgba[3] / 255.0f);
    }
    if (ev.clear_depth) dkCmdBufClearDepthStencil(s.cb, true, (float)ev.z / 16777215.0f, 0xFF, 0);
    return true;
}

// Draw the menu or the FPS counter again when something in it has changed.
void Renderer::update_menu() {
    MenuState& menu = menu_state();
    if (menu.save.load(std::memory_order_acquire) && menu.save.exchange(false)) menu_save();
    const uint32_t revision = menu.revision.load(std::memory_order_relaxed);
    const bool big = height_ > 720, isDocked = docked();
    if (revision == overlayRevision_ && big == overlayBig_ && isDocked == overlayDocked_) return;
    overlayBig_ = big;
    overlayDocked_ = isDocked;
    overlayRevision_ = revision;
    const bool open = menu.open.load();
    overlayVisible_ = open || menu.counter.load();
    if (!overlayVisible_) return;
    overlaySmall_ = !open;
    if (overlayPixels_.empty()) overlayPixels_.resize(size_t(kMenuMaxW) * kMenuMaxH * 4);
    overlaySize_ = menu_render(overlayPixels_.data(), open, overlayBig_, overlayDocked_);
    overlayDirty_ = true;
}

// The glowing sprites collected so far.
bool Renderer::draw_glow() {
    if (glow_.empty()) return true;
    const Event& ev = glow_.build();
    return ev.verts.empty() || on_draw(ev);
}

bool Renderer::handle(const Event& ev) {
    bool ok = true;
    if (ev.kind == EventKind::Draw && glow_.take(ev)) return true;
    if (!draw_glow()) return false;
    if (ev.kind == EventKind::Copy || ev.kind == EventKind::Present || ev.kind == EventKind::SaveShot) settle_marks();
    switch (ev.kind) {
        case EventKind::Draw: ok = glow_.take(ev) || on_draw(ev); break;
        case EventKind::Copy: ok = on_copy(ev); break;
        case EventKind::Clear: ok = on_clear(ev); break;
        case EventKind::Present: ok = on_present(ev); break;
        case EventKind::Finish: break;
        case EventKind::SaveShot:
            ok = on_save_shot(*ev.shot);
            ev.shot->finish();
            break;
        case EventKind::LoadShot: ok = on_load_shot(*ev.shot); break;
    }
    if (ok && gpuQueue_ && dkQueueIsInErrorState(gpuQueue_)) {
        log_printf("render: deko3d queue is in an error state\n");
        return false;
    }
    return ok;
}

namespace {

// Switch between 720p and 1080p after a complete frame.
bool follow_display(Renderer& renderer) {
    const int target = renderer.display_target();
    return target == renderer.current_resolution() || (renderer.set_resolution(target) && renderer.resize());
}

// Hands events to the renderer, with a picture in between while the game runs at half rate.
class Player {
public:
    explicit Player(Renderer& renderer) : renderer_(renderer) {}
    bool play(std::vector<Event>& batch);

private:
    bool play_one(const Event& ev);
    bool play_held();
    bool has_time(uint64_t now);

    Renderer& renderer_;
    InBetween between_;
    bool half_ = false;
    uint64_t lastStep_ = 0;             // when the step before this one began
    unsigned late_ = 0, resting_ = 0;  // in steps of 1/30 s
    std::vector<Event> old_;

public:
    std::vector<Event>& old() { return old_; }  // to recycle
};

bool Player::play_one(const Event& ev) {
    g_render_last_kind.store((int)ev.kind, std::memory_order_relaxed);
    const bool present = ev.kind == EventKind::Present && !renderer_.drops(ev);
    const uint64_t start = present ? armGetSystemTick() : 0;
    if (!renderer_.handle(ev)) return false;
    if (ev.kind == EventKind::Present) half_ = ev.half_rate;
    if (!present) return true;
    g_render_presents.fetch_add(1, std::memory_order_relaxed);
    renderer_.note_present(armGetSystemTick() - start);
    return follow_display(renderer_);
}

// The game waits for the renderer, so an extra picture must never slow it down. When
// steps begin to come late there are none for two seconds.
bool Player::has_time(uint64_t now) {
    constexpr uint64_t kLate = 19200ull * 42;  // ticks; two refreshes are 33.4 ms
    const bool late = lastStep_ && now - lastStep_ > kLate;
    lastStep_ = now;
    if (resting_) {
        --resting_;
        return false;
    }
    late_ = late ? late_ + 4 : late_ ? late_ - 1 : 0;
    if (late_ >= 12) {
        late_ = 0;
        resting_ = 60;
        return false;
    }
    return renderer_.has_gpu_time();
}

bool Player::play_held() {
    if (has_time(armGetSystemTick()) && !renderer_.drops(between_.frame().back()))
        if (const auto* middle = between_.build())
            for (const Event* ev : *middle)
                if (!play_one(*ev)) return false;
    for (const Event& ev : between_.frame())
        if (!play_one(ev)) return false;
    between_.advance(old_);
    if (!half_) {
        between_.reset(old_);
        lastStep_ = late_ = resting_ = 0;
        const InBetween::Report r = between_.take_report();
        log_printf("half rate: %u pictures in between, %u jumps, %u draws paired, %u not, %u of %u too far\n", r.pictures,
                   r.jumps, r.paired, r.single, r.far, r.moving);
    }
    return true;
}

bool Player::play(std::vector<Event>& batch) {
    const uint64_t start = armGetSystemTick();
    bool ok = true;
    const size_t count = batch.size();
    for (size_t i = 0; ok && i < count;) {
        if (!half_ && !between_.holding()) {
            ok = play_one(batch[i++]);
            continue;
        }
        i += between_.collect(batch, i);
        if (between_.ready()) ok = play_held();
    }
    g_render_events.fetch_add(unsigned(count), std::memory_order_relaxed);
    renderer_.note_busy(armGetSystemTick() - start);
    return ok;
}

}  // namespace

bool run_renderer(std::shared_ptr<FrameQueue> queue, void (*on_ready)(), void (*on_tick)()) {
    fepor::rt::pin_thread("renderer", 2, -1);
    log_printf("render: creating renderer\n");
    Renderer renderer(queue);
    // Wait until graphics initialization has finished resetting the shared
    // page. Attach before input, audio and guest workers start.
    if (!renderer.create() || !saltynx_prepare()) {
        renderer.destroy();
        return false;
    }
    saltynx_start();
    Input input;
    input.start();
    log_printf("render: settings: internal resolution %s\n", resolution_label(renderer.current_resolution()));
    if (on_ready) on_ready();  // start the guest threads only after the renderer is up
    Player player(renderer);
    std::vector<Event> batch;
    batch.reserve(512);
    bool ok = true;
    while (appletMainLoop() && !queue->stopped() && (!menu_state().quit.load(std::memory_order_relaxed) || state_slots().busy())) {
        bool any = false;
        for (int pass = 0; ok && pass < 4; pass++) {
            queue->take(batch);
            if (batch.empty()) break;
            any = true;
            ok = player.play(batch);
            queue->recycle(batch);  // returns the vertex buffers to the guest side
            if (!player.old().empty()) queue->recycle(player.old());
        }
        if (!ok) break;
        renderer.update_menu();
        if (on_tick) on_tick();
        if (!any) queue->wait(1);
        renderer.poll_stats(false);
    }
    if (menu_state().save.exchange(false)) menu_save();
    input.stop();
    state_slots().finish();
    queue->stop();
    renderer.poll_stats(true);
    renderer.destroy();
    saltynx_stop();
    return ok;
}

}  // namespace fepor_nx
