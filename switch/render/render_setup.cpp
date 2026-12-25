// SPDX-License-Identifier: GPL-2.0-or-later
// Device, memory, images, descriptors and swapchain.
#include <algorithm>
#include <cstdio>

#include "renderer.h"

namespace fepor_nx {

using fepor::rt::log_printf;

namespace {

void dk_debug(void*, const char* context, DkResult result, const char* message) {
    log_printf("deko3d: %s (result %d): %s\n", context ? context : "?", (int)result, message ? message : "");
}

// The size of a pool and the images in it come from the same specs, so they
// cannot drift apart.
ImageSpec copy_image_spec(uint32_t w, uint32_t h) {
    return {DkImageFormat_RGBA8_Unorm, DkImageFlags_UsageRender | DkImageFlags_HwCompression, w, h};
}

// EFB colour, EFB depth and a white pixel.
void efb_image_specs(uint32_t w, uint32_t h, ImageSpec out[3]) {
    const uint32_t render = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    // The EFB colour buffer is uncompressed by default. Almost every game
    // draw writes RGB only (alpha_update off, RGBA6 EFB), and a partial channel
    // write on a compressed surface needs a tile read/decompress/recompress,
    // where an uncompressed surface takes it as a plain byte-masked write.
    // settings.ini efbcomp=1 restores the compressed buffer.
    const uint32_t colour = menu_state().efbcomp.load() ? render : (uint32_t)DkImageFlags_UsageRender;
    out[0] = {DkImageFormat_RGBA8_Unorm, colour, w, h};
    // GX has no stencil. Z24X8 keeps the same 24-bit depth without the
    // stencil byte a depth-only write would otherwise have to preserve.
    out[1] = {DkImageFormat_Z24X8, render, w, h};
    out[2] = {DkImageFormat_RGBA8_Unorm, 0, 1, 1};
}

double megabytes(uint64_t bytes) { return (double)bytes / 1048576.0; }

}  // namespace

bool Renderer::create() {
    chunkOn_ = menu_state().chunk.load() != 0;
    specOn_ = menu_state().spec.load() != 0;
    log_printf("submit-v15: %s\n", chunkOn_ ? "EFB work submitted in 128-draw chunks and before the image acquire"
                                            : "end-of-frame submission (chunk=0)");
    if (!create_device() || !create_memory()) return false;

    const bool gpuMap = load_map_shaders();
    fepor::rt::gpuMapEnabled.store(gpuMap);
    log_printf("map transform: %s\n", gpuMap ? "GPU" : "CPU");
    if (!load_shaders()) {
        log_printf("render: shader load failed\n");
        return false;
    }
    log_printf("render: shaders ok (embedded DKSH, no SD shader I/O)\n");
    load_spec_shaders();

    if (!create_efb()) {
        log_printf("render: EFB targets creation failed\n");
        return false;
    }
    if (!create_copies()) {
        log_printf("render: EFB copy targets creation failed\n");
        return false;
    }
    if (!create_effects()) {
        log_printf("render: effect images failed\n");
        return false;
    }
    log_printf("render: EFB ok\n");
    if (!create_overlay_images()) {
        log_printf("render: overlay image failed\n");
        return false;
    }
    if (!create_slots()) return false;
    log_printf("render: frame slots ok\n");
    if (!init_descriptors()) {
        log_printf("render: descriptor setup failed\n");
        return false;
    }
    log_printf("render: descriptors ok\n");
    if (!create_swapchain()) {
        log_printf("render: swapchain creation failed\n");
        return false;
    }
    statTick_ = armGetSystemTick();
    log_printf("render: ready, swapchain %ux%u, EFB %ux%u\n", (unsigned)width_, (unsigned)height_, (unsigned)efbW_,
               (unsigned)efbH_);
    return true;
}

bool Renderer::create_device() {
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = dk_debug;
    dm.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
    log_printf("render: creating device...\n");
    device_ = dkDeviceCreate(&dm);
    if (!device_) {
        log_printf("render: dkDeviceCreate failed\n");
        return false;
    }
    log_printf("render: device ok\n");
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, device_);
    // Z-cull (hierarchical depth culling) off: deko3d 0.5.0 only drops z-cull
    // data when the depth target address changes, and the EFB depth keeps one
    // address for the whole run. The 2D screens draw hundreds of depth-tested
    // GX LEQUAL draws without depth write (z 0.001..0.003) over an opaque layer
    // at z 0.009; hardware reports for deko3d 0.5.0 describe tiles that are
    // wrongly culled (missing 4x8 pixel blocks, flickering) for such draws and
    // turn z-cull off (SwitchWakerHD). Early-Z rejection is all that is given
    // up; the 3D scenes are CPU bound.
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
    gpuQueue_ = dkQueueCreate(&qm);
    if (!gpuQueue_) {
        log_printf("render: dkQueueCreate failed\n");
        return false;
    }
    log_printf("render: queue ok (z-cull off)\n");
    return true;
}

