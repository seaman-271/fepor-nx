// SPDX-License-Identifier: GPL-2.0-or-later
// Copies out of the guest's framebuffer (EFB), and showing a finished frame.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "render_dk.h"
#include "renderer.h"
#include "saltynx.h"

namespace fepor_nx {

using fepor::rt::log_printf;

namespace {

struct CopyUbo {
    int32_t x, y;
    int32_t opaque;  // the copy has no alpha channel
    int32_t unused;
};
struct PresentUbo {
    float src[4];  // EFB pixels: x, y, width, height
    float dst[4];  // screen pixels
};
struct OverlayUbo {
    float x, y;
    float transparency;
    float fade;  // towards black
    float mirror;  // 1: from right to left
    float unused[3];
};

constexpr float kScreenAspect = 16.0f / 9.0f;

}  // namespace

bool Renderer::on_copy(const Event& ev) {
    CopyImage& copy = copyImages_[ev.copy_id % (int64_t)kCopySlots];
    const NativeGrid grid = this->grid();
    const int x = (int)ev.x, y = (int)ev.y;
    const int left = std::clamp(grid.x(x), 0, (int)efbW_ - 1);
    const int top = std::clamp(grid.y(y), 0, (int)efbH_ - 1);
    const int right = std::clamp(grid.x(x + (int)ev.w), 0, (int)efbW_);
    const int bottom = std::clamp(grid.y(y + (int)ev.h), 0, (int)efbH_);
    copy.w = (uint32_t)std::max(1, right - left);
    copy.h = (uint32_t)std::max(1, bottom - top);
    copy.guestX = float(x);
    copy.guestY = float(y);
    copy.guestW = float(ev.w);
    copy.guestH = float(ev.h);
    copy.id = ev.copy_id;
    copy.marks = marks_.box;
    copy.marksKnown = marks_.known;
    if (left >= right || top >= bottom) return true;  // nothing to copy
    if (!reserve(256, 0)) return true;
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;
    // Do not overwrite a copy image that earlier draws may still sample, and
    // make the EFB writes (possibly from the previous frame's command list)
    // visible: the full barrier ends the gpfifo entry so nothing after it can
    // start before the earlier draws have finished.
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView const* targets[1] = {&copy.view};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    const CopyUbo ubo{left, top, ev.format == kGxRgb565 ? 1 : 0, 0};
    DkGpuAddr uboAddr;
    std::memcpy(alloc_ubo(sizeof ubo, uboAddr), &ubo, sizeof ubo);
    DkShader const* shaders[2] = {&vsQuad_, &fsCopy_};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, uboAddr, sizeof ubo);
    const DkResHandle efb = dkMakeTextureHandle(kDescEfb, sampler_id(0, 0, false));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &efb, 1);
    const DkViewport viewport{0.0f, 0.0f, (float)copy.w, (float)copy.h, 0.0f, 1.0f};
    const DkScissor scissor{0, 0, copy.w, copy.h};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    dkCmdBufSetScissors(cb, 0, &scissor, 1);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    restore_efb_state(cb);
    invalidate_draw_cache(s);
    stats_.copies++;
    return true;
}

void Renderer::log_scene(bool movie, bool dialogue, bool battle) {
    static unsigned statsReports = 0, battleReports = 0, lastLayout = 0;
    static bool talkShown = false;
    const Scene& scene = scene_;
    const bool stats = scene.outline && !scene.mapDraws && !scene.multiStageDraws && scene.pictureEdges == 15;
    if (stats && (!statsShown_ || statsReports < 4)) {
        log_printf("unit layout: full width, %u face tiles\n", scene.faceTiles);
        ++statsReports;
    }
    const bool fillScreen = menu_state().movie.load(std::memory_order_relaxed) != 0;
    const unsigned layout = movie ? (fillScreen ? 0 : 1) : dialogue ? 2 : 0;
    if (layout != lastLayout)
        log_printf("layout: %s\n", movie ? "THP clean edges" : dialogue ? "dialogue centered" : "full width");
    lastLayout = layout;
    const bool moved = scene.movedLeft || scene.movedRight;
    if (battle != battleShown_ || (battleShown_ && battleReports < 4 && moved)) {
        log_printf("wide HUD: battle %u -> %u packed %u multi %u left %u right %u atlas %u\n", unsigned(battleShown_),
                   unsigned(battle), scene.mapDraws, scene.multiStageDraws, scene.movedLeft, scene.movedRight,
                   scene.clampedCells);
        if (battleShown_ && moved) ++battleReports;
    }
    if ((scene.windowCount != 0) != windowsShown_)
        log_printf("map windows: %s\n", scene.windowCount ? "at the sides" : "off");
    const bool talk = scene.talkLeft || scene.talkRight;
    if (talk != talkShown)
        log_printf("talk boxes: %s (moved %llu cells, grown %llu tiles)\n", talk ? "anchored to sides" : "off",
                   (unsigned long long)talkQuads_, (unsigned long long)grownTiles_);
    talkShown = talk;
}

