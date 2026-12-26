// SPDX-License-Identifier: GPL-2.0-or-later
// Game textures on the GPU. Images are only added; when their memory or the
// descriptors run out, everything is dropped and loaded again as needed.
#include <cstring>

#include "fepor/tex.h"
#include "render_dk.h"
#include "renderer.h"
#include "texture_pack.h"
#include "sprite_layout.h"
#include "draw_call.h"
#include "button_pictures.h"

namespace fepor_nx {

using fepor::rt::log_printf;

uint32_t sampler_id(uint8_t wrapS, uint8_t wrapT, bool linear, uint32_t mip, uint32_t anisotropy) {
    // GX: 0 clamp, 1 repeat, 2 mirror. Anything else clamps.
    const uint32_t s = wrapS <= 2 ? wrapS : 0, t = wrapT <= 2 ? wrapT : 0;
    const uint32_t kind = mip == 0 || mip > 2 ? 0 : mip + 2 * (anisotropy < kAnisotropyModes ? anisotropy : 0);
    return (s * 3 + t) * 2 + (linear ? 1 : 0) + kSamplersPerMipMode * kind;
}

void Renderer::reset_textures() {
    g_render_phase.store(5, std::memory_order_relaxed);
    for (Slot& s : slots_) dkFenceWait(&s.fence, -1);
    g_render_phase.store(0, std::memory_order_relaxed);
    texResets_++;
    texMap_.clear();
    std::memset(texUidKey_, 0, sizeof texUidKey_);
    std::memset(descLevels_, 0, sizeof descLevels_);
    for (auto& planes : planes_)
        for (MoviePlane& plane : planes) plane = {};
    imgPool_.used = 0;
    nextDesc_ = kDescTexBase;
    needTexReset_ = false;
    texImages_ = 0;
    texRun_.serial = 0;
    waiting_.clear();
    moreWaiting_ = false;
    replacedBytes_ = 0;
    framesSinceReset_ = 0;
    frameActive_ = false;
}

static uint32_t uid_slot(uint64_t uid) { return (uint32_t)(uid * 2654435761u) & 255u; }

void Renderer::remember_texture(uint64_t uid, uint32_t desc) {
    texUidKey_[uid_slot(uid)] = uid;
    texUidDesc_[uid_slot(uid)] = desc;
}

// Descriptor of a texture that is loaded already, or 0 (the white image).
uint32_t Renderer::cached_texture(uint64_t uid) {
    const uint32_t slot = uid_slot(uid);
    if (texUidKey_[slot] == uid) return texUidDesc_[slot];
    const auto it = texMap_.find(uid);
    if (it == texMap_.end()) return 0;
    remember_texture(uid, it->second.desc);
    return it->second.desc;
}

// deko3d 0.5.0 tile height bug: the layout shrinks the tile height for an
// image shorter than the auto-picked tile (the 112x8 window fill got two
// GOBs), but the copy engine and the image descriptor use the unshrunk
// height, which showed as alternating transparent columns. Give the shrunk
// tile as a custom tile size. Returns true when that was needed.
static bool fix_tile_height(DkImageLayoutMaker& maker, uint32_t rows) {
    const uint32_t gobs = (rows + rows / 2 + 7) / 8;
    const uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
    uint32_t shrunk = tile;
    while (shrunk && (8u << (shrunk - 1)) >= rows) shrunk--;
    if (shrunk == tile) return false;
    maker.flags |= DkImageFlags_CustomTileSize;
    maker.tileSize = (DkTileSize)shrunk;
    return true;
}

// The snapshot as w * h RGBA8, with the movie filter.
void Renderer::write_texels(uint8_t* dst, const std::shared_ptr<const TexSnap>& snap, int plane) {
    const size_t pixels = (size_t)snap->w * snap->h;
    if (snap->tiled_i8) {
        const uint8_t* texels = snap->rgba.data();
        const bool luma = plane == 0 && snap->rgba.size() >= pixels;
        if (luma && menu_state().film.load(std::memory_order_relaxed)) {
            texels = film_.luma(snap->uid, texels, snap->w, snap->h, snap);
            if (film_.stats.pictures == 300) {
                log_printf("movie film: of 300 pictures %u rejoined, %u smoothed\n", film_.stats.woven,
                           film_.stats.smoothed);
                film_.stats = {};
            }
        }
        fepor::rt::decode_texture_to(dst, kGxI8, snap->w, snap->h, texels, snap->rgba.size(), nullptr, 0);
        return;
    }
    std::memcpy(dst, snap->rgba.data(), pixels * 4);
}

// Build the smaller levels with the 2D engine (box-filtered halving), each
// blit reading the level the previous command wrote.
void Renderer::upload_mipmaps(DkCmdBuf cb, const DkCopyBuf& src, const DkImageView& view, uint32_t w, uint32_t h,
                              uint32_t levels) {
    const auto level_view = [&](uint32_t level) {
        DkImageView v = view;
        v.mipLevelOffset = (uint8_t)level;
        v.mipLevelCount = 1;
        return v;
    };
    const DkImageView first = level_view(0);
    const DkImageRect rect{0, 0, 0, w, h, 1};
    dkCmdBufCopyBufferToImage(cb, &src, &first, &rect, 0);
    for (uint32_t level = 1; level < levels; level++) {
        const uint32_t halfW = w > 1 ? w / 2 : 1, halfH = h > 1 ? h / 2 : 1;
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
        const DkImageView from = level_view(level - 1), to = level_view(level);
        const DkImageRect fromRect{0, 0, 0, w, h, 1}, toRect{0, 0, 0, halfW, halfH, 1};
        dkCmdBufBlitImage(cb, &from, &fromRect, &to, &toRect, DkBlitFlag_FilterLinear, 0);
        w = halfW;
        h = halfH;
    }
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    stats_.mipTextures++;
}

constexpr uint32_t kReplacedPerFrame = 8u << 20;  // leaves half of the staging memory to the game's own textures

// The replacement of a texture, or 0 when the original has to do for now.
uint32_t Renderer::upload_replacement(const TexSnap& snap) {
    const std::shared_ptr<const PackImage> image = texture_pack().image(snap.replacement);
    if (!image) {
        if (!texture_pack().failed(snap.replacement)) waiting_.push_back({snap.uid, snap.replacement});
        return 0;
    }
    if (replacedInFrame_ && replacedInFrame_ + image->bytes > kReplacedPerFrame) {
        waiting_.push_back({snap.uid, snap.replacement});
        moreWaiting_ = true;
        return 0;
    }
    const uint32_t id = upload_picture(*image, snap.w);
    if (!id) return 0;
    texture_pack().shown(snap.replacement);
    const PackImage::Level& base = image->levels[0];
    if (menu_state().loaded++ < 4)
        log_printf("textures: %ux%u shown as %ux%u, %u levels\n", snap.w, snap.h, base.width, base.height,
                   unsigned(image->levels.size()));
    return id;
}

uint32_t Renderer::upload_picture(const PackImage& picture, uint32_t width) {
    const PackImage* image = &picture;
    uint32_t levels = uint32_t(image->levels.size());
    uint32_t bytes = 0;
    for (const PackImage::Level& level : image->levels) bytes += (uint32_t(level.bytes) + 63u) & ~63u;
    if (nextDesc_ >= kMaxImageDescs) return 0;

    const PackImage::Level& base = image->levels[0];
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device_);
    switch (image->format) {
        case PackImage::Format::Rgba8: maker.format = DkImageFormat_RGBA8_Unorm; break;
        case PackImage::Format::Bc1: maker.format = DkImageFormat_RGBA_BC1; break;
        case PackImage::Format::Bc2: maker.format = DkImageFormat_RGBA_BC2; break;
        case PackImage::Format::Bc3: maker.format = DkImageFormat_RGBA_BC3; break;
        case PackImage::Format::Bc7: maker.format = DkImageFormat_RGBA_BC7_Unorm; break;
    }
    maker.dimensions[0] = base.width;
    maker.dimensions[1] = base.height;
    maker.dimensions[2] = 1;
    const uint32_t block = image->block_height();
    if (fix_tile_height(maker, (base.height + block - 1) / block)) levels = 1;
    maker.mipLevels = levels;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint64_t size = dkImageLayoutGetSize(&layout), align = dkImageLayoutGetAlignment(&layout);
    const uint64_t offset = (imgPool_.used + align - 1) / align * align;
    if (replacedBytes_ + size > replacedLimit_ || offset + size > imgPool_.size) {
        // Drop those of earlier scenes, but not again and again when one scene is too much.
        if (framesSinceReset_ > 1200 && size <= replacedLimit_) needTexReset_ = true;
        return 0;
    }

