// SPDX-License-Identifier: GPL-2.0-or-later
// deko3d renderer for FEPoR-Switch (see render_dk.h). One process, two guest
// roles: the guest thread decodes GX commands into FrameQueue events with
// texture snapshots; this thread (Switch main thread) turns the events into
// deko3d commands:
//  - EFB: guest 640x528 scaled 1x/2x/3x (480p/720p/1080p output).
//  - Draws: generic TEV fragment shader (switch/render/shaders/fepor.frag) and
//    vertex shader (fepor.vert); state comes from uniform buffers written into
//    the frame slot's data memory.
//  - EFB copies to textures: 32 pooled 640x528-canvas images, one texel per
//    texel.
//  - Small specialised fragment shaders cover the common one-stage UI formulas
//    (fepor_fast.frag), the two-stage EFB-copy edge shadow (fepor_shadow.frag)
//    and the four multi-stage model formulas that dominate 3D scene draws
//    (fepor_tev5/4/3/2.frag, chosen by is_tev5/4/3/2()).
//  - XFB copies: present the picture rectangle, fitted with its aspect ratio.
// The state mapping follows the software renderer in switch/runtime/src/render.cpp.
#include "render_dk.h"

#include <switch.h>
#include <deko3d.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "fepor/rt.h"
#include "frame_queue.h"
#include "input.h"
#include "menu.h"
#include "saltynx.h"
#include "shaders_embedded.h"

namespace fepor_nx {

std::atomic<uint64_t> g_render_events{0};
std::atomic<uint64_t> g_render_presents{0};
std::atomic<int> g_render_last_kind{-1};
std::atomic<uint32_t> g_render_last_stages{0};
std::atomic<uint32_t> g_render_last_shader{0};
std::atomic<int> g_render_phase{0};
namespace {

using fepor::rt::Event;
using fepor::rt::EventKind;
using fepor::rt::FrameQueue;
using fepor::rt::GxTevStage;
using fepor::rt::GxVertex;
using fepor::rt::TexSnap;

constexpr uint32_t kSwapImages = 3;
// The guest EFB is 640x528 guest pixels. Internal resolution uses an integer
// scale: 1x, 2x or 3x.
constexpr uint32_t kEfbScale[3] = {1, 2, 3};
static constexpr uint32_t efb_scale(int index) {
    return (index >= 0 && index <= 2) ? kEfbScale[index] : 1u;
}

constexpr uint32_t kFrames = 2;            // frame slots (command list + data memory)
constexpr uint32_t kCmdMemSize = 4u << 20;
constexpr uint32_t kUboOff = 0;
constexpr uint32_t kUboSize = 6u << 20;    // 2048 bytes per draw (vertex 256 + state 1792, 256-aligned)
constexpr uint32_t kVtxOff = kUboOff + kUboSize;
constexpr uint32_t kVtxSize = 8u << 20;
constexpr uint32_t kStagingOff = kVtxOff + kVtxSize;
constexpr uint32_t kStagingSize = 8u << 20;
constexpr uint32_t kDataSize = kStagingOff + kStagingSize;
constexpr uint32_t kImgMemSize = 512u << 20;  // decoded game textures (fewer pool resets; FMV streams 3 planes per frame)
constexpr uint32_t kMiscSize = 1u << 20;
constexpr uint32_t kCodeMemSize = 128u << 10;

constexpr uint32_t kMaxImageDescs = 4096;
constexpr uint32_t kNumSamplers = 18;
constexpr uint32_t kCopySlots = 32;
// Compiled shader cache on the SD card (written at first boot, validated on
// every later boot against the DKSH modules embedded in this build).
constexpr const char* kShaderCacheDir = "sdmc:/switch/FEPoR-Switch/shaders";
constexpr uint32_t kShaderCacheMagic = 0x48435346u;  // "FSCH" in little-endian bytes
constexpr uint16_t kShaderCacheVersion = 1;
constexpr uint32_t kDescWhite = 0;
constexpr uint32_t kDescEfb = 1;
constexpr uint32_t kDescCopyBase = 2;
constexpr uint32_t kDescOverlay = kDescCopyBase + kCopySlots;
constexpr uint32_t kDescTexBase = kDescOverlay + 1;
constexpr uint32_t kMiscImageSet = 0;          // 4096 * 32 bytes
constexpr uint32_t kMiscSamplerSet = 0x20000;  // 64 * 32 bytes
constexpr uint32_t kMiscWhite = 0x21000;       // 4 bytes of white pixels
constexpr uint32_t kDescSize = sizeof(DkImageDescriptor);  // 32

static_assert(sizeof(DkImageDescriptor) == 32 && sizeof(DkSamplerDescriptor) == 32, "descriptor size");

// Layout must match switch/render/shaders/fepor.frag (std140, all 16-byte types).
struct FeporStateBlock {
    float regs[4][4];
    float konst[4][4];
    int32_t meta[4];
    int32_t aref[4];
    int32_t cenv[16][4];
    int32_t aenv[16][4];
    int32_t stg[16][4];
    int32_t swaps[4][4];
    float texscale[8][4];
    float kcol[16][4];    // stage n: resolved KONST colour argument
    float kalpha[16][4];  // stage n: resolved KONST alpha argument (.x)
    float canvas[4];      // .xy = 1 / copy canvas size in pixels
};
static_assert(sizeof(FeporStateBlock) == 1648, "fepor.frag uniform block size");
static_assert(offsetof(FeporStateBlock, meta) == 128 && offsetof(FeporStateBlock, texscale) == 992 &&
                  offsetof(FeporStateBlock, canvas) == 1632,
              "fepor.frag uniform block offsets");

// Compact copy of every GX state field the fragment block depends on. Only the
// active TEV stages are compared, so a 1-stage UI draw hashes 30 words instead
// of 90, and matching draws skip rebuilding the FeporStateBlock.
struct StateKey {
    uint32_t w[91];
    bool same_prefix(const StateKey& o, uint32_t words) const {
        return std::memcmp(w, o.w, words * sizeof(uint32_t)) == 0;
    }
};

static uint32_t pack4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) | ((uint32_t)d << 24);
}

// Identity swap table 0: every specialised shader below uses v_col0 straight
// and expects the default channel order for texture samples.
static bool swap0_identity(const fepor::rt::GxRenderState& st) {
    return st.swaps[0][0] == 0 && st.swaps[0][1] == 1 && st.swaps[0][2] == 2 && st.swaps[0][3] == 3;
}

// Pick the small one-stage shader for the exact TEV states that cover almost
// all 2D UI draws. Returns 0 when the generic one-stage shader must run.
static uint32_t fast_mode_for(const fepor::rt::GxRenderState& st) {
    const fepor::rt::GxTevStage& t = st.tev[0];
    if ((t.chan & 3) != 0) return 0;
    if ((t.alpha_env & 0x0F) != 0 || !swap0_identity(st)) return 0;
    const uint32_t ce = t.color_env, ae = t.alpha_env;
    const bool ce_prod = ce == 0x0008f8af || ce == 0x0008fa8f;  // tex.rgb * ras.rgb
    const bool ce_ras = ce == 0x0008fffa;                        // ras.rgb
    const bool ae_texras = ae == 0x0008f2f0;                     // tex.a * ras.a
    const bool ae_ras = ae == 0x0008ffd0;                        // ras.a
    const bool ae_ka = ae == 0x0008ffe0;                         // KONST alpha
    if (t.tex_enable) {
        if (ce_prod && ae_texras) return 1;
        if (ce_prod && ae_ras) return 3;
        if (ce_ras && ae_texras) return 4;
        return 0;
    }
    if (ce_ras && ae_ras) return 2;
    if (ce_ras && ae_ka) return 5;
    return 0;
}

// Two-stage EFB-copy edge shadow: black colour, alpha = copy0.a - copy1.a.
static bool is_shadow_2stage(const fepor::rt::GxRenderState& st) {
    const fepor::rt::GxTevStage& a = st.tev[0];
    const fepor::rt::GxTevStage& b = st.tev[1];
    return a.color_env == 0x0008ffff && a.alpha_env == 0x00009ff0 &&
           b.color_env == 0x0008fff0 && b.alpha_env == 0x00049f80 &&
           a.tex_enable && b.tex_enable && (a.texmap & 7) == 0 && (b.texmap & 7) == 1 &&
           (a.texcoord & 7) == 0 && (b.texcoord & 7) == 1 &&
           ((a.alpha_env & 0x0F) == 0) && ((b.alpha_env & 0x0F) == 0) && swap0_identity(st);
}

// Exact TEV stage descriptor check for the specialised multi-stage shaders:
// texture enabled, identity texture/raster swizzle (alpha_env bits 0..3 = 0),
// vertex colour channel 0, fixed texture map and coordinate set.
static bool tev_stage_is(const fepor::rt::GxTevStage& t, uint32_t ce, uint32_t ae, uint32_t map,
                         uint32_t tc) {
    return t.color_env == ce && t.alpha_env == ae && t.tex_enable && (t.texmap & 7) == map &&
           (t.texcoord & 7) == tc && (t.chan & 3) == 0 && (t.alpha_env & 0x0F) == 0;
}

// The four multi-stage TEV states that dominate 3D scene draws (a TEV state
// histogram of a full prologue/battle run shows them at ~98% of all
// multi-stage draws). Each specialised shader in shaders/fepor_tev*.frag must
// match the generic shader in fepor.frag for exactly these constants.
static bool is_tev5(const fepor::rt::GxRenderState& st) {
    return st.alpha_compare == 0x00780000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0048f8af, 0x0048fff0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0088f8af, 0x0088fff0, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008248f, 0x0008ffe0, 2, 2) &&
           tev_stage_is(st.tev[3], 0x0008f08f, 0x0008ff80, 3, 3) &&
           tev_stage_is(st.tev[4], 0x0008f08f, 0x000cff80, 4, 4);
}
static bool is_tev4(const fepor::rt::GxRenderState& st) {
    return st.alpha_compare == 0x00780000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0048f8af, 0x0048fff0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0088f8af, 0x0088fff0, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008248f, 0x0008ffe0, 2, 2) &&
           tev_stage_is(st.tev[3], 0x0008f08f, 0x0008ff80, 3, 3);
}
static bool is_tev3(const fepor::rt::GxRenderState& st) {
    return st.alpha_compare == 0x00440000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0008f8af, 0x0008ffe0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0038f8a0, 0x0008ff80, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008f8d0, 0x000cf300, 2, 2);
}
static bool is_tev2(const fepor::rt::GxRenderState& st) {
    return st.alpha_compare == 0x00460080 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0008f8af, 0x0008f2f0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0008f08f, 0x000cff80, 1, 1);
}

struct VertUbo {
    float vp[4];
    float efb[4];  // .x = half width of the guest EFB in guest pixels
    float pick[4]; // .x = texture coordinate set for the 1-stage shader
};
struct CopyUbo {
    int32_t r[4];
};
struct PresUbo {
    float src[4];  // EFB pixels (scaled)
    float dst[4];
};
struct OverlayUbo {
    float dst[4];  // x, y, width, height in screen pixels
};

struct DkshHeader {
    uint32_t magic, header_sz, control_sz, code_sz, programs_off, num_programs;
};
constexpr uint32_t kDkshMagic = 0x48534B44u;  // "DKSH"

struct ShaderCacheHeader {
    uint32_t magic;      // kShaderCacheMagic
    uint16_t version;    // kShaderCacheVersion
    uint16_t reserved;
    uint32_t size;       // DKSH payload bytes
    uint32_t reserved2;
    uint64_t hash;       // FNV-1a 64 of the embedded DKSH payload
};
static_assert(sizeof(ShaderCacheHeader) == 24, "shader cache header size");

uint64_t shader_hash(const unsigned char* d, uint32_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ d[i]) * 0x100000001b3ull;
    return h;
}

void dk_debug(void*, const char* context, DkResult result, const char* message) {
    fepor::rt::log_printf("deko3d: %s (result %d): %s\n", context ? context : "?", (int)result,
                 message ? message : "");
}

uint32_t align_memblock_size(uint64_t bytes) {
    return (uint32_t)((bytes + DK_MEMBLOCK_ALIGNMENT - 1u) & ~(uint64_t)(DK_MEMBLOCK_ALIGNMENT - 1u));
}

// Bytes needed after `used` for one image in an ImagePool, using deko3d's own
// layout: HwCompression images align to a big page (64 KiB) and their size is
// rounded up to it, so raw width*height*4 is not enough for pool sizing.
struct ImageSpec {
    DkImageFormat format;
    uint32_t flags;
    uint32_t width, height;
};

uint64_t add_pool_image(uint64_t used, DkDevice dev, const ImageSpec& s) {
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.flags = s.flags;
    lm.format = s.format;
    lm.dimensions[0] = s.width;
    lm.dimensions[1] = s.height;
    lm.dimensions[2] = 1;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const uint64_t al = dkImageLayoutGetAlignment(&layout);
    const uint64_t sz = dkImageLayoutGetSize(&layout);
    used = (used + al - 1u) / al * al;
    return used + sz;
}