// The game frame is complete: draw conclusions from what it showed, and start
// the next scene. Returns true when the picture is 4:3 and its sides, which a
// 4:3 screen never showed, must be black.
bool Renderer::finish_scene() {
    note_room();
    const Scene& scene = scene_;
    const bool only2d = !scene.mapDraws && !scene.multiStageDraws;
    const bool fullPicture = only2d && scene.pictureEdges == 15;
    const bool movie = scene.movie;
    // The stats screen has the edges of a dialogue backdrop too, but it also
    // draws an outline, and it does fill the wide picture.
    const bool dialogue = wide_ && !movie && !scene.outline && !scene.base && fullPicture;
    const bool battle = scene.battleHud;
    log_scene(movie, dialogue, battle);

    // The forecast shows with the HP bars, in a battle or a fight on the map.
    // It is out for good once the experience bar has come in; the next fight
    // brings it back.
    const bool fight = !battle && scene.fightAlpha > 0.f;
    if (!battle && (battleShown_ || (fightShown_ && !fight))) fepor::rt::forecast_done();
    if (!battle) expShown_ = 0.f;
    expShown_ = std::max(expShown_, std::min(scene.expAlpha, 1.f));
    update_forecast((fight ? scene.fightAlpha : scene.hudAlpha) * (1.f - expShown_) * (1.f - std::min(scene.talkAlpha, 1.f)));
    forecastFade_ = scene.hudFade;

    update_border(dialogue, scene.dialogueBox, scene.black);

    statsShown_ = scene.outline && fullPicture;
    baseShown_ = scene.base;
    prepareShown_ = scene.shade && (scene.mapBar || prepareShown_);  // the trade screen has no bar
    baseWindowCount_ = baseShown_ || prepareShown_ ? scene.windowCount : 0;
    std::copy_n(scene.windows, baseWindowCount_, baseWindows_);
    battleShown_ = battle;
    fightShown_ = fight;
    space_captions();
    windowsShown_ = scene.windowCount != 0;
    itemsShown_ = false;
    triangleTop_ = kGuestHeight;
    for (uint32_t i = 0; i < scene.windowCount; ++i) {
        const SideWindow& window = scene.windows[i];
        itemsShown_ |= window.kind == WindowKind::List && window.shift < 0.f;
        if (window.kind == WindowKind::Triangle) triangleTop_ = window.area.top;
    }
    panelFrame_ ^= 1u;
    panelCount_[panelFrame_] = 0;
    scene_ = Scene{};
    if (!wide_) return false;  // nothing is drawn at its sides
    return movie ? menu_state().movie.load(std::memory_order_relaxed) == 0 : dialogue;
}

// Integer source rectangle and an equally sized centred viewport: at 720p and
// 1080p nothing is scaled.
Renderer::PresentArea Renderer::present_area(const Event& ev, bool blackSides) const {
    const uint32_t screenW = fepor::rt::kEfbW, screenH = fepor::rt::kEfbH;
    const uint32_t gx = std::min<uint32_t>(ev.x, screenW - 1);
    const uint32_t gy = std::min<uint32_t>(ev.y, screenH - 1);
    const uint32_t gw = std::min<uint32_t>(std::max<uint32_t>(ev.w, 1), screenW - gx);
    const uint32_t gh = std::min<uint32_t>(std::max<uint32_t>(ev.h, 1), screenH - gy);
    const NativeGrid grid = this->grid();
    const bool crop = blackSides && gx == 0 && gy == 0 && gw == 608 && gh == 448;

    PresentArea area;
    area.x = crop ? grid.x(int(kNarrowLeft)) : grid.x(gx);
    area.y = grid.y(gy);
    area.w = (crop ? grid.x(int(kNarrowRight)) : grid.x(gx + gw)) - area.x;
    area.h = grid.y(gy + gh) - area.y;
    area.fullWidth = grid.x(gx + gw) - grid.x(gx);
    const float screenWidth = float(width_), screenHeight = float(height_);
    const float aspect = wide_ ? kScreenAspect : 4.0f / 3.0f;
    const float width = std::min(screenWidth, screenHeight * aspect);
    area.width = crop ? std::round(width * float(area.w) / float(grid.w)) : width;
    area.height = std::min(screenHeight, screenWidth / aspect);
    area.left = (screenWidth - area.width) * 0.5f;
    area.top = (screenHeight - area.height) * 0.5f;
    return area;
}