    Slot& s = slots_[curSlot_];
    uint8_t* to;
    DkGpuAddr from;
    const uint32_t staging = (s.stagingUsed + 63u) & ~63u;
    if (staging + bytes <= kStagingSize && bytes <= kReplacedPerFrame) {
        to = s.cpu + kStagingOff + staging;
        from = s.gpu + kStagingOff + staging;
        s.stagingUsed = staging + bytes;
    } else {
        DkMemBlock large = create_block(device_, (bytes + 0xFFFu) & ~0xFFFu, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!large) return 0;
        s.largeUploads.push_back(large);
        to = (uint8_t*)dkMemBlockGetCpuAddr(large);
        from = dkMemBlockGetGpuAddr(large);
    }
    const uint64_t uploadStart = fepor::rt::profile_ns();
    DkImage target;
    dkImageInitialize(&target, &layout, imgPool_.mem, uint32_t(offset));
    imgPool_.used = uint32_t(offset + size);
    replacedBytes_ += size;
    replacedInFrame_ += bytes;
    DkImageView view;
    dkImageViewDefaults(&view, &target);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    const uint32_t id = nextDesc_++;
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;
    uint32_t at = 0;
    for (uint32_t i = 0; i < levels; i++) {
        const PackImage::Level& level = image->levels[i];
        std::memcpy(to + at, image->data.get() + level.offset, level.bytes);
        DkImageView one = view;
        one.mipLevelOffset = uint8_t(i);
        one.mipLevelCount = 1;
        const DkCopyBuf source{from + at, 0, 0};
        const DkImageRect rect{0, 0, 0, level.width, level.height, 1};
        dkCmdBufCopyBufferToImage(s.cb, &source, &one, &rect, 0);
        at += (uint32_t(level.bytes) + 63u) & ~63u;
    }
    texBarrier_ = true;
    stats_.texUploadNs += fepor::rt::profile_ns() - uploadStart;
    stats_.texUploadBytes += bytes;
    stats_.newTextures++;
    texImages_++;
    uint32_t larger = 0;  // times two
    while (larger < 7 && base.width >> (larger + 1) >= width) ++larger;
    descLevels_[id] = uint8_t(std::min(levels, 15u) | larger << 4 | kReplaced);
    return id;
}