// One source of truth for the images in each pool: both the pool size and
// the image creation use these specs, so they cannot drift apart.
ImageSpec copy_image_spec(uint32_t w, uint32_t h) {
    return {DkImageFormat_RGBA8_Unorm, DkImageFlags_UsageRender | DkImageFlags_HwCompression, w, h};
}

void efb_image_specs(uint32_t w, uint32_t h, ImageSpec out[3]) {
    const uint32_t render = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    out[0] = {DkImageFormat_RGBA8_Unorm, render, w, h};
    out[1] = {DkImageFormat_Z24S8, render, w, h};
    out[2] = {DkImageFormat_RGBA8_Unorm, 0, 1, 1};
}

uint32_t pool_size_for(DkDevice dev, const ImageSpec* specs, uint32_t count) {
    uint64_t used = 0;
    for (uint32_t i = 0; i < count; i++) used = add_pool_image(used, dev, specs[i]);
    return align_memblock_size(used + (64u << 10));
}

struct ImagePool {
    DkMemBlock mem = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t used = 0;
    uint32_t size = 0;
    bool create(DkDevice dev, uint32_t bytes) {
        bytes = align_memblock_size(bytes);
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, dev, bytes);
        m.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        mem = dkMemBlockCreate(&m);
        if (!mem) return false;
        gpu = dkMemBlockGetGpuAddr(mem);
        size = bytes;
        return true;
    }
    bool make(DkDevice dev, DkImageFormat fmt, uint32_t flags, uint32_t w, uint32_t h, DkImage& img,
              DkImageView& view) {
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, dev);
        lm.flags = flags;
        lm.format = fmt;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        lm.dimensions[2] = 1;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const uint32_t sz = (uint32_t)dkImageLayoutGetSize(&layout);
        const uint32_t al = dkImageLayoutGetAlignment(&layout);
        const uint32_t off = (used + al - 1) / al * al;
        if (off + sz > size) return false;
        dkImageInitialize(&img, &layout, mem, off);
        dkImageViewDefaults(&view, &img);
        used = off + sz;
        return true;
    }
};

uint8_t color_byte(float x) {
    // Same rounding as lround(x * 255) for x in [0, 1], without a libm call.
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(int)(x * 255.0f + 0.5f);
}

int wrap_index(uint8_t gx) {
    if (gx == 1) return 1;  // repeat
    if (gx == 2) return 2;  // mirror
    return 0;               // clamp
}

// Sampler descriptor ids: (wrap_s, wrap_t, linear) in 3 x 3 x 2 rectangular order.
uint32_t sampler_id(uint8_t ws, uint8_t wt, bool linear) {
    return (uint32_t)((wrap_index(ws) * 3 + wrap_index(wt)) * 2 + (linear ? 1 : 0));
}

DkBlendFactor src_factor(uint32_t f) {
    switch (f) {
        case 0: return DkBlendFactor_Zero;
        case 1: return DkBlendFactor_One;
        case 2: return DkBlendFactor_DstColor;
        case 3: return DkBlendFactor_InvDstColor;
        case 4: return DkBlendFactor_SrcAlpha;
        case 5: return DkBlendFactor_InvSrcAlpha;
        case 6: return DkBlendFactor_DstAlpha;
        default: return DkBlendFactor_InvDstAlpha;
    }
}

DkBlendFactor dst_factor(uint32_t f) {
    switch (f) {
        case 0: return DkBlendFactor_Zero;
        case 1: return DkBlendFactor_One;
        case 2: return DkBlendFactor_SrcColor;
        case 3: return DkBlendFactor_InvSrcColor;
        case 4: return DkBlendFactor_SrcAlpha;
        case 5: return DkBlendFactor_InvSrcAlpha;
        case 6: return DkBlendFactor_DstAlpha;
        default: return DkBlendFactor_InvDstAlpha;
    }
}

class Renderer {
public:
    explicit Renderer(std::shared_ptr<FrameQueue> queue) : queue_(std::move(queue)) {}
    ~Renderer() { destroy(); }

    bool create();
    void destroy();
    bool resize();
    bool set_resolution(int index);
    void update_menu();
    bool handle(const Event& ev);
    void poll_stats(bool force);
    void note_busy(uint64_t ns) { busyNs_ += ns; }
    void note_present(uint64_t ns) { presentNs_ += ns; }

private:
    struct Slot {
        DkCmdBuf cb = nullptr;
        DkMemBlock cmdMem = nullptr;
        DkMemBlock dataMem = nullptr;
        DkFence fence{};
        uint8_t* cpu = nullptr;
        DkGpuAddr gpu = 0;
        uint32_t uboUsed = 0, vtxUsed = 0, stagingUsed = 0;
        // Bind cache: bind a state only when it differs from the last one in this slot.
        bool hasStateKey = false;
        StateKey stateKey{};
        float stateTex[8][4] = {};
        DkGpuAddr stateAddr = 0;
        bool hasVp = false;
        DkGpuAddr vpAddr = 0;
        float vp[4] = {};
        uint32_t vpPick = 0;
        bool hasVpBind = false, hasStBind = false;
        DkGpuAddr boundVp = 0, boundSt = 0;
        bool hasShaders = false;
        uint8_t shaderKind = 0;
        bool hasAttr = false;
        uint32_t attrNuv = 0xFFFFFFFFu, attrStride = 0;
        // Raw GX fields the built deko3d states come from: ~0 = not bound yet.
        uint32_t keyCull = 0xFFFFFFFFu, keyBm = 0xFFFFFFFFu, keyZm = 0xFFFFFFFFu;
        bool hasScissor = false;
        DkScissor scissor{};
        bool hasTex = false;
        DkResHandle texHandles[8]{};
    };

    bool create_swapchain();
    void destroy_swapchain();
    bool load_shader_bytes(const unsigned char* data, uint32_t size, DkShader& out);
    bool load_cached_shader(const char* name, const unsigned char* data, uint32_t size, DkShader& out);
    bool init_descriptors();
    bool create_efb();
    bool create_copies();
    uint32_t copy_pool_size() const;

    uint8_t* alloc_ubo(uint32_t bytes, DkGpuAddr& addr);
    uint32_t gpu_texture(const std::shared_ptr<const TexSnap>& snap);
    bool begin_frame();
    void flush_list();
    bool reserve(uint32_t ubo_bytes, uint32_t vtx_bytes);
    void flush_data(Slot& s);
    void bind_efb_targets(DkCmdBuf cb);
    void restore_efb_state(DkCmdBuf cb);
    bool on_draw(const Event& ev);
    bool on_copy(const Event& ev);
    bool on_clear(const Event& ev);
    bool on_present(const Event& ev);
    void reset_textures();
    void bind_copy_states(DkCmdBuf cb);
    void invalidate_draw_cache(Slot& s);


    std::shared_ptr<FrameQueue> queue_;
    DkDevice device_ = nullptr;
    DkQueue queue = nullptr;
    DkMemBlock codeMem_ = nullptr, miscMem_ = nullptr, swapMem_ = nullptr;
    uint32_t codeUsed_ = 0;
    // DKSH control blocks loaded from the SD shader cache: deko3d keeps the
    // DkShaderMaker::control pointer for the shader lifetime, so the payload
    // buffers must stay alive (the embedded kDksh_* arrays are static).
    std::vector<std::vector<unsigned char>> shaderCacheBufs_;
    uint32_t shaderCacheHits_ = 0, shaderCacheWrites_ = 0, shaderCacheFails_ = 0;
    DkGpuAddr miscGpu_ = 0;
    uint8_t* miscCpu_ = nullptr;
    ImagePool imgPool_, efbPool_, copyPool_;
    DkShader vsFepor_{}, vsFepor1_{}, vsQuad_{}, fsFepor_{}, fsFepor1_{}, fsFeporFast_{}, fsShadow_{}, fsCopy_{}, fsPresent_{}, fsOverlay_{};
    DkShader fsTev5_{}, fsTev4_{}, fsTev3_{}, fsTev2_{};

    DkImage efbColor_{}, efbDepth_{}, whiteImg_{};
    DkImageView efbColorView_{}, efbDepthView_{}, whiteView_{};
    ImagePool overlayPool_;
    DkImage overlayImg_{};
    DkImageView overlayView_{};
    std::vector<uint8_t> overlayPixels_;
    uint32_t overlayRevision_ = 0;
    bool overlayDirty_ = false;

    int resIndex_ = 0;
    uint32_t copyImgW_ = 0, copyImgH_ = 0;  // copy image canvas in EFB pixels
    uint32_t efbW_ = 640;
    uint32_t efbH_ = 528;
    float efbWf_ = 640.0f;
    float efbHf_ = 528.0f;
    void update_efb_dims();
    uint32_t efb_pool_size() const;
    DkImage copyImg_[kCopySlots]{};
    DkImageView copyView_[kCopySlots]{};
    uint32_t copyW_[kCopySlots] = {}, copyH_[kCopySlots] = {};
    int64_t copyId_[kCopySlots] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                   -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

    DkSwapchain swapchain_ = nullptr;
    DkImage swapImg_[kSwapImages]{};
    uint32_t width_ = 0, height_ = 0;

    uint32_t nextDesc_ = kDescTexBase;
    bool needTexReset_ = false;
    struct GpuTex {
        uint32_t desc = 0;
        std::shared_ptr<const TexSnap> keep;
    };
    std::unordered_map<uint64_t, GpuTex> texMap_;
    // Direct-mapped front cache for texMap_ (texture snapshot id -> descriptor).
    uint64_t texUidKey_[256] = {};
    uint32_t texUidDesc_[256] = {};
    uint32_t texImages_ = 0;

    Slot slots_[kFrames]{};
    uint32_t curSlot_ = 0;
    bool frameActive_ = false;
    bool descDirty_ = false;
    bool texBarrier_ = false;
    bool loggedFirst_ = false;
    uint64_t draws_ = 0, copies_ = 0, presents_ = 0, skipped_ = 0;
    uint64_t busyNs_ = 0, presentNs_ = 0;  // system ticks (19.2 MHz)
    uint64_t fenceNs_ = 0;                 // part of busyNs_ spent in dkFenceWait
    uint64_t vsyncNs_ = 0;                 // part of presentNs_ in dkQueueAcquireImage (ticks)
    uint64_t texUploadNs_ = 0;             // texture staging copy + dkCmdBufCopyBufferToImage (ns)
    uint64_t texUploadBytes_ = 0;
    uint64_t copyClobbers_ = 0, texResets_ = 0;
    uint64_t texHits_ = 0, windowTex_ = 0, movieDraws_ = 0;
    uint64_t fastDraws_ = 0, oneDraws_ = 0, shadowDraws_ = 0, genDraws_ = 0, tevDraws_ = 0;
    int texDbg_ = 0;
    uint64_t statTick_ = 0;
    uint64_t statSwitches_ = 0;
    bool warnedUbo_ = false, warnedStage_ = false, warnedImg_ = false;
    int uiDbg_ = 0;
};

void Renderer::update_efb_dims() {
    const uint32_t scale = efb_scale(resIndex_);
    efbW_ = (uint32_t)fepor::rt::kEfbW * scale;
    efbH_ = (uint32_t)fepor::rt::kEfbH * scale;
    efbWf_ = (float)efbW_;
    efbHf_ = (float)efbH_;
}

uint32_t Renderer::efb_pool_size() const {
    // EFB colour + depth + white image. The 32 EFB-copy images live in copyPool_.
    ImageSpec specs[3];
    efb_image_specs(efbW_, efbH_, specs);
    return pool_size_for(device_, specs, 3);
}

uint32_t Renderer::copy_pool_size() const {
    const ImageSpec spec = copy_image_spec(copyImgW_, copyImgH_);
    uint64_t used = 0;
    for (uint32_t i = 0; i < kCopySlots; i++) used = add_pool_image(used, device_, spec);
    return align_memblock_size(used + (64u << 10));
}

