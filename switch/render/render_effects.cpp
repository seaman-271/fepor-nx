// SPDX-License-Identifier: GPL-2.0-or-later
// Passes over a whole picture: SMAA on the 3D scene, and the CRT filter.
#include <algorithm>
#include <cstring>

#include "draw_call.h"
#include "renderer.h"
#include "smaa_tables.h"

namespace fepor_nx {

namespace {

struct EffectUbo {
    float w, h, invW, invH;
};
struct CrtUbo {
    float w, h, invW, invH;
    float pitch, invPitch;  // of the scanlines, in pixels
    float spread;           // of the light, in pixels
    float fade;             // of the picture towards its edges, in pixels
    float left, top, right, bottom;  // of the picture
    float dark, bright, stripes, blur;  // see crt.frag
};

// Tables wait in the misc block until the GPU copies them.
constexpr uint32_t kMiscArea = 0x22000, kMiscEnds = 0x26000;
static_assert(kMiscArea + kSmaaAreaSize * kSmaaAreaSize * 2 <= kMiscEnds &&
              kMiscEnds + kSmaaEndsW * kSmaaEndsH <= kMiscSize);

void effect_image_specs(uint32_t w, uint32_t h, ImageSpec out[kEffectImages]) {
    constexpr uint32_t kTarget = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    out[0] = {DkImageFormat_RGBA8_Unorm, kTarget, w, h};
    out[1] = {DkImageFormat_RG8_Unorm, kTarget, w, h};
    out[2] = {DkImageFormat_RGBA8_Unorm, kTarget, w, h};
    out[3] = {DkImageFormat_RG8_Unorm, 0, kSmaaAreaSize, kSmaaAreaSize};
    out[4] = {DkImageFormat_R8_Unorm, 0, kSmaaEndsW, kSmaaEndsH};
    out[5] = {DkImageFormat_RGBA8_Unorm, DkImageFlags_UsageRender, w, h};  // plain, to be read back
}

}  // namespace

bool Renderer::create_effects() {
    ImageSpec specs[kEffectImages];
    effect_image_specs(efbW_, efbH_, specs);
    if (!effectPool_.create(device_, image_pool_size(device_, specs, kEffectImages))) return false;
    for (uint32_t i = 0; i < kEffectImages; i++)
        if (!effectPool_.make(device_, specs[i], effects_[i].image, effects_[i].view)) return false;
    return true;
}

void Renderer::upload_effect_tables(DkCmdBuf cb) {
    smaa_area_table(miscCpu_ + kMiscArea);
    smaa_ends_table(miscCpu_ + kMiscEnds);
    const DkCopyBuf area{miscGpu_ + kMiscArea, 0, 0}, ends{miscGpu_ + kMiscEnds, 0, 0};
    const DkImageRect areaRect{0, 0, 0, kSmaaAreaSize, kSmaaAreaSize, 1}, endsRect{0, 0, 0, kSmaaEndsW, kSmaaEndsH, 1};
    dkCmdBufCopyBufferToImage(cb, &area, &effects_[kArea].view, &areaRect, 0);
    dkCmdBufCopyBufferToImage(cb, &ends, &effects_[kEnds].view, &endsRect, 0);
}

// One pass over the top left w x h pixels of the bound targets.
void Renderer::effect_pass(DkCmdBuf cb, const DkShader& fragment, const uint32_t* images, uint32_t count,
                           const void* ubo, uint32_t uboSize, uint32_t w, uint32_t h) {
    DkShader const* shaders[2] = {&vsQuad_, &fragment};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    DkGpuAddr address;
    std::memcpy(alloc_ubo(uboSize, address), ubo, uboSize);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, address, uboSize);
    DkResHandle handles[3];
    for (uint32_t i = 0; i < count; i++) handles[i] = dkMakeTextureHandle(images[i], sampler_id(0, 0, true));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, handles, count);
    const DkViewport viewport{0.f, 0.f, float(w), float(h), 0.f, 1.f};
    const DkScissor scissor{0, 0, w, h};
    dkCmdBufSetViewports(cb, 0, &viewport, 1);
    dkCmdBufSetScissors(cb, 0, &scissor, 1);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
}