void Renderer::use_button_strip(DrawCall& d) {
    using Buttons = ButtonPictures;
    const uint32_t maps = d.traits.usedMaps;
    if (!buttonSetting_ || !d.flat() || !maps || (maps & (maps - 1)) || d.traits.nuv != 1) return;
    const int map = __builtin_ctz(maps);
    const GxTextureDesc& tex = d.st.textures[map];
    if (d.ev.efb_tex[map] >= 0 || !is_texture(tex, kGxC8, Buttons::kSheetWidth, Buttons::kSheetHeight)) return;
    for (const GxVertex& v : d.ev.verts) {
        const float column = v.uv[0][0] * 32, row = v.uv[0][1] * 9;
        if (row < .98f || row > 2.02f || column < Buttons::kFirst - .02f || column > Buttons::kLast + 1.02f) return;
        // The icon in the middle, but not the edges it shares with its neighbours.
        if (column > Buttons::kNotAButton + .02f && column < Buttons::kNotAButton + .98f) return;
    }
    // From the edge before to the edge after it.
    float low = 32, high = 0;
    for (const GxVertex& v : d.ev.verts) low = std::min(low, v.uv[0][0] * 32), high = std::max(high, v.uv[0][0] * 32);
    if (low < Buttons::kNotAButton + .5f && high > Buttons::kNotAButton + .5f) return;

    constexpr uint64_t kUid = ~0ull;  // no texture of the game has it
    d.buttonStrip = cached_texture(kUid);
    if (d.buttonStrip) return;
    const std::shared_ptr<const PackImage> image = button_pictures().image(Buttons::kStrip);
    d.buttonStrip = image ? upload_picture(*image, Buttons::kStripWidth) : 0;
    if (!d.buttonStrip) return;
    texMap_.emplace(kUid, GpuTex{d.buttonStrip, nullptr});
    remember_texture(kUid, d.buttonStrip);
}

// Forget the originals whose replacement has arrived: their next draw takes it.
void Renderer::show_replacements() {
    const uint32_t changes = texture_pack().changes();
    if (changes == replacementsSeen_ && !moreWaiting_) return;
    replacementsSeen_ = changes;
    moreWaiting_ = false;
    size_t bytes = 0, kept = 0;
    for (const Waiting& w : waiting_) {
        std::shared_ptr<const PackImage> image;
        if (bytes < (8u << 20)) image = texture_pack().image(w.replacement);
        else moreWaiting_ = true;
        if (image) {
            bytes += image->bytes;
            texMap_.erase(w.uid);
            if (texUidKey_[uid_slot(w.uid)] == w.uid) texUidKey_[uid_slot(w.uid)] = 0;
        } else if (!texture_pack().failed(w.replacement)) {
            waiting_[kept++] = w;
        }
    }
    waiting_.resize(kept);
    texRun_.serial = 0;
}