bool Renderer::create() {
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = dk_debug;
    dm.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
    fepor::rt::log_printf("render: creating device...\n");
    device_ = dkDeviceCreate(&dm);
    if (!device_) {
        fepor::rt::log_printf("render: dkDeviceCreate failed\n");
        return false;
    }
    fepor::rt::log_printf("render: device ok\n");
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, device_);
    // Z-cull (hierarchical depth culling) off: deko3d 0.5.0 only drops z-cull
    // data when the depth target address changes, and the EFB depth keeps one
    // address for the whole run. The 2D screens draw hundreds of depth-tested
    // GX LEQUAL draws without depth write (z 0.001..0.003) over an opaque layer
    // at z 0.009; hardware reports for deko3d 0.5.0 describe tiles that are
    // wrongly culled (missing 4x8 pixel blocks, flickering) for such draws and
    // turn z-cull off (SwitchWakerHD). Candidate fix for the unit-window
    // flicker, not yet confirmed on hardware. Early-Z rejection is all that is
    // given up; the 3D scenes are CPU bound in the hardware logs.
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
    queue = dkQueueCreate(&qm);
    if (!queue) {
        fepor::rt::log_printf("render: dkQueueCreate failed\n");
        return false;
    }
    fepor::rt::log_printf("render: queue ok (z-cull off)\n");
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, device_, kCodeMemSize);
    m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    codeMem_ = dkMemBlockCreate(&m);
    dkMemBlockMakerDefaults(&m, device_, kMiscSize);
    m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    miscMem_ = dkMemBlockCreate(&m);
    if (!codeMem_ || !miscMem_) {
        fepor::rt::log_printf("render: memory blocks failed\n");
        return false;
    }
    miscGpu_ = dkMemBlockGetGpuAddr(miscMem_);
    miscCpu_ = (uint8_t*)dkMemBlockGetCpuAddr(miscMem_);
    resIndex_ = menu_state().resolution.load();
    update_efb_dims();
    const uint32_t efbMem = efb_pool_size();
    copyImgW_ = efbW_;
    copyImgH_ = efbH_;
    const uint32_t copyMem = copy_pool_size();
    if (!imgPool_.create(device_, kImgMemSize)) {
        fepor::rt::log_printf("render: texture image pool failed\n");
        return false;
    }
    if (!efbPool_.create(device_, efbMem) || !copyPool_.create(device_, copyMem)) {
        fepor::rt::log_printf("render: EFB image pool failed\n");
        return false;
    }
    fepor::rt::log_printf("render: memory blocks ok (%.0f MB data, %.0f MB images, %.0f MB EFB, %.0f MB copies)\n",
                 (double)kFrames * kDataSize / 1048576.0, (double)kImgMemSize / 1048576.0,
                 (double)efbMem / 1048576.0, (double)copyMem / 1048576.0);

    codeUsed_ = 0;
    shaderCacheBufs_.clear();
    shaderCacheHits_ = shaderCacheWrites_ = shaderCacheFails_ = 0;
    if (!load_cached_shader("fepor.vert", fepor_nx::kDksh_fepor_vert, fepor_nx::kDksh_fepor_vert_size, vsFepor_) ||
        !load_cached_shader("fepor1.vert", fepor_nx::kDksh_fepor1_vert, fepor_nx::kDksh_fepor1_vert_size, vsFepor1_) ||
        !load_cached_shader("quad.vert", fepor_nx::kDksh_quad_vert, fepor_nx::kDksh_quad_vert_size, vsQuad_) ||
        !load_cached_shader("fepor.frag", fepor_nx::kDksh_fepor_frag, fepor_nx::kDksh_fepor_frag_size, fsFepor_) ||
        !load_cached_shader("fepor1.frag", fepor_nx::kDksh_fepor1_frag, fepor_nx::kDksh_fepor1_frag_size, fsFepor1_) ||
        !load_cached_shader("fepor_fast.frag", fepor_nx::kDksh_fepor_fast_frag, fepor_nx::kDksh_fepor_fast_frag_size, fsFeporFast_) ||
        !load_cached_shader("fepor_shadow.frag", fepor_nx::kDksh_fepor_shadow_frag, fepor_nx::kDksh_fepor_shadow_frag_size, fsShadow_) ||
        !load_cached_shader("fepor_tev5.frag", fepor_nx::kDksh_fepor_tev5_frag, fepor_nx::kDksh_fepor_tev5_frag_size, fsTev5_) ||
        !load_cached_shader("fepor_tev4.frag", fepor_nx::kDksh_fepor_tev4_frag, fepor_nx::kDksh_fepor_tev4_frag_size, fsTev4_) ||
        !load_cached_shader("fepor_tev3.frag", fepor_nx::kDksh_fepor_tev3_frag, fepor_nx::kDksh_fepor_tev3_frag_size, fsTev3_) ||
        !load_cached_shader("fepor_tev2.frag", fepor_nx::kDksh_fepor_tev2_frag, fepor_nx::kDksh_fepor_tev2_frag_size, fsTev2_) ||
        !load_cached_shader("efb_copy.frag", fepor_nx::kDksh_efb_copy_frag, fepor_nx::kDksh_efb_copy_frag_size, fsCopy_) ||
        !load_cached_shader("present.frag", fepor_nx::kDksh_present_frag, fepor_nx::kDksh_present_frag_size, fsPresent_) ||
        !load_cached_shader("overlay.frag", fepor_nx::kDksh_overlay_frag, fepor_nx::kDksh_overlay_frag_size, fsOverlay_)) {
        fepor::rt::log_printf("render: shader load failed\n");
        return false;
    }
    fepor::rt::log_printf("render: shaders ok (cache %s: %u hit, %u written, %u failed)\n", kShaderCacheDir,
                 (unsigned)shaderCacheHits_, (unsigned)shaderCacheWrites_, (unsigned)shaderCacheFails_);
    if (!create_efb()) {
        fepor::rt::log_printf("render: EFB targets creation failed\n");
        return false;
    }
    if (!create_copies()) {
        fepor::rt::log_printf("render: EFB copy targets creation failed\n");
        return false;
    }
    fepor::rt::log_printf("render: EFB ok\n");
    if (!overlayPool_.create(device_, 1u << 20) ||
        !overlayPool_.make(device_, DkImageFormat_RGBA8_Unorm, 0, kMenuTextureW, kMenuTextureH, overlayImg_,
                           overlayView_)) {
        fepor::rt::log_printf("render: overlay image failed\n");
        return false;
    }
    overlayPixels_.resize((size_t)kMenuTextureW * kMenuTextureH * 4);

    for (uint32_t i = 0; i < kFrames; i++) {
        Slot& s = slots_[i];
        DkCmdBufMaker bm;
        dkCmdBufMakerDefaults(&bm, device_);
        s.cb = dkCmdBufCreate(&bm);
        dkMemBlockMakerDefaults(&m, device_, kCmdMemSize);
        m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        s.cmdMem = dkMemBlockCreate(&m);
        dkMemBlockMakerDefaults(&m, device_, kDataSize);
        m.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
        s.dataMem = dkMemBlockCreate(&m);
        if (!s.cb || !s.cmdMem || !s.dataMem) {
            fepor::rt::log_printf("render: frame slot %u failed\n", (unsigned)i);
            return false;
        }
        s.cpu = (uint8_t*)dkMemBlockGetCpuAddr(s.dataMem);
        s.gpu = dkMemBlockGetGpuAddr(s.dataMem);
    }

    fepor::rt::log_printf("render: frame slots ok\n");
    if (!init_descriptors()) {
        fepor::rt::log_printf("render: descriptor setup failed\n");
        return false;
    }
    fepor::rt::log_printf("render: descriptors ok\n");
    if (!create_swapchain()) {
        fepor::rt::log_printf("render: swapchain creation failed\n");
        return false;
    }
    statTick_ = armGetSystemTick();
    fepor::rt::log_printf("render: ready, swapchain %ux%u, EFB %ux%u\n",
                          (unsigned)width_, (unsigned)height_, (unsigned)efbW_, (unsigned)efbH_);
    return true;
}

void Renderer::destroy() {
    if (queue) dkQueueWaitIdle(queue);
    destroy_swapchain();
    for (auto& s : slots_) {
        if (s.cb) {
            dkCmdBufDestroy(s.cb);
            s.cb = nullptr;
        }
        if (s.cmdMem) {
            dkMemBlockDestroy(s.cmdMem);
            s.cmdMem = nullptr;
        }
        if (s.dataMem) {
            dkMemBlockDestroy(s.dataMem);
            s.dataMem = nullptr;
        }
    }
    if (efbPool_.mem) {
        dkMemBlockDestroy(efbPool_.mem);
        efbPool_.mem = nullptr;
    }
    if (copyPool_.mem) {
        dkMemBlockDestroy(copyPool_.mem);
        copyPool_.mem = nullptr;
    }
    if (overlayPool_.mem) {
        dkMemBlockDestroy(overlayPool_.mem);
        overlayPool_.mem = nullptr;
    }
    if (imgPool_.mem) {
        dkMemBlockDestroy(imgPool_.mem);
        imgPool_.mem = nullptr;
    }
    if (miscMem_) {
        dkMemBlockDestroy(miscMem_);
        miscMem_ = nullptr;
    }
    if (codeMem_) {
        dkMemBlockDestroy(codeMem_);
        codeMem_ = nullptr;
    }
    if (queue) {
        dkQueueDestroy(queue);
        queue = nullptr;
    }
    if (device_) {
        dkDeviceDestroy(device_);
        device_ = nullptr;
    }
    shaderCacheBufs_.clear();
}

// Load one shader from the SD cache folder when its valid cache file matches
// this build's embedded DKSH bytes; otherwise write (or refresh) the cache file
// from the embedded copy. A missing SD card or a read-only folder only counts
// a failed write; the embedded shader is still used.
bool Renderer::load_cached_shader(const char* name, const unsigned char* data, uint32_t size, DkShader& out) {
    const uint64_t hash = shader_hash(data, size);
    char path[192];
    std::snprintf(path, sizeof path, "%s/%s.dksh", kShaderCacheDir, name);
    if (FILE* f = std::fopen(path, "rb")) {
        ShaderCacheHeader h{};
        bool ok = std::fread(&h, 1, sizeof h, f) == sizeof h && h.magic == kShaderCacheMagic &&
                  h.version == kShaderCacheVersion && h.size == size && h.hash == hash;
        if (ok) {
            shaderCacheBufs_.emplace_back((size_t)size);
            std::vector<unsigned char>& buf = shaderCacheBufs_.back();
            // Hash the bytes actually read: a damaged payload must fall back
            // to the embedded copy, not load half-valid code.
            ok = std::fread(buf.data(), 1, size, f) == size && shader_hash(buf.data(), size) == hash;
            if (ok) {
                DkshHeader dh{};
                ok = size >= sizeof dh;
                if (ok) std::memcpy(&dh, buf.data(), sizeof dh);
                ok = ok && dh.magic == kDkshMagic && dh.control_sz >= sizeof dh &&
                     (uint64_t)dh.control_sz + dh.code_sz <= size && load_shader_bytes(buf.data(), size, out);
            }
            if (!ok) shaderCacheBufs_.pop_back();
        }
        std::fclose(f);
        if (ok) {
            shaderCacheHits_++;
            return true;
        }
    }
    auto write_at = [&](const char* to) {
        FILE* f = std::fopen(to, "wb");
        if (!f) return false;
        const ShaderCacheHeader h{kShaderCacheMagic, kShaderCacheVersion, 0, size, 0, hash};
        bool ok = std::fwrite(&h, 1, sizeof h, f) == sizeof h && std::fwrite(data, 1, size, f) == size;
        if (std::fclose(f) != 0) ok = false;
        return ok;
    };
    // Write the cache file through a temporary name so a power loss cannot
    // leave a half-written file that would fail the hash check on every boot.
    const std::string tmp = std::string(path) + ".tmp";
    bool written = false;
    if (write_at(tmp.c_str())) {
        if (std::rename(tmp.c_str(), path) == 0) written = true;
        else std::remove(tmp.c_str());
    }
    if (!written) written = write_at(path);  // no rename support (or the temporary file failed)
    if (written) shaderCacheWrites_++;
    else shaderCacheFails_++;
    return load_shader_bytes(data, size, out);
}

bool Renderer::load_shader_bytes(const unsigned char* data, uint32_t size, DkShader& out) {
    if (size < sizeof(DkshHeader)) return false;
    DkshHeader h;
    std::memcpy(&h, data, sizeof h);
    if (h.magic != kDkshMagic || h.control_sz < sizeof h || (uint64_t)h.control_sz + h.code_sz > size) return false;
    codeUsed_ = (codeUsed_ + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
    if (codeUsed_ + h.code_sz > kCodeMemSize) return false;
    std::memcpy((uint8_t*)dkMemBlockGetCpuAddr(codeMem_) + codeUsed_, data + h.control_sz, h.code_sz);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, codeMem_, codeUsed_);
    sm.control = data;
    sm.programId = 0;
    dkShaderInitialize(&out, &sm);
    codeUsed_ += h.code_sz;
    return dkShaderIsValid(&out);
}

bool Renderer::create_efb() {
    ImageSpec specs[3];
    efb_image_specs(efbW_, efbH_, specs);
    DkImage* imgs[3] = {&efbColor_, &efbDepth_, &whiteImg_};
    DkImageView* views[3] = {&efbColorView_, &efbDepthView_, &whiteView_};
    for (uint32_t i = 0; i < 3; i++) {
        if (!efbPool_.make(device_, specs[i].format, specs[i].flags, specs[i].width, specs[i].height, *imgs[i],
                           *views[i]))
            return false;
    }
    return true;
}

// EFB-copy images are 640x528 guest pixels times the resolution scale, one
// texel per texel. Resolution changes recreate this pool (the scale differs)
// and bump the sink's EFB epoch so old copy ids are dropped.
bool Renderer::create_copies() {
    const ImageSpec spec = copy_image_spec(copyImgW_, copyImgH_);
    for (uint32_t i = 0; i < kCopySlots; i++) {
        if (!copyPool_.make(device_, spec.format, spec.flags, spec.width, spec.height, copyImg_[i], copyView_[i]))
            return false;
        copyW_[i] = copyImgW_;
        copyH_[i] = copyImgH_;
        copyId_[i] = -1;
    }
    return true;
}