// The game draws the 3D scene first and everything flat on top of it: windows,
// text, HP bars. The first flat picture after the scene is the moment to
// smooth it. The flat draws in between (a shade, and the copy of the shadows
// and outlines) have no texture or show an EFB copy.
bool Renderer::ends_scene(const DrawCall& d) const {
    if (scene_.smoothed || scene_.mapDraws < 100 || !d.flat() || !d.ev.used_tex) return false;
    for (int map = 0; map < 8; map++)
        if (d.ev.efb_tex[map] >= 0) return false;
    return true;
}

void Renderer::smooth_scene() {
    if (scene_.smoothed || scene_.mapDraws < 100) return;
    scene_.smoothed = true;
    if (!menu_state().smaa.load(std::memory_order_relaxed) || !reserve(1024, 0)) return;
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;
    const NativeGrid grid = this->grid();
    const uint32_t w = std::min(uint32_t(grid.w), efbW_), h = std::min(uint32_t(grid.h), efbH_);
    const EffectUbo ubo{float(efbW_), float(efbH_), 1.f / float(efbW_), 1.f / float(efbH_)};
    record_barriers(cb);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);

    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView const* first[2] = {&effects_[kEdges].view, &effects_[kPicture].view};
    dkCmdBufBindRenderTargets(cb, first, 2, nullptr);
    DkColorWriteState all;
    dkColorWriteStateDefaults(&all);
    dkCmdBufBindColorWriteState(cb, &all);
    const uint32_t efb = kDescEfb;
    effect_pass(cb, fsSmaaEdges_, &efb, 1, &ubo, sizeof ubo, w, h);

    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    DkImageView const* second[1] = {&effects_[kWeights].view};
    dkCmdBufBindRenderTargets(cb, second, 1, nullptr);
    const uint32_t tables[3] = {kDescEffects + kEdges, kDescEffects + kArea, kDescEffects + kEnds};
    effect_pass(cb, fsSmaaWeights_, tables, 3, &ubo, sizeof ubo, w, h);

    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    DkImageView const* third[1] = {&efbColorView_};
    dkCmdBufBindRenderTargets(cb, third, 1, nullptr);
    // The game keeps data of its own in the alpha channel.
    dkColorWriteStateSetMask(&all, 0, DkColorMask_RGB);
    dkCmdBufBindColorWriteState(cb, &all);
    const uint32_t blend[2] = {kDescEffects + kPicture, kDescEffects + kWeights};
    effect_pass(cb, fsSmaaBlend_, blend, 2, &ubo, sizeof ubo, w, h);

    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    restore_efb_state(cb);
    invalidate_draw_cache(s);
}

// The finished picture is in the picture image. Put it on the screen as a tube shows it.
void Renderer::draw_crt(DkCmdBuf cb, const PresentArea& area, int kind) {
    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    DkImageView screen;
    dkImageViewDefaults(&screen, &swapImg_[swapImage_]);
    DkImageView const* targets[1] = {&screen};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    const float pitch = float(std::max(2u, height_ / 240));
    // The dark edges are those of the picture, or of the screen when borders fill its sides.
    const float w = float(width_), h = float(height_);
    const float left = borderOn_ ? 0.f : area.left, right = borderOn_ ? w : area.left + area.width;
    // A and B, for 720 and 1080 lines. C has none of this.
    static constexpr float kLines[2][2][4] = {{{.42f, .76f, 0.f, .25f}, {.34f, .70f, .07f, .3f}},
                                              {{.22f, .58f, 0.f, .25f}, {.14f, .52f, .13f, .3f}}};
    static constexpr float kDark[4] = {};
    const float* lines = kind == 3 ? kDark : kLines[kind == 2][height_ > 900];
    const CrtUbo ubo{w,     h,           1.f / float(efbW_), 1.f / float(efbH_),
                     pitch, 1.f / pitch, h / 360.f,          h / 32.f,
                     left,  area.top,    right,              area.top + area.height,
                     lines[0], lines[1],  lines[2],           lines[3]};
    const uint32_t picture = kDescEffects + kPicture;
    effect_pass(cb, fsCrt_, &picture, 1, &ubo, sizeof ubo, width_, height_);
}

}  // namespace fepor_nx