// Image descriptor of a texture, uploading it when it is new. plane: 0 to 2
// for the pictures of a movie, else -1.
uint32_t Renderer::gpu_texture(const std::shared_ptr<const TexSnap>& snap, int plane, uint32_t levels) {
    if (!snap || snap->w == 0 || snap->h == 0) return kDescWhite;
    if (needTexReset_ && texMap_.size() > 1600) {
        texMap_.clear();  // bound the map for long FMV streams
        std::memset(texUidKey_, 0, sizeof texUidKey_);
    }
    if (snap->w == 1 && snap->h == 1) return kDescWhite;
    if (const uint32_t desc = cached_texture(snap->uid)) {
        stats_.texHits++;
        return desc;
    }
    if (buttonSetting_ && plane < 0 && snap->button >= 0) {
        const std::shared_ptr<const PackImage> image = button_pictures().image(snap->button);
        if (const uint32_t desc = image ? upload_picture(*image, snap->w) : 0) {
            texMap_.emplace(snap->uid, GpuTex{desc, snap});
            remember_texture(snap->uid, desc);
            return desc;
        }
    }
    if (textureMode_ && plane < 0 && snap->replacement >= 0) {
        if (const uint32_t desc = upload_replacement(*snap)) {
            texMap_.emplace(snap->uid, GpuTex{desc, snap});
            remember_texture(snap->uid, desc);
            return desc;
        }
    }
    Slot& s = slots_[curSlot_];
    // A second draw in this slot must not overwrite an earlier draw's picture.
    MoviePlane* stream = plane >= 0 && !(planeMask_ & (1u << plane)) ? &planes_[curSlot_][plane] : nullptr;
    // The movies come in two sizes; an image only takes a picture of its own.
    const bool reuse = stream && stream->id != 0 && stream->w == snap->w && stream->h == snap->h;
    if (!reuse && nextDesc_ >= kMaxImageDescs) {
        needTexReset_ = true;
        return kDescWhite;
    }
    const size_t bytes = (size_t)snap->w * snap->h * 4u;
    const uint32_t staging = (s.stagingUsed + 63u) & ~63u;
    if (staging + bytes > kStagingSize) {
        if (!warnedStaging_) {
            warnedStaging_ = true;
            log_printf("render: texture staging full in one frame (%u bytes); new textures skipped\n", (unsigned)bytes);
        }
        return kDescWhite;
    }

    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device_);
    maker.format = DkImageFormat_RGBA8_Unorm;
    maker.dimensions[0] = snap->w;
    maker.dimensions[1] = snap->h;
    maker.dimensions[2] = 1;
    if (fix_tile_height(maker, snap->h) || stream || snap->tiled_i8 || !menu_state().mips.load()) levels = 1;
    if (levels > 1) {
        maker.mipLevels = levels;
        maker.flags |= DkImageFlags_Usage2DEngine;
    }
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint32_t size = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    const uint32_t offset = reuse ? stream->off : (imgPool_.used + align - 1) / align * align;
    if (offset + size > imgPool_.size) {
        needTexReset_ = true;
        if (!warnedImages_) {
            warnedImages_ = true;
            log_printf("render: texture image memory full; textures will reload\n");
        }
        return kDescWhite;
    }

    const uint64_t uploadStart = fepor::rt::profile_ns();
    DkImage image;
    dkImageInitialize(&image, &layout, imgPool_.mem, offset);
    if (!reuse) imgPool_.used = offset + size;
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    const uint32_t id = reuse ? stream->id : nextDesc_++;
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;

    write_texels(s.cpu + kStagingOff + staging, snap, plane);
    s.stagingUsed = (uint32_t)(staging + bytes);
    const DkCopyBuf src{s.gpu + kStagingOff + staging, 0, 0};
    if (levels > 1) {
        upload_mipmaps(s.cb, src, view, snap->w, snap->h, levels);
    } else {
        const DkImageRect rect{0, 0, 0, snap->w, snap->h, 1};
        dkCmdBufCopyBufferToImage(s.cb, &src, &view, &rect, 0);
    }
    texBarrier_ = true;
    stats_.texUploadNs += fepor::rt::profile_ns() - uploadStart;
    stats_.texUploadBytes += bytes;
    stats_.newTextures++;
    if (!reuse) texImages_++;
    if (stream) {
        // Never in the caches: the image changes with the next picture.
        planeMask_ |= 1u << plane;
        *stream = MoviePlane{offset, id, snap->w, snap->h};
        return id;
    }
    texMap_.emplace(snap->uid, GpuTex{id, snap});
    descLevels_[id] = (uint8_t)levels;
    remember_texture(snap->uid, id);
    return id;
}

}  // namespace fepor_nx