bool Renderer::init_descriptors() {
    DkMemBlock cm = nullptr;
    {
        DkMemBlockMaker m;
        dkMemBlockMakerDefaults(&m, device_, 64 * 1024);
        m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        cm = dkMemBlockCreate(&m);
    }
    DkCmdBufMaker bm;
    dkCmdBufMakerDefaults(&bm, device_);
    DkCmdBuf cb = dkCmdBufCreate(&bm);
    if (!cm || !cb) {
        if (cm) dkMemBlockDestroy(cm);
        if (cb) dkCmdBufDestroy(cb);
        return false;
    }
    dkCmdBufAddMemory(cb, cm, 0, 64 * 1024);

    // white 1x1 image from the white pixel in the misc block
    const uint32_t white = 0xFFFFFFFFu;
    std::memcpy(miscCpu_ + kMiscWhite, &white, 4);
    {
        DkCopyBuf src{miscGpu_ + kMiscWhite, 0, 0};
        DkImageRect rect{0, 0, 0, 1, 1, 1};
        dkCmdBufCopyBufferToImage(cb, &src, &whiteView_, &rect, 0);
    }
    auto put_img = [&](uint32_t id, const DkImageView& v) {
        DkImageDescriptor d;
        dkImageDescriptorInitialize(&d, &v, false, false);
        dkCmdBufPushData(cb, miscGpu_ + kMiscImageSet + id * kDescSize, &d, kDescSize);
    };
    put_img(kDescWhite, whiteView_);
    put_img(kDescEfb, efbColorView_);
    for (uint32_t i = 0; i < kCopySlots; i++) put_img(kDescCopyBase + i, copyView_[i]);
    put_img(kDescOverlay, overlayView_);
    for (int ws = 0; ws < 3; ws++) {
        for (int wt = 0; wt < 3; wt++) {
            for (int lin = 0; lin < 2; lin++) {
                DkSampler s;
                dkSamplerDefaults(&s);
                s.minFilter = lin ? DkFilter_Linear : DkFilter_Nearest;
                s.magFilter = lin ? DkFilter_Linear : DkFilter_Nearest;
                s.mipFilter = DkMipFilter_None;
                const DkWrapMode modes[3] = {DkWrapMode_ClampToEdge, DkWrapMode_Repeat, DkWrapMode_MirroredRepeat};
                s.wrapMode[0] = modes[ws];
                s.wrapMode[1] = modes[wt];
                s.wrapMode[2] = DkWrapMode_Repeat;
                DkSamplerDescriptor sd;
                dkSamplerDescriptorInitialize(&sd, &s);
                const uint32_t id = (uint32_t)((ws * 3 + wt) * 2 + lin);
                dkCmdBufPushData(cb, miscGpu_ + kMiscSamplerSet + id * kDescSize, &sd, kDescSize);
            }
        }
    }
    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    dkCmdBufBarrier(cb, DkBarrier_None, DkInvalidateFlags_Descriptors);
    DkCmdList list = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(queue, list);
    dkQueueWaitIdle(queue);
    dkCmdBufDestroy(cb);
    dkMemBlockDestroy(cm);
    return true;
}

bool Renderer::create_swapchain() {
    NWindow* const nw = nwindowGetDefault();
    const AppletOperationMode mode = appletGetOperationMode();
    width_ = mode == AppletOperationMode_Console ? 1920 : 1280;
    height_ = mode == AppletOperationMode_Console ? 1080 : 720;
    if (R_FAILED(nwindowSetDimensions(nw, width_, height_))) {
        fepor::rt::log_printf("render: nwindowSetDimensions(%ux%u) failed\n", (unsigned)width_, (unsigned)height_);
    }
    u32 ww = 0, wh = 0;
    if (R_SUCCEEDED(nwindowGetDimensions(nw, &ww, &wh)) && ww && wh) {
        width_ = ww;
        height_ = wh;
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
    DkMemBlockMaker im;
    dkMemBlockMakerDefaults(&im, device_, stride * kSwapImages);
    im.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    swapMem_ = dkMemBlockCreate(&im);
    if (!swapMem_) return false;
    DkImage const* ptrs[kSwapImages];
    for (uint32_t i = 0; i < kSwapImages; i++) {
        dkImageInitialize(&swapImg_[i], &layout, swapMem_, i * stride);
        ptrs[i] = &swapImg_[i];
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, device_, nw, ptrs, kSwapImages);
    swapchain_ = dkSwapchainCreate(&sm);
    if (!swapchain_) {
        dkMemBlockDestroy(swapMem_);
        swapMem_ = nullptr;
        return false;
    }
    return true;
}

void Renderer::destroy_swapchain() {
    if (queue) dkQueueWaitIdle(queue);
    if (swapchain_) {
        dkSwapchainDestroy(swapchain_);
        swapchain_ = nullptr;
    }
    if (swapMem_) {
        dkMemBlockDestroy(swapMem_);
        swapMem_ = nullptr;
    }
    frameActive_ = false;
}

bool Renderer::resize() {
    if (!device_ || !queue) return false;
    destroy_swapchain();
    const bool ok = create_swapchain();
    fepor::rt::log_printf("render: operation mode changed, swapchain %ux%u %s\n", (unsigned)width_, (unsigned)height_,
                 ok ? "ok" : "FAILED");
    return ok;
}

bool Renderer::set_resolution(int index) {
    if (!device_ || !queue) return false;
    if (index < 0 || index > 2) return false;
    if (index == resIndex_) return true;
    dkQueueWaitIdle(queue);
    for (auto& s : slots_) dkFenceWait(&s.fence, -1);
    frameActive_ = false;
    if (efbPool_.mem) {
        dkMemBlockDestroy(efbPool_.mem);
        efbPool_.mem = nullptr;
        efbPool_.used = 0;
        efbPool_.size = 0;
    }
    if (copyPool_.mem) {
        dkMemBlockDestroy(copyPool_.mem);
        copyPool_.mem = nullptr;
        copyPool_.used = 0;
        copyPool_.size = 0;
    }
    resIndex_ = index;
    update_efb_dims();
    copyImgW_ = efbW_;
    copyImgH_ = efbH_;
    if (!efbPool_.create(device_, efb_pool_size()) || !create_efb() ||
        !copyPool_.create(device_, copy_pool_size()) || !create_copies()) {
        fepor::rt::log_printf("render: internal resolution change failed\n");
        return false;
    }
    if (!init_descriptors()) {
        fepor::rt::log_printf("render: internal resolution descriptors failed\n");
        return false;
    }
    // Copy images were recreated: tell the sink to drop old EFB copy ids.
    if (queue_) queue_->bump_efb_epoch();
    for (auto& s : slots_) invalidate_draw_cache(s);
    fepor::rt::log_printf("render: internal resolution %s, EFB %ux%u\n",
                          resolution_label(resIndex_), (unsigned)efbW_, (unsigned)efbH_);
    return true;
}

void Renderer::invalidate_draw_cache(Slot& s) {
    s.hasShaders = false;
    s.hasAttr = false;
    s.keyCull = 0xFFFFFFFFu;
    s.keyBm = 0xFFFFFFFFu;
    s.keyZm = 0xFFFFFFFFu;
    s.hasScissor = false;
    s.hasStBind = false;
    s.hasStateKey = false;  // the canvas size in the state block may have changed
    s.hasVp = false;
    s.hasVpBind = false;
    s.hasTex = false;
}

void Renderer::update_menu() {
    const MenuState& ms = menu_state();
    const uint32_t rev = ms.revision.load(std::memory_order_relaxed);
    if (rev == overlayRevision_) return;
    overlayRevision_ = rev;
    overlayPixels_.resize((size_t)kMenuTextureW * kMenuTextureH * 4);
    menu_render_overlay(overlayPixels_.data());
    overlayDirty_ = true;
}

uint8_t* Renderer::alloc_ubo(uint32_t bytes, DkGpuAddr& addr) {
    Slot& s = slots_[curSlot_];
    const uint32_t off = s.uboUsed;
    const uint32_t adv = (bytes + 255u) & ~255u;
    s.uboUsed += adv;
    addr = s.gpu + kUboOff + off;
    return s.cpu + kUboOff + off;
}

void Renderer::bind_efb_targets(DkCmdBuf cb) {
    DkImageView const* targets[1] = {&efbColorView_};
    dkCmdBufBindRenderTargets(cb, targets, 1, &efbDepthView_);
}

void Renderer::restore_efb_state(DkCmdBuf cb) {
    bind_efb_targets(cb);
    DkViewport vp{0.0f, 0.0f, efbWf_, efbHf_, 0.0f, 1.0f};
    DkScissor sc{0, 0, efbW_, efbH_};
    dkCmdBufSetViewports(cb, 0, &vp, 1);
    dkCmdBufSetScissors(cb, 0, &sc, 1);
}

bool Renderer::begin_frame() {
    if (frameActive_) return true;
    Slot& s = slots_[curSlot_];
    {
        g_render_phase.store(1, std::memory_order_relaxed);
        const uint64_t fw0 = armGetSystemTick();
        dkFenceWait(&s.fence, -1);
        fenceNs_ += armGetSystemTick() - fw0;
        g_render_phase.store(0, std::memory_order_relaxed);
    }
    if (needTexReset_) reset_textures();
    dkCmdBufClear(s.cb);
    dkCmdBufAddMemory(s.cb, s.cmdMem, 0, kCmdMemSize);
    s.uboUsed = s.vtxUsed = s.stagingUsed = 0;
    DkCmdBuf cb = s.cb;
    dkCmdBufBindImageDescriptorSet(cb, miscGpu_ + kMiscImageSet, kMaxImageDescs);
    dkCmdBufBindSamplerDescriptorSet(cb, miscGpu_ + kMiscSamplerSet, kNumSamplers);
    DkMultisampleState ms{};
    dkMultisampleStateDefaults(&ms);
    dkCmdBufBindMultisampleState(cb, &ms);
    DkRasterizerState rs{};
    dkRasterizerStateDefaults(&rs);
    DkColorState cs{};
    dkColorStateDefaults(&cs);
    DkColorWriteState cws{};
    dkColorWriteStateDefaults(&cws);
    DkDepthStencilState dss{};
    dkDepthStencilStateDefaults(&dss);
    dkCmdBufBindRasterizerState(cb, &rs);
    dkCmdBufBindColorState(cb, &cs);
    dkCmdBufBindColorWriteState(cb, &cws);
    dkCmdBufBindDepthStencilState(cb, &dss);
    restore_efb_state(cb);
    s.hasStateKey = false;
    s.hasVp = false;
    s.hasVpBind = false;
    s.hasStBind = false;
    s.hasShaders = false;
    s.hasAttr = false;
    s.keyCull = 0xFFFFFFFFu;
    s.keyBm = 0xFFFFFFFFu;
    s.keyZm = 0xFFFFFFFFu;
    s.hasScissor = true;
    s.scissor = DkScissor{0, 0, efbW_, efbH_};
    s.hasTex = false;
    frameActive_ = true;
    return true;
}

void Renderer::flush_data(Slot& s) {
    if (s.uboUsed) dkMemBlockFlushCpuCache(s.dataMem, kUboOff, s.uboUsed);
    if (s.vtxUsed) dkMemBlockFlushCpuCache(s.dataMem, kVtxOff, s.vtxUsed);
    if (s.stagingUsed) dkMemBlockFlushCpuCache(s.dataMem, kStagingOff, s.stagingUsed);
}

// End the current command list without presenting (frame data regions full):
// submit it and continue the same game frame on the other slot.
void Renderer::flush_list() {
    if (!frameActive_) return;
    Slot& s = slots_[curSlot_];
    // Pending invalidations go into this list: the next list (other slot) would
    // otherwise sample images or descriptors written here without an invalidation.
    if (texBarrier_) {
        dkCmdBufBarrier(s.cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
        texBarrier_ = false;
    }
    if (descDirty_) {
        dkCmdBufBarrier(s.cb, DkBarrier_None, DkInvalidateFlags_Descriptors);
        descDirty_ = false;
    }
    dkCmdBufSignalFence(s.cb, &s.fence, false);
    flush_data(s);
    DkCmdList list = dkCmdBufFinishList(s.cb);
    dkQueueSubmitCommands(queue, list);
    curSlot_ = (curSlot_ + 1) % kFrames;
    frameActive_ = false;
}

bool Renderer::reserve(uint32_t ubo_bytes, uint32_t vtx_bytes) {
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!frameActive_) begin_frame();
        Slot& s = slots_[curSlot_];
        if (s.uboUsed + ubo_bytes <= kUboSize && s.vtxUsed + vtx_bytes <= kVtxSize) return true;
        if (!warnedUbo_) {
            warnedUbo_ = true;
            fepor::rt::log_printf("render: frame data full (ubo %u, vtx %u): starting a new command list mid-frame\n",
                         (unsigned)s.uboUsed, (unsigned)s.vtxUsed);
        }
        flush_list();
    }
    return false;
}