void Renderer::draw_picture(Slot& s, const PresentArea& area, bool crt) {
    DkCmdBuf cb = s.cb;
    // End of the EFB work for this frame.
    if (timerMem_) dkCmdBufReportCounter(cb, DkCounter_Timestamp, timer_addr(s, 1));
    // Make the EFB draws visible to the present shader (they may be in the
    // previous frame's command list, so use the full barrier).
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView screen;
    dkImageViewDefaults(&screen, crt ? &effects_[kPicture].image : &swapImg_[swapImage_]);
    const DkScissor full{0, 0, width_, height_};
    dkCmdBufSetScissors(cb, 0, &full, 1);
    DkImageView const* targets[1] = {&screen};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    const bool covered = area.width == float(width_) && area.height == float(height_);
    if (!covered) dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);

    DkShader const* shaders[2] = {&vsQuad_, &fsPresent_};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    const PresentUbo ubo{{(float)area.x, (float)area.y, (float)area.w, (float)area.h},
                         {area.left, area.top, area.width, area.height}};
    DkGpuAddr uboAddr;
    std::memcpy(alloc_ubo(sizeof ubo, uboAddr), &ubo, sizeof ubo);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, uboAddr, sizeof ubo);
    const DkResHandle efb = dkMakeTextureHandle(kDescEfb, sampler_id(0, 0, true));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &efb, 1);
    const DkViewport viewport{area.left, area.top, area.width, area.height, 0.0f, 1.0f};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
}

bool Renderer::on_present(const Event& ev) {
    const bool ok = show_frame(ev);
    if (ev.wide != wide_) set_wide(ev.wide);  // the menu changed it: from the next frame on
    return ok;
}