bool Renderer::create_memory() {
    const uint32_t uncached = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    codeMem_ = create_block(device_, kCodeMemSize, uncached | DkMemBlockFlags_Code);
    miscMem_ = create_block(device_, kMiscSize, uncached);
    if (!codeMem_ || !miscMem_) {
        log_printf("render: memory blocks failed\n");
        return false;
    }
    miscGpu_ = dkMemBlockGetGpuAddr(miscMem_);
    miscCpu_ = (uint8_t*)dkMemBlockGetCpuAddr(miscMem_);
    resIndex_ = display_target();
    update_efb_dims();
    const uint32_t efbMem = efb_pool_size(), copyMem = copy_pool_size();
    uint32_t images = kImgMemSize;
    if (texture_pack().files()) {  // larger pictures need more room, if there is any
        const size_t free = free_memory(), keep = size_t(kImgMemSize) + (640u << 20);
        if (free > keep) images += uint32_t(std::min<size_t>((free - keep) / 2, 1024u << 20));
    }
    replacedLimit_ = images - (kImgMemSize / 8) * 5;
    if (!imgPool_.create(device_, images)) {
        log_printf("render: texture image pool failed\n");
        return false;
    }
    if (!efbPool_.create(device_, efbMem) || !copyPool_.create(device_, copyMem)) {
        log_printf("render: EFB image pool failed\n");
        return false;
    }
    log_printf("render: memory blocks ok (%.0f MB data, %.0f MB images, %.0f MB EFB, %.0f MB copies)\n",
               megabytes(uint64_t(kFrames) * kDataSize), megabytes(images), megabytes(efbMem), megabytes(copyMem));
    return true;
}

bool Renderer::create_overlay_images() {
    const ImageSpec menu{DkImageFormat_RGBA8_Unorm, 0, kMenuMaxW, kMenuMaxH};
    const ImageSpec forecast{DkImageFormat_RGBA8_Unorm, 0, kForecastMaxW, kForecastMaxH};
    const ImageSpec border{DkImageFormat_RGBA8_Unorm, 0, kBorderMaxW, kBorderMaxH};
    return overlayPool_.create(device_, 12u << 20) && overlayPool_.make(device_, border, borderImg_, borderView_) &&
           overlayPool_.make(device_, menu, overlayImg_, overlayView_) &&
           overlayPool_.make(device_, forecast, forecastImg_, forecastView_);
}