void Renderer::reset_textures() {
    g_render_phase.store(5, std::memory_order_relaxed);
    for (auto& s : slots_) dkFenceWait(&s.fence, -1);
    g_render_phase.store(0, std::memory_order_relaxed);
    texResets_++;
    texMap_.clear();
    std::memset(texUidKey_, 0, sizeof texUidKey_);
    imgPool_.used = 0;
    nextDesc_ = kDescTexBase;
    needTexReset_ = false;
    texImages_ = 0;
    frameActive_ = false;
}

uint32_t Renderer::gpu_texture(const std::shared_ptr<const TexSnap>& snap) {
    if (!snap || snap->w == 0 || snap->h == 0) return kDescWhite;
    if (needTexReset_ && texMap_.size() > 1600) {
        texMap_.clear();  // bound the map for long FMV streams
        std::memset(texUidKey_, 0, sizeof texUidKey_);
    }
    if (snap->w == 1 && snap->h == 1) return kDescWhite;
    const uint32_t ucache = (uint32_t)(snap->uid * 2654435761u) & 255u;
    if (texUidKey_[ucache] == snap->uid) {
        texHits_++;
        return texUidDesc_[ucache];
    }
    auto it = texMap_.find(snap->uid);
    if (it != texMap_.end()) {
        texHits_++;
        texUidKey_[ucache] = snap->uid;
        texUidDesc_[ucache] = it->second.desc;
        return it->second.desc;
    }
    Slot& s = slots_[curSlot_];
    if (nextDesc_ >= kMaxImageDescs) {
        needTexReset_ = true;
        return kDescWhite;
    }
    const size_t bytes = (size_t)snap->w * snap->h * 4u;
    const uint32_t st = (s.stagingUsed + 63u) & ~63u;
    if (st + bytes > kStagingSize) {
        if (!warnedStage_) {
            warnedStage_ = true;
            fepor::rt::log_printf("render: texture staging full in one frame (%u bytes); new textures skipped\n",
                         (unsigned)bytes);
        }
        return kDescWhite;
    }
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, device_);
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = snap->w;
    lm.dimensions[1] = snap->h;
    lm.dimensions[2] = 1;
    // deko3d 0.5.0 tile height bug: the layout shrinks the tile height for an
    // image shorter than the auto-picked tile (the 112x8 window fill got two
    // GOBs), but the copy engine and the image descriptor use the unshrunk
    // height, which showed as alternating transparent columns. Give the shrunk
    // tile as a custom tile size.
    {
        const uint32_t rows = snap->h;
        const uint32_t gobs = (rows + rows / 2 + 7) / 8;
        const uint32_t tile = gobs >= 16 ? 4 : gobs >= 8 ? 3 : gobs >= 4 ? 2 : gobs >= 2 ? 1 : 0;
        uint32_t shrunk = tile;
        while (shrunk && (8u << (shrunk - 1)) >= rows) shrunk--;
        if (shrunk != tile) {
            lm.flags |= DkImageFlags_CustomTileSize;
            lm.tileSize = (DkTileSize)shrunk;
        }
    }
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const uint32_t sz = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t al = dkImageLayoutGetAlignment(&layout);
    const uint32_t off = (imgPool_.used + al - 1) / al * al;
    if (off + sz > imgPool_.size) {
        needTexReset_ = true;
        if (!warnedImg_) {
            warnedImg_ = true;
            fepor::rt::log_printf("render: texture image memory full; textures will reload\n");
        }
        return kDescWhite;
    }
    const uint64_t tu0 = fepor::rt::profile_ns();
    DkImage img;
    dkImageInitialize(&img, &layout, imgPool_.mem, off);
    imgPool_.used = off + sz;
    DkImageView view;
    dkImageViewDefaults(&view, &img);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    const uint32_t id = nextDesc_++;
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;
    uint8_t* dst = s.cpu + kStagingOff + st;
    std::memcpy(dst, snap->rgba.data(), bytes);
    s.stagingUsed = (uint32_t)(st + bytes);
    DkCopyBuf src{s.gpu + kStagingOff + st, 0, 0};
    DkImageRect rect{0, 0, 0, snap->w, snap->h, 1};
    dkCmdBufCopyBufferToImage(s.cb, &src, &view, &rect, 0);
    texUploadNs_ += fepor::rt::profile_ns() - tu0;
    texUploadBytes_ += bytes;
    texBarrier_ = true;
    texMap_.emplace(snap->uid, GpuTex{id, snap});
    texUidKey_[ucache] = snap->uid;
    texUidDesc_[ucache] = id;
    texImages_++;
    windowTex_++;
    return id;
}