bool Renderer::show_frame(const Event& ev) {
    if (frameActive_) smooth_scene();  // a scene without anything flat on it
    const bool movie = scene_.movie;
    const bool blackSides = finish_scene();
    const bool stale = drops(ev);
    const bool drain = !ev.omit_swap && !movie && !menu_state().open.load() && swapDrain_.skip();
    if ((stale || drain) && !ev.keep_picture) {
        // A stale frame: do its EFB work, copies included, but neither draw it
        // to the screen nor wait for the display.
        flush_list();
        dkQueueFlush(gpuQueue_);
        ++(drain ? drainedSwaps_ : omittedSwaps_);
        gameFrameOpen_ = false;
        return true;
    }
    if (!begin_frame()) return false;
    if (!reserve(8192, 0)) return true;
    Slot& s = slots_[curSlot_];
    const PresentArea area = present_area(ev, blackSides);

    // dkQueueAcquireImage queues a GPU wait for the display to release an
    // image. Submit the frame's EFB work first so only the present pass waits
    // for it and not the whole frame's rendering.
    submit_chunk();
    g_render_phase.store(2, std::memory_order_relaxed);
    const uint64_t acquireStart = armGetSystemTick();
    const int image = dkQueueAcquireImage(gpuQueue_, swapchain_);
    const uint64_t acquireTicks = armGetSystemTick() - acquireStart;
    stats_.vsyncTicks += acquireTicks;
    constexpr uint64_t kWaitNs = 3000000;
    displayBehind_ = armTicksToNs(acquireTicks) >= kWaitNs || gpuDisplayWaitNs_ >= kWaitNs;
    fepor::rt::display_level(swapDrain_.waited(acquireTicks, gpuDisplayWaitNs_), fepor::rt::now_ns());
    g_render_phase.store(0, std::memory_order_relaxed);
    if (image < 0 || image >= (int)kSwapImages) {
        log_printf("render: dkQueueAcquireImage failed (%d)\n", image);
        return false;
    }
    swapImage_ = image;
    const int crt = (docked() ? menu_state().crtDock : menu_state().crtHand).load(std::memory_order_relaxed);
    if (ev.keep_picture) {
        draw_picture(s, area, true);
        draw_overlays(s.cb);
        keep_picture(s.cb);
    }
    draw_picture(s, area, crt != 0);
    draw_overlays(s.cb);
    if (crt) draw_crt(s.cb, area, crt);
    draw_menu(s.cb);

    // The present draw reads the EFB. Order those reads before the next list's
    // EFB writes: the steady unit window uploads no textures and posts its only
    // copy mid-frame, so nothing else orders them, and the next frame's first
    // draws could overwrite the EFB while the present still samples it (the
    // window then flickers between the real picture and a partly rewritten one).
    dkCmdBufBarrier(s.cb, DkBarrier_Full, DkInvalidateFlags_Image);
    if (timerMem_) dkCmdBufReportCounter(s.cb, DkCounter_Timestamp, timer_addr(s, 2));
    s.timedPresent = timerMem_ != nullptr;
    gameFrameOpen_ = false;
    dkCmdBufSignalFence(s.cb, &s.fence, false);
    flush_data(s);
    dkQueueSubmitCommands(gpuQueue_, dkCmdBufFinishList(s.cb));
    g_render_phase.store(3, std::memory_order_relaxed);
    dkQueuePresentImage(gpuQueue_, swapchain_, image);
    g_render_phase.store(0, std::memory_order_relaxed);
    saltynx_present(area.fullWidth, area.h);  // does nothing without SaltyNX
    frameActive_ = false;
    curSlot_ = (curSlot_ + 1) % kFrames;
    stats_.presents++;
    if (!loggedFirst_)
        log_printf("render: first frame presented (%ux%u at %u,%u)\n", (unsigned)ev.w, (unsigned)ev.h, (unsigned)ev.x,
                   (unsigned)ev.y);
    loggedFirst_ = true;
    return true;
}

// Compose the panel when the HP bars appear. Its numbers stay for the whole fight.
void Renderer::update_forecast(float alpha) {
    const bool show = alpha > 0.004f && forecast_ready();
    if (show) {
        fepor::rt::Forecast now = forecast_;
        if (!forecastOn_) {
            if (!fepor::rt::forecast(now)) return;
            log_printf("forecast: left hit %u dmg %u crit %u%s, right hit %u dmg %u crit %u%s\n", now.left.hit,
                       now.left.damage, now.left.crit, now.left.strikes ? "" : " (cannot strike)", now.right.hit,
                       now.right.damage, now.right.crit, now.right.strikes ? "" : " (cannot strike)");
        }
        if (forecastPixels_.empty() || !(now == forecast_) || forecastHeight_ != height_) {
            forecastPixels_.resize(size_t(kForecastMaxW) * kForecastMaxH * 4);
            forecastSize_ = forecast_render(forecastPixels_.data(), height_, now);
            forecast_ = now;
            forecastHeight_ = height_;
            forecastDirty_ = true;
        }
        const float gap = 11.f * height_ / 720.f;
        const float top = hudBelow_ ? float(height_) - float(forecastSize_.h) - 2.f * gap : hudTop_ * height_ / 448.f + gap;
        forecastY_ = uint32_t(std::max(0L, std::lround(top)));
    }
    forecastOn_ = show;
    forecastAlpha_ = std::min(alpha, 1.f);
}

void Renderer::update_border(bool show, bool dialogueBox, float fade) {
    borderOn_ = show && border_ready() && menu_state().border.load(std::memory_order_relaxed);
    if (!borderOn_) return;
    borderFade_ = fade;
    if (borderW_ && borderH_ == height_ && borderBox_ == dialogueBox) return;
    borderPixels_.resize(size_t(kBorderMaxW) * kBorderMaxH * 4);
    borderW_ = (uint32_t)border_render(borderPixels_.data(), (int)height_, dialogueBox);
    borderH_ = height_;
    borderBox_ = dialogueBox;
    borderDirty_ = true;
}