bool Renderer::create_slots() {
    for (uint32_t i = 0; i < kFrames; i++) {
        Slot& s = slots_[i];
        DkCmdBufMaker maker;
        dkCmdBufMakerDefaults(&maker, device_);
        s.cb = dkCmdBufCreate(&maker);
        s.cmdMem = create_block(device_, kCmdMemSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        s.dataMem = create_block(device_, kDataSize, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
        if (!s.cb || !s.cmdMem || !s.dataMem) {
            log_printf("render: frame slot %u failed\n", (unsigned)i);
            return false;
        }
        s.cpu = (uint8_t*)dkMemBlockGetCpuAddr(s.dataMem);
        s.gpu = dkMemBlockGetGpuAddr(s.dataMem);
    }
    // Frames render without the timing reports too.
    timerMem_ = create_block(device_, kTimerMemSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (timerMem_) {
        timerCpu_ = (const uint8_t*)dkMemBlockGetCpuAddr(timerMem_);
        timerGpu_ = dkMemBlockGetGpuAddr(timerMem_);
    } else {
        log_printf("render: GPU timing block unavailable\n");
    }
    return true;
}

void Renderer::destroy() {
    if (gpuQueue_) dkQueueWaitIdle(gpuQueue_);
    destroy_swapchain();
    for (Slot& s : slots_) {
        if (s.cb) dkCmdBufDestroy(s.cb);
        s.cb = nullptr;
        destroy_block(s.cmdMem);
        destroy_block(s.dataMem);
        for (DkMemBlock& block : s.largeUploads) destroy_block(block);
    }
    destroy_block(timerMem_);
    efbPool_.destroy();
    copyPool_.destroy();
    overlayPool_.destroy();
    effectPool_.destroy();
    imgPool_.destroy();
    destroy_block(miscMem_);
    destroy_block(codeMem_);
    if (gpuQueue_) dkQueueDestroy(gpuQueue_);
    gpuQueue_ = nullptr;
    if (device_) dkDeviceDestroy(device_);
    device_ = nullptr;
}

// The images keep the size for 16:9; a 4:3 picture is in their left part.
void Renderer::set_wide(bool wide) {
    marks_ = {};
    wide_ = wide;
    efbWf_ = (640.0f * grid().w) / 608.0f;
}

void Renderer::update_efb_dims() {
    const NativeGrid grid = native_grid(resIndex_);
    // The viewport is fractional, the allocation rounds up. The visible
    // 608x448 region ends exactly on a physical pixel boundary.
    efbW_ = (640u * grid.w + 607u) / 608u;
    efbH_ = (528u * grid.h + 447u) / 448u;
    efbHf_ = (528.0f * grid.h) / 448.0f;
    set_wide(wide_);
    copyImgW_ = efbW_;
    copyImgH_ = efbH_;
    log_printf("wide: native visible %dx%d, backing %ux%u\n", grid.w, grid.h, efbW_, efbH_);
}

uint32_t Renderer::efb_pool_size() const {
    ImageSpec specs[3];
    efb_image_specs(efbW_, efbH_, specs);
    return image_pool_size(device_, specs, 3);
}

uint32_t Renderer::copy_pool_size() const {
    ImageSpec specs[kCopySlots];
    for (ImageSpec& spec : specs) spec = copy_image_spec(copyImgW_, copyImgH_);
    return image_pool_size(device_, specs, kCopySlots);
}

bool Renderer::create_efb() {
    ImageSpec specs[3];
    efb_image_specs(efbW_, efbH_, specs);
    return efbPool_.make(device_, specs[0], efbColor_, efbColorView_) &&
           efbPool_.make(device_, specs[1], efbDepth_, efbDepthView_) &&
           efbPool_.make(device_, specs[2], whiteImg_, whiteView_);
}

// A copy image is as large as the EFB, one texel per pixel. A resolution
// change makes new ones and tells the sink to forget the old copy ids.
bool Renderer::create_copies() {
    const ImageSpec spec = copy_image_spec(copyImgW_, copyImgH_);
    for (CopyImage& copy : copyImages_) {
        if (!copyPool_.make(device_, spec, copy.image, copy.view)) return false;
        copy.w = copyImgW_;
        copy.h = copyImgH_;
        copy.id = -1;
    }
    return true;
}

bool Renderer::init_descriptors() {
    constexpr uint32_t kListSize = 64 * 1024;
    DkMemBlock listMem = create_block(device_, kListSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    DkCmdBufMaker maker;
    dkCmdBufMakerDefaults(&maker, device_);
    DkCmdBuf cb = dkCmdBufCreate(&maker);
    if (!listMem || !cb) {
        destroy_block(listMem);
        if (cb) dkCmdBufDestroy(cb);
        return false;
    }
    dkCmdBufAddMemory(cb, listMem, 0, kListSize);

    // The white image gets its pixel from the misc block.
    const uint32_t white = 0xFFFFFFFFu;
    std::memcpy(miscCpu_ + kMiscWhite, &white, 4);
    const DkCopyBuf src{miscGpu_ + kMiscWhite, 0, 0};
    const DkImageRect rect{0, 0, 0, 1, 1, 1};
    dkCmdBufCopyBufferToImage(cb, &src, &whiteView_, &rect, 0);

    const auto put_image = [&](uint32_t id, const DkImageView& view) {
        DkImageDescriptor desc;
        dkImageDescriptorInitialize(&desc, &view, false, false);
        dkCmdBufPushData(cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    };
    put_image(kDescWhite, whiteView_);
    put_image(kDescEfb, efbColorView_);
    for (uint32_t i = 0; i < kCopySlots; i++) put_image(kDescCopyBase + i, copyImages_[i].view);
    put_image(kDescOverlay, overlayView_);
    put_image(kDescForecast, forecastView_);
    put_image(kDescBorder, borderView_);
    upload_effect_tables(cb);
    for (uint32_t i = 0; i < kEffectImages; i++) put_image(kDescEffects + i, effects_[i].view);

    static constexpr DkWrapMode kWrapModes[3] = {DkWrapMode_ClampToEdge, DkWrapMode_Repeat, DkWrapMode_MirroredRepeat};
    static constexpr DkMipFilter kMipFilters[3] = {DkMipFilter_None, DkMipFilter_Nearest, DkMipFilter_Linear};
    static constexpr float kAnisotropy[kAnisotropyModes] = {1.f, 2.f, 4.f, 8.f, 16.f};
    for (int wrapS = 0; wrapS < 3; wrapS++)
        for (int wrapT = 0; wrapT < 3; wrapT++)
            for (int linear = 0; linear < 2; linear++)
                for (uint32_t kind = 0; kind < 1 + 2 * kAnisotropyModes; kind++) {
                    const uint32_t mip = kind ? 1 + (kind - 1) % 2 : 0, anisotropy = kind ? (kind - 1) / 2 : 0;
                    DkSampler sampler;
                    dkSamplerDefaults(&sampler);
                    sampler.minFilter = sampler.magFilter = linear ? DkFilter_Linear : DkFilter_Nearest;
                    sampler.mipFilter = kMipFilters[mip];
                    sampler.wrapMode[0] = kWrapModes[wrapS];
                    sampler.wrapMode[1] = kWrapModes[wrapT];
                    sampler.wrapMode[2] = DkWrapMode_Repeat;
                    if (linear) sampler.maxAnisotropy = kAnisotropy[anisotropy];
                    DkSamplerDescriptor desc;
                    dkSamplerDescriptorInitialize(&desc, &sampler);
                    const uint32_t id = sampler_id(wrapS, wrapT, linear != 0, mip, anisotropy);
                    dkCmdBufPushData(cb, miscGpu_ + kMiscSamplerSet + id * kDescSize, &desc, kDescSize);
                }
    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    dkCmdBufBarrier(cb, DkBarrier_None, DkInvalidateFlags_Descriptors);
    dkQueueSubmitCommands(gpuQueue_, dkCmdBufFinishList(cb));
    dkQueueWaitIdle(gpuQueue_);
    dkCmdBufDestroy(cb);
    destroy_block(listMem);
    return true;
}

bool Renderer::create_swapchain() {
    NWindow* const window = nwindowGetDefault();
    const NativeGrid output = native_grid(resIndex_);
    width_ = output.w;
    height_ = output.h;
    if (R_FAILED(nwindowSetDimensions(window, width_, height_))) {
        log_printf("render: nwindowSetDimensions(%ux%u) failed\n", (unsigned)width_, (unsigned)height_);
    }
    u32 windowW = 0, windowH = 0;
    if (R_SUCCEEDED(nwindowGetDimensions(window, &windowW, &windowH)) && windowW && windowH) {
        width_ = windowW;
        height_ = windowH;
    }
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, device_);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = width_;
    lm.dimensions[1] = height_;
    lm.dimensions[2] = 1;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    const uint32_t stride = (size + align - 1) & ~(align - 1);
    swapMem_ = create_block(device_, stride * kSwapImages, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    if (!swapMem_) return false;
    DkImage const* images[kSwapImages];
    for (uint32_t i = 0; i < kSwapImages; i++) {
        dkImageInitialize(&swapImg_[i], &layout, swapMem_, i * stride);
        images[i] = &swapImg_[i];
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, device_, window, images, kSwapImages);
    swapchain_ = dkSwapchainCreate(&sm);
    if (!swapchain_) destroy_block(swapMem_);
    return swapchain_ != nullptr;
}

void Renderer::destroy_swapchain() {
    if (gpuQueue_) dkQueueWaitIdle(gpuQueue_);
    if (swapchain_) dkSwapchainDestroy(swapchain_);
    swapchain_ = nullptr;
    destroy_block(swapMem_);
    frameActive_ = false;
}

bool Renderer::resize() {
    marks_ = {};
    if (!device_ || !gpuQueue_) return false;
    destroy_swapchain();
    const bool ok = create_swapchain();
    log_printf("render: operation mode changed, swapchain %ux%u %s\n", (unsigned)width_, (unsigned)height_,
               ok ? "ok" : "FAILED");
    return ok;
}

bool Renderer::set_resolution(int index) {
    marks_ = {};
    if (!device_ || !gpuQueue_) return false;
    if (index < 0 || index > 2) return false;
    if (index == resIndex_) return true;
    dkQueueWaitIdle(gpuQueue_);
    for (Slot& s : slots_) dkFenceWait(&s.fence, -1);
    frameActive_ = false;
    efbPool_.destroy();
    copyPool_.destroy();
    effectPool_.destroy();
    resIndex_ = index;
    update_efb_dims();
    if (!efbPool_.create(device_, efb_pool_size()) || !create_efb() || !copyPool_.create(device_, copy_pool_size()) ||
        !create_copies() || !create_effects()) {
        log_printf("render: internal resolution change failed\n");
        return false;
    }
    if (!init_descriptors()) {
        log_printf("render: internal resolution descriptors failed\n");
        return false;
    }
    // Copy images were recreated: tell the sink to drop old EFB copy ids.
    if (queue_) queue_->bump_efb_epoch();
    for (Slot& s : slots_) invalidate_draw_cache(s);
    log_printf("render: internal resolution %s, EFB %ux%u\n", resolution_label(resIndex_), (unsigned)efbW_,
               (unsigned)efbH_);
    return true;
}

}  // namespace fepor_nx