bool Renderer::on_draw(const Event& ev) {
    if (!ev.state) return true;
    const fepor::rt::GxRenderState& st = *ev.state;
    const uint32_t stages = std::min<uint32_t>(st.num_tev_stages, 16);
    uint32_t nuv = 0;
    uint32_t usedMaps = 0;
    for (uint32_t n = 0; n < stages; n++) {
        if (st.tev[n].tex_enable) {
            nuv = std::max<uint32_t>(nuv, (uint32_t)(st.tev[n].texcoord & 7) + 1);
            usedMaps |= 1u << (st.tev[n].texmap & 7);
        }
    }

    const size_t n = ev.verts.size();
    DkPrimitive prim = DkPrimitive_Triangles;
    size_t out_n = 0;
    switch (ev.prim) {
        case fepor::rt::GxPrim::Quads:
            if (n < 4) return true;
            out_n = (n / 4) * 6;
            prim = DkPrimitive_Triangles;
            break;
        case fepor::rt::GxPrim::Triangles:
            if (n < 3) return true;
            out_n = n - n % 3;
            prim = DkPrimitive_Triangles;
            break;
        case fepor::rt::GxPrim::TriangleStrip:
        case fepor::rt::GxPrim::TriangleFan:
            if (n < 3) return true;
            out_n = n;
            prim = ev.prim == fepor::rt::GxPrim::TriangleStrip ? DkPrimitive_TriangleStrip : DkPrimitive_TriangleFan;
            break;
        case fepor::rt::GxPrim::Lines:
            if (n < 2) return true;
            out_n = n - n % 2;
            prim = DkPrimitive_Lines;
            break;
        case fepor::rt::GxPrim::LineStrip:
            if (n < 2) return true;
            out_n = n;
            prim = DkPrimitive_LineStrip;
            break;
        case fepor::rt::GxPrim::Points:
            out_n = n;
            prim = DkPrimitive_Points;
            break;
    }
    if (out_n == 0) return true;
    // A scissor with no height clips every pixel (text boxes opening or
    // closing, clipped marquee strips): skip the span probe and all state work.
    if (st.scissor[3] <= 0) return true;

    const int scale = (int)efb_scale(resIndex_);
    // scissor (guest pixels) scaled to the full EFB canvas
    const int gx0 = std::max(0, (int)st.scissor[0]);
    const int gy0 = std::max(0, (int)st.scissor[1]);
    const int gx1 = std::min((int)fepor::rt::kEfbW - 1, (int)st.scissor[0] + (int)st.scissor[2] - 1);
    const int gy1 = std::min((int)fepor::rt::kEfbH - 1, (int)st.scissor[1] + (int)st.scissor[3] - 1);
    if (gx0 > gx1 || gy0 > gy1) return true;
    const int sx0 = std::clamp(gx0 * scale, 0, (int)efbW_ - 1);
    const int sy0 = std::clamp(gy0 * scale, 0, (int)efbH_ - 1);
    const int sx1 = std::clamp((gx1 + 1) * scale - 1, 0, (int)efbW_ - 1);
    const int sy1 = std::clamp((gy1 + 1) * scale - 1, 0, (int)efbH_ - 1);
    if (sx0 > sx1 || sy0 > sy1) return true;

    const uint32_t stride = 24u + 12u * nuv;
    const size_t vbytes = out_n * stride;
    if (vbytes > kVtxSize - 16) return true;
    if (!reserve(2048, (uint32_t)((vbytes + 15) & ~15u))) {
        skipped_++;
        return true;
    }
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;

    // vertices: pos f32x4, colours unorm8x4, nuv texture coordinate sets f32x3
    uint8_t* vdst = s.cpu + kVtxOff + s.vtxUsed;
    const DkGpuAddr vgpu = s.gpu + kVtxOff + s.vtxUsed;
    s.vtxUsed += (uint32_t)((vbytes + 15) & ~15u);
    auto put = [&](size_t idx) {
        const GxVertex& v = ev.verts[idx];
        uint8_t* p = vdst;
        float pos[4] = {v.pos[0], v.pos[1], v.pos[2], v.pos[3]};
        std::memcpy(p, pos, 16);
        for (int k = 0; k < 4; k++) p[16 + k] = color_byte(v.col[0][k]);
        for (int k = 0; k < 4; k++) p[20 + k] = color_byte(v.col[1][k]);
        for (uint32_t k = 0; k < nuv; k++) {
            float uv[3] = {v.uv[k][0], v.uv[k][1], v.uv[k][2]};
            std::memcpy(p + 24 + 12 * k, uv, 12);
        }
        vdst += stride;
    };
    if (ev.prim == fepor::rt::GxPrim::Quads) {
        // GX quads: (0,1,2) and (0,2,3) (same split as the software renderer)
        for (size_t q = 0; q + 3 < n; q += 4) {
            put(q);
            put(q + 1);
            put(q + 2);
            put(q);
            put(q + 2);
            put(q + 3);
        }
    } else {
        for (size_t i = 0; i < out_n; i++) put(i);
    }

    if (stages >= 3) movieDraws_++;
    // textures
    DkResHandle handles[8];
    const bool dbg = texDbg_ < 4 && (ev.used_tex & (ev.used_tex - 1)) != 0;  // >= 2 maps
    if (dbg) {
        texDbg_++;
        fepor::rt::log_printf("draw: prim %d verts %u stride %u stages %u used %02x cull %u blend %04x zmode %04x "
                              "acomp %08x scissor %d,%d,%d,%d vp %.3f %.3f %.3f %.3f\n",
                              (int)ev.prim, (unsigned)n, (unsigned)stride, (unsigned)stages, (unsigned)ev.used_tex,
                              (unsigned)st.cull, (unsigned)st.blend_mode, (unsigned)st.z_mode,
                              (unsigned)st.alpha_compare, gx0, gy0, gx1, gy1, st.viewport[0], st.viewport[1],
                              st.viewport[2], st.viewport[3]);
    }
    const bool fastFs = stages == 1;
    const uint32_t fastMode = fastFs ? fast_mode_for(st) : 0;
    const bool shadowFs = stages == 2 && is_shadow_2stage(st);
    // 4 = tev5, 5 = tev4, 6 = tev3, 7 = tev2 (specialised multi-stage shaders)
    uint32_t tevKind = 0;
    if (!fastFs && !shadowFs && swap0_identity(st)) {
        if (stages == 5 && is_tev5(st)) tevKind = 4;
        else if (stages == 4 && is_tev4(st)) tevKind = 5;
        else if (stages == 3 && is_tev3(st)) tevKind = 6;
        else if (stages == 2 && is_tev2(st)) tevKind = 7;
    }
    const uint32_t shaderKind = fastMode ? 2u : fastFs ? 1u : shadowFs ? 3u : tevKind;
    g_render_last_stages.store(stages, std::memory_order_relaxed);
    g_render_last_shader.store(shaderKind, std::memory_order_relaxed);
    if (shaderKind == 2) fastDraws_++;
    else if (shaderKind == 1) oneDraws_++;
    else if (shaderKind == 3) shadowDraws_++;
    else if (shaderKind >= 4) tevDraws_++;
    else genDraws_++;
    uint32_t uvPick = 0;
    float tex[8][4];
    for (int m = 0; m < 8; m++) {
        uint32_t imgId = kDescWhite;
        uint32_t sampId = 0;
        float us = 1.0f, vs = 1.0f;
        float copyMode = 0.0f, wrapPack = 0.0f;
        if ((ev.used_tex & (1u << m)) != 0) {
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            const bool linear = (td.mag_linear | td.min_linear) != 0;
            sampId = sampler_id(td.wrap_s, td.wrap_t, linear);
            if (ev.efb_tex[m] >= 0) {
                const uint32_t slotc = (uint32_t)(ev.efb_tex[m] % (int32_t)kCopySlots);
                if (copyId_[slotc] != ev.efb_tex[m]) copyClobbers_++;
                imgId = kDescCopyBase + slotc;
                // the copy sits at the top-left of the copy image; the fragment
                // shader wraps in copy space and clamps to this rect
                us = (float)copyW_[slotc] / (float)copyImgW_;
                vs = (float)copyH_[slotc] / (float)copyImgH_;
                copyMode = 1.0f;
                wrapPack = (float)((uint32_t)(td.wrap_s & 3u) | ((uint32_t)(td.wrap_t & 3u) << 2));
            } else {
                imgId = gpu_texture(ev.snap[m]);
            }
        }
        if ((ev.used_tex & (1u << m)) && copyMode == 0.0f) {
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            us *= td.uv_s;
            vs *= td.uv_t;
        }
        tex[m][0] = us;
        tex[m][1] = vs;
        tex[m][2] = copyMode;
        tex[m][3] = wrapPack;
        handles[m] = dkMakeTextureHandle(imgId, sampId);
        if (dbg && (ev.used_tex & (1u << m)) != 0) {
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            const fepor::rt::TexSnap* sn = ev.snap[m].get();
            if (sn && sn->rgba.size() >= 4)
                fepor::rt::log_printf("  map%d %ux%u fmt %u wrap %u/%u lin %u | efb %d snap %p uid %llu px %u,%u,%u,%u | img %u samp %u\n",
                                      m, (unsigned)td.width, (unsigned)td.height, (unsigned)td.format,
                                      (unsigned)td.wrap_s, (unsigned)td.wrap_t, (unsigned)(td.mag_linear | td.min_linear),
                                      (int)ev.efb_tex[m], (const void*)sn, (unsigned long long)sn->uid, sn->rgba[0],
                                      sn->rgba[1], sn->rgba[2], sn->rgba[3], (unsigned)imgId, (unsigned)sampId);
            else
                fepor::rt::log_printf("  map%d %ux%u fmt %u | efb %d snap %p | img %u samp %u\n", m,
                                      (unsigned)td.width, (unsigned)td.height, (unsigned)td.format, (int)ev.efb_tex[m],
                                      (const void*)sn, (unsigned)imgId, (unsigned)sampId);
        }
    }
    // One-stage fast shader: it samples tex0 and interpolates one uv set, so
    // bind the stage's texture map there and pass its texcoord index.
    if (fastFs && st.tev[0].tex_enable) {
        const int m0 = st.tev[0].texmap & 7;
        handles[0] = handles[m0];
        uvPick = (uint32_t)(st.tev[0].texcoord & 7);
    }
    if (dbg && !ev.verts.empty()) {
        const GxVertex& v = ev.verts[0];
        fepor::rt::log_printf("  v0 pos %.3f %.3f %.3f %.3f c0 %.3f %.3f %.3f %.3f uv0 %.4f %.4f %.2f uv1 %.4f %.4f %.2f\n",
                              v.pos[0], v.pos[1], v.pos[2], v.pos[3], v.col[0][0], v.col[0][1], v.col[0][2],
                              v.col[0][3], v.uv[0][0], v.uv[0][1], v.uv[0][2], v.uv[1][0], v.uv[1][1], v.uv[1][2]);
    }

    // Short dump of large single-map UI quads (status panels, dialog windows),
    // not the full-screen I4 fade quads that run at boot.
    // Skip this diagnostic scan completely after the first 8 UI draws.
    const bool uiDbg = uiDbg_ < 8 && stages <= 2 && n <= 8 && ev.used_tex != 0 &&
                       (ev.used_tex & (ev.used_tex - 1)) == 0 &&
                       (long long)(gx1 - gx0 + 1) * (gy1 - gy0 + 1) >= 16000;
    if (uiDbg) {
        bool fullscreenFade = false;
        for (int m = 0; m < 8; m++) {
            if ((ev.used_tex & (1u << m)) == 0) continue;
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            if (td.format == 0 && td.width == 608 && td.height == 448) fullscreenFade = true;
        }
        if (!fullscreenFade) {
        uiDbg_++;
        fepor::rt::log_printf("ui draw: prim %d n %u stages %u used %02x scissor %d,%d..%d,%d blend %04x zmode %04x cull %u\n",
                              (int)ev.prim, (unsigned)n, (unsigned)stages, (unsigned)ev.used_tex, gx0, gy0, gx1, gy1,
                              (unsigned)st.blend_mode, (unsigned)st.z_mode, (unsigned)st.cull);
        for (uint32_t k = 0; k < stages; k++)
            fepor::rt::log_printf("  st%u cen %08x aen %08x tex %u map %u coord %u chan %u kc %u ka %u\n", k,
                                  st.tev[k].color_env, st.tev[k].alpha_env, st.tev[k].tex_enable,
                                  st.tev[k].texmap, st.tev[k].texcoord, st.tev[k].chan, st.tev[k].konst_color,
                                  st.tev[k].konst_alpha);
        for (int m = 0; m < 8; m++) {
            if ((ev.used_tex & (1u << m)) == 0) continue;
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            fepor::rt::log_printf("  map%d %ux%u fmt %u wrap %u/%u lin %u/%u uvscale %.4f/%.4f efb %d\n", m,
                                  (unsigned)td.width, (unsigned)td.height, (unsigned)td.format, (unsigned)td.wrap_s,
                                  (unsigned)td.wrap_t, (unsigned)td.mag_linear, (unsigned)td.min_linear, td.uv_s,
                                  td.uv_t, (int)ev.efb_tex[m]);
            const fepor::rt::TexSnap* sn = ev.snap[m].get();
            if (sn && sn->w && sn->h && sn->rgba.size() >= (size_t)sn->w * sn->h * 4) {
                char line[160];
                int at = 0;
                const uint32_t yy = sn->h / 2;
                for (int k = 0; k < 16; k++) {
                    const uint32_t xx = (uint32_t)((uint64_t)k * (sn->w - 1) / 15);
                    const uint8_t* px = &sn->rgba[((size_t)yy * sn->w + xx) * 4];
                    at += std::snprintf(line + at, sizeof line - (size_t)at, " %02x%02x%02x%02x", px[0], px[1], px[2],
                                        px[3]);
                    if (at > 130) break;
                }
                fepor::rt::log_printf("  px:%s\n", line);
            }
        }
        for (size_t k = 0; k < n && k < 4; k++) {
            const GxVertex& v = ev.verts[k];
            fepor::rt::log_printf("  v%zu pos %.2f %.2f %.2f %.2f c0 %.2f %.2f %.2f %.2f uv0 %.5f %.5f/%.3f uv1 %.5f %.5f/%.3f\n",
                                  k, v.pos[0], v.pos[1], v.pos[2], v.pos[3], v.col[0][0], v.col[0][1], v.col[0][2],
                                  v.col[0][3], v.uv[0][0], v.uv[0][1], v.uv[0][2], v.uv[1][0], v.uv[1][1], v.uv[1][2]);
        }
        }
    }

    if (texBarrier_) {
        dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
        texBarrier_ = false;
    }
    if (descDirty_) {
        dkCmdBufBarrier(cb, DkBarrier_None, DkInvalidateFlags_Descriptors);
        descDirty_ = false;
    }

    // Uniforms: reuse the vertex and state blocks of this slot when they match
    // the last draw (many draws share one TEV state; without this the 6 MB UBO
    // ring fills in about 4096 draws and the command list must be split).
    DkGpuAddr vpAddr, stAddr;
    if (s.hasVp && s.vpPick == uvPick && s.vp[0] == st.viewport[0] && s.vp[1] == st.viewport[1] &&
        s.vp[2] == st.viewport[2] && s.vp[3] == st.viewport[3]) {
        vpAddr = s.vpAddr;
    } else {
        uint8_t* pu = alloc_ubo(sizeof(VertUbo), vpAddr);
        VertUbo vubo{{st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3]},
                     {0.5f * (float)fepor::rt::kEfbW, 0, 0, 0},
                     {(float)uvPick, 0, 0, 0}};
        std::memcpy(pu, &vubo, sizeof vubo);
        s.hasVp = true;
        s.vpAddr = vpAddr;
        s.vpPick = uvPick;
        std::memcpy(s.vp, st.viewport, sizeof s.vp);
    }
    {
        StateKey key;
        uint32_t* kw = key.w;
        *kw++ = stages;
        *kw++ = fastMode;
        *kw++ = st.alpha_compare;
        for (int r = 0; r < 4; r++)
            for (int k = 0; k < 4; k++) *kw++ = (uint32_t)st.tev_regs[r][k];
        for (int r = 0; r < 4; r++)
            *kw++ = pack4(st.konst[r][0], st.konst[r][1], st.konst[r][2], st.konst[r][3]);
        for (int r = 0; r < 4; r++) *kw++ = pack4(st.swaps[r][0], st.swaps[r][1], st.swaps[r][2], st.swaps[r][3]);
        for (uint32_t n2 = 0; n2 < stages; n2++) {
            const GxTevStage& ts = st.tev[n2];
            *kw++ = ts.color_env;
            *kw++ = ts.alpha_env;
            *kw++ = pack4(ts.texmap, ts.texcoord, ts.tex_enable, ts.chan);
            *kw++ = pack4(ts.konst_color, ts.konst_alpha, 0, 0);
        }
        const uint32_t keyWords = (uint32_t)(kw - key.w);
        // Only the maps the active TEV stages reference affect the state
        // block; other maps of the draw (unused slots) can change freely
        // without forcing a rebuild of the 1648-byte block.
        bool texSame = true;
        for (int m = 0; m < 8 && texSame; m++) {
            if ((usedMaps & (1u << m)) != 0 && std::memcmp(tex[m], s.stateTex[m], sizeof tex[m]) != 0) texSame = false;
        }
        if (s.hasStateKey && s.stateKey.w[0] == stages && key.same_prefix(s.stateKey, keyWords) && texSame) {
            stAddr = s.stateAddr;
        } else {
            FeporStateBlock blk{};
            for (int r = 0; r < 4; r++)
                for (int k = 0; k < 4; k++) {
                    blk.regs[r][k] = (float)st.tev_regs[r][k] / 255.0f;
                    blk.konst[r][k] = (float)st.konst[r][k] / 255.0f;
                    blk.swaps[r][k] = (int32_t)(st.swaps[r][k] & 3);
                }
            const uint32_t ac = st.alpha_compare;
            blk.meta[0] = (int32_t)stages;
            blk.meta[1] = (int32_t)((ac >> 16) & 7);
            blk.meta[2] = (int32_t)((ac >> 19) & 7);
            blk.meta[3] = (int32_t)((ac >> 22) & 3);
            blk.aref[0] = (int32_t)(ac & 0xFF);
            blk.aref[1] = (int32_t)((ac >> 8) & 0xFF);
            for (uint32_t n2 = 0; n2 < stages; n2++) {
                const GxTevStage& ts = st.tev[n2];
                blk.cenv[n2][0] = (int32_t)ts.color_env;
                blk.aenv[n2][0] = (int32_t)ts.alpha_env;
                blk.stg[n2][0] = (int32_t)((ts.tex_enable ? 1u : 0u) | ((uint32_t)(ts.texmap & 7) << 1) |
                                           ((uint32_t)(ts.texcoord & 7) << 4) | ((uint32_t)(ts.chan & 3) << 7));
                blk.stg[n2][1] = (int32_t)ts.konst_color;
                blk.stg[n2][2] = (int32_t)ts.konst_alpha;
                blk.stg[n2][3] = (int32_t)(n2 == 0 ? fastMode : 0);
            }
            for (int m = 0; m < 8; m++) {
                for (int k = 0; k < 4; k++) blk.texscale[m][k] = tex[m][k];
            }
            if (fastFs && st.tev[0].tex_enable) {
                const int m0 = st.tev[0].texmap & 7;
                for (int k = 0; k < 4; k++) blk.texscale[0][k] = tex[m0][k];
            }
            blk.canvas[0] = 1.0f / (float)copyImgW_;
            blk.canvas[1] = 1.0f / (float)copyImgH_;
            // KONST argument per stage, resolved here so the fragment shader does not
            // decode the 5-bit selectors (same formulas as the TEV reference).
            auto k_frac = [](int sel) { return 1.0f - 0.125f * (float)sel; };
            auto k_comp = [&](int idx) {
                return (float)st.konst[(idx >> 2) & 3][idx & 3] / 255.0f;
            };
            for (uint32_t n2 = 0; n2 < stages; n2++) {
                const int kc = st.tev[n2].konst_color;
                float rgb[3] = {1.0f, 1.0f, 1.0f};
                if (kc <= 7) {
                    rgb[0] = rgb[1] = rgb[2] = k_frac(kc);
                } else if (kc >= 12 && kc <= 15) {
                    const int i = kc - 12;
                    rgb[0] = (float)st.konst[i][0] / 255.0f;
                    rgb[1] = (float)st.konst[i][1] / 255.0f;
                    rgb[2] = (float)st.konst[i][2] / 255.0f;
                } else if (kc >= 16 && kc <= 31) {
                    const int s2 = kc - 16;
                    rgb[0] = rgb[1] = rgb[2] = k_comp(((s2 & 3) << 2) | (s2 >> 2));
                }
                blk.kcol[n2][0] = rgb[0];
                blk.kcol[n2][1] = rgb[1];
                blk.kcol[n2][2] = rgb[2];
                blk.kcol[n2][3] = 1.0f;
                const int ka = st.tev[n2].konst_alpha;
                float av = 1.0f;
                if (ka <= 7) av = k_frac(ka);
                else if (ka >= 16 && ka <= 31) {
                    const int s2 = ka - 16;
                    av = k_comp(((s2 & 3) << 2) | (s2 >> 2));
                }
                blk.kalpha[n2][0] = av;
            }
            uint8_t* pu = alloc_ubo(sizeof(FeporStateBlock), stAddr);
            std::memcpy(pu, &blk, sizeof blk);
            std::memcpy(s.stateKey.w, key.w, keyWords * sizeof(uint32_t));
            std::memcpy(s.stateTex, tex, sizeof tex);
            s.stateAddr = stAddr;
            s.hasStateKey = true;
        }
    }
    if (!s.hasVpBind || s.boundVp != vpAddr) {
        dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, vpAddr, sizeof(VertUbo));
        s.hasVpBind = true;
        s.boundVp = vpAddr;
    }
    if (!s.hasStBind || s.boundSt != stAddr) {
        dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, stAddr, sizeof(FeporStateBlock));
        s.hasStBind = true;
        s.boundSt = stAddr;
    }

    if (!s.hasShaders || s.shaderKind != shaderKind) {
        const bool oneStage = shaderKind == 1 || shaderKind == 2;
        DkShader const* fs = shaderKind == 2 ? &fsFeporFast_ : shaderKind == 3 ? &fsShadow_
            : shaderKind == 4 ? &fsTev5_ : shaderKind == 5 ? &fsTev4_
            : shaderKind == 6 ? &fsTev3_ : shaderKind == 7 ? &fsTev2_
            : shaderKind == 1 ? &fsFepor1_ : &fsFepor_;
        DkShader const* shaders[2] = {oneStage ? &vsFepor1_ : &vsFepor_, fs};
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
        s.hasShaders = true;
        s.shaderKind = (uint8_t)shaderKind;
    }
    if (!s.hasTex || std::memcmp(s.texHandles, handles, sizeof handles) != 0) {
        dkCmdBufBindTextures(cb, DkStage_Fragment, 0, handles, 8);
        std::memcpy(s.texHandles, handles, sizeof handles);
        s.hasTex = true;
    }

    const DkScissor sc{(uint32_t)sx0, (uint32_t)sy0, (uint32_t)(sx1 - sx0 + 1), (uint32_t)(sy1 - sy0 + 1)};
    if (!s.hasScissor || std::memcmp(&s.scissor, &sc, sizeof sc) != 0) {
        dkCmdBufSetScissors(cb, 0, &sc, 1);
        s.hasScissor = true;
        s.scissor = sc;
    }

    // The built states depend only on these raw GX fields; skip building them when unchanged.
    if (s.keyCull != st.cull) {
        DkRasterizerState rs{};
        dkRasterizerStateDefaults(&rs);
        rs.cullMode = st.cull == 1 ? DkFace_Back : st.cull == 2 ? DkFace_Front : DkFace_None;
        rs.frontFace = DkFrontFace_CW;  // GX front faces are clockwise with the Y-down EFB origin
        rs.provokingVertex = DkProvokingVertex_Last;
        dkCmdBufBindRasterizerState(cb, &rs);
        s.keyCull = st.cull;
    }

    const uint32_t bm = st.blend_mode;
    if (s.keyBm != bm) {
        DkColorState cs{};
        dkColorStateDefaults(&cs);
        cs.blendEnableMask = (bm & 1) ? 1u : 0u;
        dkCmdBufBindColorState(cb, &cs);
        DkBlendState bs{};
        dkBlendStateDefaults(&bs);
        if (bm & 1) {
            const DkBlendOp op = ((bm >> 11) & 1) ? DkBlendOp_RevSub : DkBlendOp_Add;
            const DkBlendFactor fsrc = src_factor((bm >> 8) & 7);
            const DkBlendFactor fdst = dst_factor((bm >> 5) & 7);
            bs.colorBlendOp = op;
            bs.alphaBlendOp = op;
            bs.srcColorBlendFactor = fsrc;
            bs.srcAlphaBlendFactor = fsrc;
            bs.dstColorBlendFactor = fdst;
            bs.dstAlphaBlendFactor = fdst;
        }
        dkCmdBufBindBlendState(cb, 0, &bs);
        // raw BP blend mode: bits 3/4 are the colour/alpha update enables
        DkColorWriteState cws{};
        dkColorWriteStateDefaults(&cws);
        dkColorWriteStateSetMask(&cws, 0,
                                 (st.color_update ? DkColorMask_RGB : 0u) | (st.alpha_update ? DkColorMask_A : 0u));
        dkCmdBufBindColorWriteState(cb, &cws);
        s.keyBm = bm;
    }

    const uint32_t zm = st.z_mode;
    if (s.keyZm != zm) {
        DkDepthStencilState dss{};
        dkDepthStencilStateDefaults(&dss);
        dss.stencilTestEnable = false;
        dss.depthWriteEnable = ((zm >> 4) & 1) != 0;
        if ((zm & 1) != 0) {
            dss.depthTestEnable = true;
            dss.depthCompareOp = (DkCompareOp)(((zm >> 1) & 7) + 1);
        } else {
            dss.depthTestEnable = dss.depthWriteEnable;
            dss.depthCompareOp = DkCompareOp_Always;
        }
        dkCmdBufBindDepthStencilState(cb, &dss);
        s.keyZm = zm;
    }

    if (!s.hasAttr || s.attrNuv != nuv || s.attrStride != stride) {
        DkVtxAttribState attr[11]{};
        auto set_attrib = [](DkVtxAttribState& a, uint32_t off, DkVtxAttribSize sz, DkVtxAttribType ty) {
            a.bufferId = 0;
            a.isFixed = 0;
            a.offset = off;
            a.size = sz;
            a.type = ty;
            a.isBgra = 0;
        };
        set_attrib(attr[0], 0, DkVtxAttribSize_4x32, DkVtxAttribType_Float);
        set_attrib(attr[1], 16, DkVtxAttribSize_4x8, DkVtxAttribType_Unorm);
        set_attrib(attr[2], 20, DkVtxAttribSize_4x8, DkVtxAttribType_Unorm);
        for (int k = 0; k < 8; k++) {
            if ((uint32_t)k < nuv) {
                set_attrib(attr[3 + k], (uint32_t)(24 + 12 * k), DkVtxAttribSize_3x32, DkVtxAttribType_Float);
            } else {
                attr[3 + k] = {};
                attr[3 + k].isFixed = 1;
                attr[3 + k].offset = 0;
                attr[3 + k].size = DkVtxAttribSize_3x32;
                attr[3 + k].type = DkVtxAttribType_Float;
            }
        }
        DkVtxBufferState vbs{stride, 0};
        dkCmdBufBindVtxAttribState(cb, attr, 11);
        dkCmdBufBindVtxBufferState(cb, &vbs, 1);
        s.hasAttr = true;
        s.attrNuv = nuv;
        s.attrStride = stride;
    }
    dkCmdBufBindVtxBuffer(cb, 0, vgpu, (uint32_t)vbytes);
    dkCmdBufDraw(cb, prim, (uint32_t)out_n, 1, 0, 0);
    draws_++;
    return true;
}

