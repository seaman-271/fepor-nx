// SPDX-License-Identifier: GPL-2.0-or-later
// Pictures for save states: reading the EFB copies and the last screen back from the
// GPU, and putting copies in. Runs only while a state is saved or loaded.
#include <algorithm>
#include <cstring>

#include "render_dk.h"
#include "renderer.h"

namespace fepor_nx {

using fepor::rt::log_printf;
using fepor::rt::StatePicture;
using fepor::rt::StateShot;

namespace {

struct CopyUbo {  // efb_copy.frag
    int32_t x, y, opaque, unused;
};

uint32_t aligned(uint32_t bytes) { return (bytes + 255u) & ~255u; }

/// Memory that both sides use once. deko3d writes the CPU cache back but does not
/// discard it, so that is done here.
struct Transfer {
    DkMemBlock mem = nullptr;
    uint8_t* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;

    Transfer(DkDevice device, uint32_t bytes) : size((bytes + 4095u) & ~4095u) {
        if (!bytes) return;
        mem = create_block(device, size, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached);
        if (!mem) return;
        cpu = (uint8_t*)dkMemBlockGetCpuAddr(mem);
        gpu = dkMemBlockGetGpuAddr(mem);
        sync();
    }
    ~Transfer() { destroy_block(mem); }
    void sync() { armDCacheFlush(cpu, size); }
};

/// The picture in another size, for a state from the other resolution.
void resample(const StatePicture& from, uint32_t w, uint32_t h, uint8_t* out) {
    for (uint32_t y = 0; y < h; y++) {
        const float fy = std::clamp((y + 0.5f) * from.h / h - 0.5f, 0.f, float(from.h - 1));
        const uint32_t y0 = uint32_t(fy), y1 = std::min(y0 + 1, from.h - 1);
        const int wy = int((fy - y0) * 256.f);
        for (uint32_t x = 0; x < w; x++, out += 4) {
            const float fx = std::clamp((x + 0.5f) * from.w / w - 0.5f, 0.f, float(from.w - 1));
            const uint32_t x0 = uint32_t(fx), x1 = std::min(x0 + 1, from.w - 1);
            const int wx = int((fx - x0) * 256.f);
            const uint8_t* rows[2] = {&from.rgba[size_t(y0) * from.w * 4], &from.rgba[size_t(y1) * from.w * 4]};
            for (int k = 0; k < 4; k++) {
                const int a = rows[0][x0 * 4 + k] * (256 - wx) + rows[0][x1 * 4 + k] * wx;
                const int b = rows[1][x0 * 4 + k] * (256 - wx) + rows[1][x1 * 4 + k] * wx;
                out[k] = uint8_t((a * (256 - wy) + b * wy) >> 16);
            }
        }
    }
}

}  // namespace

// Pixel for pixel from the image `desc` into `target`.
void Renderer::plain_copy(DkCmdBuf cb, uint32_t desc, const DkImageView& target, uint32_t w, uint32_t h) {
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView const* targets[1] = {&target};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    const CopyUbo ubo{};
    effect_pass(cb, fsCopy_, &desc, 1, &ubo, sizeof ubo, w, h);
}

// The finished picture is in the picture image; the next frame overwrites that.
void Renderer::keep_picture(DkCmdBuf cb) {
    shotW_ = std::min(width_, efbW_);
    shotH_ = std::min(height_, efbH_);
    plain_copy(cb, kDescEffects + kPicture, effects_[kShot].view, shotW_, shotH_);
}

bool Renderer::on_save_shot(StateShot& shot) {
    struct Part {
        StatePicture* picture;
        uint32_t offset;
        int64_t copy;  // -1: the screen, already in the helper image
    };
    std::vector<Part> parts;
    uint32_t bytes = 0;
    const auto add = [&](StatePicture& p, uint32_t w, uint32_t h, int64_t copy) {
        p.w = w;
        p.h = h;
        parts.push_back({&p, bytes, copy});
        bytes += aligned(w * h * 4);
    };
    if (shotW_) add(shot.screen, shotW_, shotH_, -1);
    for (StateShot::Copy& c : shot.copies) {
        const CopyImage& image = copyImages_[c.id % int64_t(kCopySlots)];
        if (image.id != c.id) continue;
        c.guestX = image.guestX;
        c.guestY = image.guestY;
        c.guestW = image.guestW;
        c.guestH = image.guestH;
        add(c.picture, image.w, image.h, c.id);
    }
    const uint64_t start = armGetSystemTick();
    Transfer memory(device_, bytes);
    if (memory.cpu && reserve(256 * uint32_t(parts.size()), 0)) {
        const DkCmdBuf cb = slots_[curSlot_].cb;
        const DkImageView& staging = effects_[kShot].view;
        for (const Part& part : parts) {
            const uint32_t w = part.picture->w, h = part.picture->h;
            if (part.copy >= 0) plain_copy(cb, kDescCopyBase + uint32_t(part.copy % int64_t(kCopySlots)), staging, w, h);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
            const DkImageRect rect{0, 0, 0, w, h, 1};
            const DkCopyBuf to{memory.gpu + part.offset, 0, 0};
            dkCmdBufCopyImageToBuffer(cb, &staging, &rect, &to, 0);
        }
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        flush_list();
        dkQueueWaitIdle(gpuQueue_);
        memory.sync();
        for (const Part& part : parts) {
            const uint8_t* p = memory.cpu + part.offset;
            part.picture->rgba.assign(p, p + size_t(part.picture->w) * part.picture->h * 4);
        }
        log_printf("state: %u pictures read in %.1f ms\n", unsigned(parts.size()),
                   double(armTicksToNs(armGetSystemTick() - start)) / 1e6);
    } else if (bytes) {
        log_printf("state: no memory for %u pictures\n", unsigned(parts.size()));
    }
    shotW_ = shotH_ = 0;
    return true;
}

bool Renderer::on_load_shot(StateShot& shot) {
    marks_ = {};
    forecastOn_ = false;  // look at the numbers again
    const NativeGrid grid = this->grid();
    for (StateShot::Copy& c : shot.copies) {
        if (c.picture.rgba.empty()) continue;
        CopyImage& image = copyImages_[c.id % int64_t(kCopySlots)];
        image.guestX = c.guestX;
        image.guestY = c.guestY;
        image.guestW = c.guestW;
        image.guestH = c.guestH;
        image.id = c.id;
        image.marksKnown = false;
        const auto span = [](int from, int to, uint32_t most) {
            const int a = std::clamp(from, 0, int(most) - 1), b = std::clamp(to, 0, int(most));
            return uint32_t(std::max(1, b - a));
        };
        image.w = span(grid.x(int(c.guestX)), grid.x(int(c.guestX + c.guestW)), efbW_);
        image.h = span(grid.y(int(c.guestY)), grid.y(int(c.guestY + c.guestH)), efbH_);
        const uint32_t bytes = image.w * image.h * 4;
        Transfer memory(device_, bytes);
        if (!memory.cpu || !reserve(256, 0)) continue;
        if (c.picture.w == image.w && c.picture.h == image.h) std::memcpy(memory.cpu, c.picture.rgba.data(), bytes);
        else resample(c.picture, image.w, image.h, memory.cpu);
        memory.sync();
        const DkCmdBuf cb = slots_[curSlot_].cb;
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        const DkCopyBuf from{memory.gpu, 0, 0};
        const DkImageRect rect{0, 0, 0, image.w, image.h, 1};
        dkCmdBufCopyBufferToImage(cb, &from, &effects_[kShot].view, &rect, 0);
        plain_copy(cb, kDescEffects + kShot, image.view, image.w, image.h);
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
        flush_list();
        dkQueueWaitIdle(gpuQueue_);  // the memory goes away
    }
    return true;
}

}  // namespace fepor_nx