struct Renderer::Overlay {
    const DkImageView& view;
    uint32_t desc;
    const std::vector<uint8_t>& pixels;
    uint32_t w, h, x, y;  // one image pixel is one screen pixel
    float alpha = 1.f, fade = 0.f;
    bool mirror = false;
};

void Renderer::draw_overlays(DkCmdBuf cb) {
    if (borderOn_)
        for (const bool right : {false, true})
            draw_overlay(cb,
                         {borderView_, kDescBorder, borderPixels_, borderW_, std::min(borderH_, uint32_t(kBorderMaxH)),
                          right ? width_ - borderW_ : 0, 0, 1.f, borderFade_, right},
                         borderDirty_);
    if (forecastOn_ && menu_state().forecast.load(std::memory_order_relaxed)) {
        const uint32_t w = forecastSize_.w, h = forecastSize_.h;
        draw_overlay(cb,
                     {forecastView_, kDescForecast, forecastPixels_, w, h, (width_ - w) / 2, forecastY_, forecastAlpha_,
                      forecastFade_},
                     forecastDirty_);
    }
}

// The settings menu and the FPS counter, over everything else.
void Renderer::draw_menu(DkCmdBuf cb) {
    if (overlayVisible_ && !overlayPixels_.empty()) {
        const uint32_t w = overlaySize_.w, h = overlaySize_.h;
        const uint32_t margin = height_ / 60;
        const uint32_t x = overlaySmall_ ? margin : (width_ - w) / 2, y = overlaySmall_ ? margin : (height_ - h) / 2;
        draw_overlay(cb, {overlayView_, kDescOverlay, overlayPixels_, w, h, x, y}, overlayDirty_);
    }
}

void Renderer::draw_overlay(DkCmdBuf cb, const Overlay& o, bool& dirty) {
    Slot& s = slots_[curSlot_];
    const size_t bytes = size_t(o.w) * o.h * 4;
    const uint32_t staging = (s.stagingUsed + 63u) & ~63u;
    if (dirty && staging + bytes <= kStagingSize) {
        std::memcpy(s.cpu + kStagingOff + staging, o.pixels.data(), bytes);
        s.stagingUsed = (uint32_t)(staging + bytes);
        const DkCopyBuf src{s.gpu + kStagingOff + staging, 0, 0};
        const DkImageRect rect{0, 0, 0, o.w, o.h, 1};
        dkCmdBufCopyBufferToImage(cb, &src, &o.view, &rect, 0);
        dirty = false;
    }
    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    const DkViewport viewport{float(o.x), float(o.y), float(o.w), float(o.h), 0.f, 1.f};
    const DkScissor scissor{o.x, o.y, o.w, o.h};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    dkCmdBufSetScissors(cb, 0, &scissor, 1);
    DkShader const* shaders[2] = {&vsQuad_, &fsOverlay_};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    const OverlayUbo ubo{o.mirror ? float(o.x + o.w) : float(o.x), float(o.y), 1.f - o.alpha, o.fade,
                         o.mirror ? 1.f : 0.f, {}};
    DkGpuAddr uboAddr;
    std::memcpy(alloc_ubo(sizeof ubo, uboAddr), &ubo, sizeof ubo);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, uboAddr, sizeof ubo);
    const DkResHandle image = dkMakeTextureHandle(o.desc, sampler_id(0, 0, false));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &image, 1);
    DkColorState color{};
    dkColorStateDefaults(&color);
    color.blendEnableMask = 1;
    dkCmdBufBindColorState(cb, &color);
    DkBlendState blend{};
    dkBlendStateDefaults(&blend);
    dkBlendStateSetOps(&blend, DkBlendOp_Add, DkBlendOp_Add);
    dkBlendStateSetFactors(&blend, DkBlendFactor_SrcAlpha, DkBlendFactor_InvSrcAlpha, DkBlendFactor_One,
                           DkBlendFactor_InvSrcAlpha);
    dkCmdBufBindBlendState(cb, 0, &blend);
    DkColorWriteState colorWrite{};
    dkColorWriteStateDefaults(&colorWrite);
    dkColorWriteStateSetMask(&colorWrite, 0, DkColorMask_RGBA);
    dkCmdBufBindColorWriteState(cb, &colorWrite);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
}

}  // namespace fepor_nx