bool Renderer::on_clear(const Event& ev) {
    if (!begin_frame()) return false;
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;
    restore_efb_state(cb);
    s.hasVp = false;
    s.hasVpBind = false;
    s.hasScissor = true;
    s.scissor = DkScissor{0, 0, efbW_, efbH_};
    if (ev.clear_color) {
        dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, ev.rgba[0] / 255.0f, ev.rgba[1] / 255.0f,
                                ev.rgba[2] / 255.0f, ev.rgba[3] / 255.0f);
    }
    if (ev.clear_depth) {
        dkCmdBufClearDepthStencil(cb, true, (float)ev.z / 16777215.0f, 0xFF, 0);
    }
    return true;
}

bool Renderer::on_copy(const Event& ev) {
    const uint32_t slotc = (uint32_t)(ev.copy_id % (int64_t)kCopySlots);
    const int scale = (int)efb_scale(resIndex_);
    const int wx = (int)ev.x;
    const int cx0 = std::clamp(wx * scale, 0, (int)efbW_ - 1);
    const int cy0 = std::clamp((int)ev.y * scale, 0, (int)efbH_ - 1);
    const int cx1 = std::clamp((wx + (int)ev.w) * scale, 0, (int)efbW_);
    const int cy1 = std::clamp((int)(ev.y + ev.h) * scale, 0, (int)efbH_);
    copyW_[slotc] = (uint32_t)std::max(1, cx1 - cx0);
    copyH_[slotc] = (uint32_t)std::max(1, cy1 - cy0);
    copyId_[slotc] = ev.copy_id;
    if (cx0 >= cx1 || cy0 >= cy1) return true;  // empty rect: no copy needed
    if (!reserve(256, 0)) return true;
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;
    // Do not overwrite a copy image that earlier draws may still sample, and
    // make the EFB writes (possibly from the previous frame's command list)
    // visible: the full barrier ends the gpfifo entry so nothing after it can
    // start before the earlier draws have finished.
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView const* targets[1] = {&copyView_[slotc]};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    DkGpuAddr uboAddr;
    uint8_t* pu = alloc_ubo(sizeof(CopyUbo), uboAddr);
    CopyUbo cu{{cx0, cy0, ev.format == 4 ? 1 : 0, 0}};
    std::memcpy(pu, &cu, sizeof cu);
    DkShader const* shaders[2] = {&vsQuad_, &fsCopy_};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, uboAddr, sizeof(CopyUbo));
    DkResHandle h = dkMakeTextureHandle(kDescEfb, sampler_id(0, 0, false));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
    DkViewport vp{0.0f, 0.0f, (float)copyW_[slotc], (float)copyH_[slotc], 0.0f, 1.0f};
    DkScissor sc{0, 0, copyW_[slotc], copyH_[slotc]};
    dkCmdBufSetViewports(cb, 0, &vp, 1);
    dkCmdBufSetScissors(cb, 0, &sc, 1);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    restore_efb_state(cb);
    invalidate_draw_cache(s);
    copies_++;
    return true;
}

void Renderer::bind_copy_states(DkCmdBuf cb) {
    DkRasterizerState rs;
    dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;
    DkColorState cs;
    dkColorStateDefaults(&cs);
    DkColorWriteState cws;
    dkColorWriteStateDefaults(&cws);
    DkDepthStencilState dss;
    dkDepthStencilStateDefaults(&dss);
    dss.depthTestEnable = false;
    dss.depthWriteEnable = false;
    dss.stencilTestEnable = false;
    dkCmdBufBindRasterizerState(cb, &rs);
    dkCmdBufBindColorState(cb, &cs);
    dkCmdBufBindColorWriteState(cb, &cws);
    dkCmdBufBindDepthStencilState(cb, &dss);
}

bool Renderer::on_present(const Event& ev) {
    if (!begin_frame()) return false;
    if (!reserve(1024, 0)) return true;
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;
    // guest pixels (640x528), clipped to the GX screen
    const uint32_t gx = std::min<uint32_t>(ev.x, (uint32_t)fepor::rt::kEfbW - 1);
    const uint32_t gy = std::min<uint32_t>(ev.y, (uint32_t)fepor::rt::kEfbH - 1);
    const uint32_t gw = std::min<uint32_t>(std::max<uint32_t>(ev.w, 1), (uint32_t)fepor::rt::kEfbW - gx);
    const uint32_t gh = std::min<uint32_t>(std::max<uint32_t>(ev.h, 1), (uint32_t)fepor::rt::kEfbH - gy);
    // the same rectangle in EFB pixels
    const uint32_t scale = efb_scale(resIndex_);
    const uint32_t sx = gx * scale, sy = gy * scale, sw = gw * scale, sh = gh * scale;
    // fit the picture on the screen and keep its aspect ratio (letterbox)
    const float fscale = std::min((float)width_ / (float)sw, (float)height_ / (float)sh);
    const float dw = (float)sw * fscale, dh = (float)sh * fscale;
    const float dx = ((float)width_ - dw) * 0.5f, dy = ((float)height_ - dh) * 0.5f;

    g_render_phase.store(2, std::memory_order_relaxed);
    const uint64_t v0 = armGetSystemTick();
    const int islot = dkQueueAcquireImage(queue, swapchain_);
    vsyncNs_ += armGetSystemTick() - v0;
    g_render_phase.store(0, std::memory_order_relaxed);
    if (islot < 0 || islot >= (int)kSwapImages) {
        fepor::rt::log_printf("render: dkQueueAcquireImage failed (%d)\n", islot);
        return false;
    }
    // Make the EFB draws visible to the present shader (they may be in the
    // previous frame's command list, so use the full barrier).
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView dst;
    dkImageViewDefaults(&dst, &swapImg_[islot]);
    DkScissor full{0, 0, width_, height_};
    dkCmdBufSetScissors(cb, 0, &full, 1);
    DkImageView const* targets[1] = {&dst};
    dkCmdBufBindRenderTargets(cb, targets, 1, nullptr);
    dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);

    DkShader const* shaders[2] = {&vsQuad_, &fsPresent_};
    dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
    DkGpuAddr uboAddr;
    uint8_t* pu = alloc_ubo(sizeof(PresUbo), uboAddr);
    PresUbo pu2{{(float)sx, (float)sy, (float)sw, (float)sh}, {dx, dy, dw, dh}};
    std::memcpy(pu, &pu2, sizeof pu2);
    dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, uboAddr, sizeof(PresUbo));
    DkResHandle h = dkMakeTextureHandle(kDescEfb, sampler_id(0, 0, true));
    dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
    DkViewport vp{dx, dy, dw, dh, 0.0f, 1.0f};
    dkCmdBufSetViewports(cb, 0, &vp, 1);
    bind_copy_states(cb);
    dkCmdBufBindVtxAttribState(cb, nullptr, 0);
    dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);

    if (menu_state().open.load(std::memory_order_relaxed) && !overlayPixels_.empty()) {
        const size_t obytes = (size_t)kMenuTextureW * kMenuTextureH * 4;
        if (overlayDirty_) {
            const uint32_t st = (s.stagingUsed + 63u) & ~63u;
            if (st + obytes <= kStagingSize) {
                std::memcpy(s.cpu + kStagingOff + st, overlayPixels_.data(), obytes);
                s.stagingUsed = (uint32_t)(st + obytes);
                DkCopyBuf src{s.gpu + kStagingOff + st, 0, 0};
                DkImageRect rect{0, 0, 0, kMenuTextureW, kMenuTextureH, 1};
                dkCmdBufCopyBufferToImage(cb, &src, &overlayView_, &rect, 0);
                overlayDirty_ = false;
            }
        }
        const float oh = (float)width_ * (float)kMenuTextureH / (float)kMenuTextureW;
        const float oy = ((float)height_ - oh) * 0.5f;
        dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
        DkViewport ovp{0.0f, oy, (float)width_, oh, 0.0f, 1.0f};
        DkScissor osc{0, 0, width_, height_};
        dkCmdBufSetViewports(cb, 0, &ovp, 1);
        dkCmdBufSetScissors(cb, 0, &osc, 1);
        DkShader const* oshaders[2] = {&vsQuad_, &fsOverlay_};
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, oshaders, 2);
        DkGpuAddr oubo;
        uint8_t* op = alloc_ubo(sizeof(OverlayUbo), oubo);
        OverlayUbo ou{{0.0f, oy, (float)width_, oh}};
        std::memcpy(op, &ou, sizeof ou);
        dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, oubo, sizeof(OverlayUbo));
        DkResHandle ohnd = dkMakeTextureHandle(kDescOverlay, sampler_id(0, 0, false));
        dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &ohnd, 1);
        DkColorState ocs{};
        dkColorStateDefaults(&ocs);
        ocs.blendEnableMask = 1;
        dkCmdBufBindColorState(cb, &ocs);
        DkBlendState obs{};
        dkBlendStateDefaults(&obs);
        obs.colorBlendOp = DkBlendOp_Add;
        obs.alphaBlendOp = DkBlendOp_Add;
        obs.srcColorBlendFactor = DkBlendFactor_SrcAlpha;
        obs.srcAlphaBlendFactor = DkBlendFactor_One;
        obs.dstColorBlendFactor = DkBlendFactor_InvSrcAlpha;
        obs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;
        dkCmdBufBindBlendState(cb, 0, &obs);
        DkColorWriteState ocws{};
        dkColorWriteStateDefaults(&ocws);
        dkColorWriteStateSetMask(&ocws, 0, DkColorMask_RGBA);
        dkCmdBufBindColorWriteState(cb, &ocws);
        dkCmdBufBindVtxAttribState(cb, nullptr, 0);
        dkCmdBufDraw(cb, DkPrimitive_Quads, 4, 1, 0, 0);
    }

    // The present draw reads the EFB. Order those reads before the next list's
    // EFB writes: the steady unit window uploads no textures and posts its only
    // copy mid-frame, so nothing else orders them, and the next frame's first
    // draws could overwrite the EFB while the present still samples it (the
    // window then flickers between the real picture and a partly rewritten one).
    dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
    dkCmdBufSignalFence(cb, &s.fence, false);
    flush_data(s);
    DkCmdList list = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(queue, list);
    g_render_phase.store(3, std::memory_order_relaxed);
    dkQueuePresentImage(queue, swapchain_, islot);
    g_render_phase.store(0, std::memory_order_relaxed);
    saltynx_present(gw, gh);  // optional SaltyNX FPS/resolution block (no-op without it)
    frameActive_ = false;
    curSlot_ = (curSlot_ + 1) % kFrames;
    presents_++;
    if (!loggedFirst_) {
        loggedFirst_ = true;
        fepor::rt::log_printf("render: first frame presented (%ux%u at %u,%u)\n", (unsigned)gw,
                              (unsigned)gh, (unsigned)gx, (unsigned)gy);
    }
    return true;
}

bool Renderer::handle(const Event& ev) {
    bool ok = true;
    switch (ev.kind) {
        case EventKind::Draw:
            ok = on_draw(ev);
            break;
        case EventKind::Copy:
            ok = on_copy(ev);
            break;
        case EventKind::Clear:
            ok = on_clear(ev);
            break;
        case EventKind::Present:
            ok = on_present(ev);
            break;
        case EventKind::Finish:
            break;
    }
    if (ok && queue && dkQueueIsInErrorState(queue)) {
        fepor::rt::log_printf("render: deko3d queue is in an error state\n");
        return false;
    }
    return ok;
}

void Renderer::poll_stats(bool force) {
    const uint64_t now = armGetSystemTick();
    const uint64_t ns = armTicksToNs(now - statTick_);
    if (!force && ns < 2000000000ull) return;
    const double secs = (double)ns / 1e9;
    fepor::rt::log_printf(
        "render: %.1f fps, %llu draws, %llu copies, %u textures (+%llu new, %llu hits), %u image descs, "
        "%llu tex resets, %llu copy clobbers, %llu skipped, %llu multi-stage draws, queue %zu, "
        "paths %llu/%llu/%llu/%llu, tev %llu, copy fp miss %llu\n",
        secs > 0 ? (double)presents_ / secs : 0.0, (unsigned long long)draws_, (unsigned long long)copies_,
        (unsigned)texImages_, (unsigned long long)windowTex_, (unsigned long long)texHits_,
        (unsigned)(nextDesc_ - kDescTexBase), (unsigned long long)texResets_, (unsigned long long)copyClobbers_,
        (unsigned long long)skipped_, (unsigned long long)movieDraws_,
        queue_ ? queue_->pending() : (size_t)0,
        (unsigned long long)fastDraws_, (unsigned long long)oneDraws_,
        (unsigned long long)shadowDraws_, (unsigned long long)genDraws_, (unsigned long long)tevDraws_,
        (unsigned long long)fepor::rt::frame_queue_copy_fp_misses_and_reset());
    {
        // busyNs_ and presentNs_ hold system ticks (19.2 MHz), not nanoseconds.
        const uint64_t busy = armTicksToNs(busyNs_);
        const uint64_t fence_ns = armTicksToNs(fenceNs_);
        const uint64_t present_ns = armTicksToNs(presentNs_);
        const uint64_t vsync_ns = armTicksToNs(vsyncNs_);
        const uint64_t qwait_ns = fepor::rt::frame_queue_wait_ns_and_reset();
        unsigned pct = (unsigned)(ns > 0 ? (double)busy * 100.0 / (double)ns : 0.0);
        if (pct > 100) pct = 100;
        fepor::rt::log_printf("render: timing: renderer busy %u%% (fence wait %llu ms), guest blocked in queue %llu ms, present %llu ms\n",
                              pct, (unsigned long long)(fence_ns / 1000000ull),
                              (unsigned long long)(qwait_ns / 1000000ull),
                              (unsigned long long)(present_ns / 1000000ull));
        const uint64_t gx = fepor::rt::g_guest_perf.gx_feed_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t dec = fepor::rt::g_guest_perf.decode_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t sink = fepor::rt::g_guest_perf.sink_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t snap = fepor::rt::g_guest_perf.snap_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t flush_wait = fepor::rt::g_guest_perf.flush_wait_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t switches = fepor::rt::sched_switches();
        const uint64_t switch_delta = switches - statSwitches_;
        statSwitches_ = switches;
        fepor::rt::log_printf("render: guest timing: gx feed %llu ms, vertex decode %llu ms, sink %llu ms (snap %llu ms), guest waits for gx %llu ms, guest switches %llu\n",
                              (unsigned long long)(gx / 1000000ull), (unsigned long long)(dec / 1000000ull),
                              (unsigned long long)(sink / 1000000ull), (unsigned long long)(snap / 1000000ull),
                              (unsigned long long)(flush_wait / 1000000ull), (unsigned long long)switch_delta);
        const uint64_t frames = presents_;
        const double inv = frames ? 1.0 / (double)frames : 0.0;
        fepor::rt::log_printf(
            "render: per frame (avg of %llu): queue wait %.2f ms, present %.2f ms (vsync %.2f ms), "
            "texture upload %.2f ms (%.0f KB), snapshot copy %.2f ms, fence wait %.2f ms\n",
            (unsigned long long)frames,
            (double)qwait_ns * inv / 1e6, (double)present_ns * inv / 1e6, (double)vsync_ns * inv / 1e6,
            (double)texUploadNs_ * inv / 1e6, (double)texUploadBytes_ * inv / 1024.0,
            (double)snap * inv / 1e6, (double)fence_ns * inv / 1e6);
        busyNs_ = 0;
        presentNs_ = 0;
        fenceNs_ = 0;
        vsyncNs_ = 0;
        texUploadNs_ = 0;
        texUploadBytes_ = 0;
    }
    statTick_ = now;
    draws_ = copies_ = presents_ = 0;
    windowTex_ = 0;
    texHits_ = 0;
    movieDraws_ = 0;
    fastDraws_ = oneDraws_ = shadowDraws_ = genDraws_ = tevDraws_ = 0;
}


}  // namespace

bool run_renderer(std::shared_ptr<FrameQueue> queue, void (*on_ready)(), void (*on_tick)()) {
    fepor::rt::log_printf("render: creating renderer\n");
    Renderer renderer(queue);
    if (!renderer.create()) {
        renderer.destroy();
        return false;
    }
    saltynx_start();
    Input input;
    input.start();
    int appliedRes = menu_state().resolution.load();
    fepor::rt::log_printf("render: settings: internal resolution %s\n", resolution_label(appliedRes));
    if (on_ready) on_ready();  // start the guest threads only after the renderer is up
    AppletOperationMode mode = appletGetOperationMode();
    std::vector<Event> batch;
    batch.reserve(512);
    bool ok = true;
    uint64_t processed = 0;
    bool swPending = false;
    uint64_t swMark = 0;
    while (appletMainLoop() && !queue->stopped()) {
        bool any = false;
        for (int iter = 0; ok && iter < 4; iter++) {
            queue->take(batch);
            if (batch.empty()) break;
            any = true;
            const uint64_t t0 = armGetSystemTick();
            for (const Event& ev : batch) {
                g_render_last_kind.store((int)ev.kind, std::memory_order_relaxed);
                const uint64_t te = armGetSystemTick();
                if (!renderer.handle(ev)) {
                    ok = false;
                    break;
                }
                g_render_events.fetch_add(1, std::memory_order_relaxed);
                if (ev.kind == EventKind::Present) {
                    g_render_presents.fetch_add(1, std::memory_order_relaxed);
                    renderer.note_present(armGetSystemTick() - te);
                }
            }
            processed += batch.size();
            renderer.note_busy(armGetSystemTick() - t0);
            queue->recycle(batch);  // returns the vertex buffers to the guest side
        }
        if (!ok) break;
        // Video settings switch between frames: wait only until the events
        // that were queued when the menu changed are handled. (Waiting for a
        // completely empty queue can starve: while the renderer is slow the
        // guest keeps the queue full, and a pending speed-up never applies.)
        const int wantRes = menu_state().resolution.load(std::memory_order_relaxed);
        if (wantRes == appliedRes) {
            swPending = false;
        } else if (!swPending) {
            swPending = true;
            swMark = queue->enqueued();
        }
        if (swPending && processed >= swMark) {
            appliedRes = wantRes;
            if (!renderer.set_resolution(appliedRes)) {
                ok = false;
                break;
            }
            swPending = false;
            menu_save();
        }
        renderer.update_menu();
        if (on_tick) on_tick();
        if (appletGetOperationMode() != mode) {
            mode = appletGetOperationMode();
            if (!renderer.resize()) {
                ok = false;
                break;
            }
        }
        if (!any) queue->wait(1);
        renderer.poll_stats(false);
    }
    input.stop();
    queue->stop();
    renderer.poll_stats(true);
    renderer.destroy();
    saltynx_stop();
    return ok;
}

}  // namespace fepor_nx
