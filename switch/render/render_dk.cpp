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
#include <unordered_set>
#include <vector>

#include "fepor/rt.h"
#include "fepor/tex.h"
#include "tev_spec.h"
#include "frame_queue.h"
#include "input.h"
#include "menu.h"
#include "movie_film.h"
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

constexpr uint32_t kSwapImages = 4;  // V27: was 3. Each present waited out the rest of the vsync even with frames
                                      // backed up, so one slow frame could never be absorbed (V26 battles: 10-14
                                      // stale frames dropped per 2 s while the game ran 60). A 4th image adds that slack.
// XFB is 608x448. Keep hidden GX margins in the same coordinate system.
// Round shared edges once so adjacent scissor/copy rectangles stay adjacent.
struct NativeGrid {
    int w,h;
    int x(int v) const { return (v*w + 304)/608; }
    int y(int v) const { return (v*h + 224)/448; }
};
constexpr NativeGrid nativeGrid(int r) {
    return r==0 ? NativeGrid{854,480} : r==2 ? NativeGrid{1920,1080} : NativeGrid{1280,720};
}

constexpr uint32_t kFrames = 2;            // frame slots (command list + data memory)
constexpr uint32_t kCmdMemSize = 4u << 20;
constexpr uint32_t kUboOff = 0;
constexpr uint32_t kUboSize = 6u << 20;    // 2048 bytes per draw (vertex 256 + state 1792, 256-aligned)
constexpr uint32_t kVtxOff = kUboOff + kUboSize;
constexpr uint32_t kVtxSize = 8u << 20;
constexpr uint32_t kStagingOff = kVtxOff + kVtxSize;
constexpr uint32_t kStagingSize = 16u << 20;  // a battle loads several 4 MB textures in one frame
constexpr uint32_t kMapOff = kStagingOff + kStagingSize;
constexpr uint32_t kMapSize = 2u << 20;
constexpr uint32_t kDataSize = kMapOff + kMapSize;
// V7: GPU timestamp reports (16 bytes each: value, timestamp), 64 bytes per
// slot, in their own CPU-uncached block (deko3d has no CPU cache invalidate).
constexpr uint32_t kTsSlotBytes = 4096u;  // V8: 9 reports per slot; V23: + chunk boundaries from 256
constexpr uint32_t kChunkTsMax = 120;
constexpr bool kTalkAnchor = true;       // V27: map talk boxes anchored to the screen sides
constexpr bool kTileGrow = true;         // V27: portrait animation tiles cover their holes
constexpr uint32_t kTsMemSize = 2u * kTsSlotBytes;  // V23: two slots of 4 KB
constexpr uint32_t kImgMemSize = 512u << 20;  // decoded game textures (fewer pool resets; FMV streams 3 planes per frame)
constexpr uint32_t kMiscSize = 1u << 20;
constexpr uint32_t kCodeMemSize = 6u << 20;  // V19: + the specialised TEV shaders, V32: + fogged variants

constexpr uint32_t kMaxImageDescs = 4096;
constexpr uint32_t kNumSamplers = 54;  // V9: x3 mip modes (none, nearest, linear)
constexpr uint32_t kCopySlots = 32;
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

// V19: the TEV routing predicates live in tev_spec.h (shared with the PC
// queue test, which collects the specialisation keys).
using fepor_spec::swap0_identity;
using fepor_spec::fast_mode_for;
using fepor_spec::is_shadow_2stage;
using fepor_spec::is_tev5;
using fepor_spec::is_tev4;
using fepor_spec::is_tev3;
using fepor_spec::is_tev2;
using fepor_spec::is_tev3b;

struct VertUbo {
    float vp[4];
    float efb[4];  // .x = half width of the guest EFB in guest pixels
    float pick[4]; // .x = texture coordinate set for the 1-stage shader
    // V33: GxFog for the vertex shader: A, B, C, 1 if orthographic; colour and
    // curve; centre column and sqrt of the range adjustment. All 0: no fog.
    float fogA[4], fogColor[4], fogRange[4];
};

// V36: the same three fog vectors for the fragment stage (binding 1). They
// change a few times per frame, not per draw.
struct FogUbo { float a[4], color[4], range[4]; };

// The cache is private to a fenced command slot. The packet's original
// bytes remain in that slot and are compared before metadata can be reused.
struct MeshInfo {
    uint32_t offset=0, count=0, unique=0;
    uint64_t generation=0;
    float center[3]{}, radius[3]{};
    bool rigid=false;
    void build(const uint8_t* data,unsigned n,uint16_t* ids) {
        int lo[3]={32767,32767,32767}, hi[3]={-32768,-32768,-32768};
        uint16_t last[128]{};
        unique=0;
        rigid=true;
        for(unsigned i=0;i<n;++i) {
            const auto* p=data+24*i;
            // Hash collisions only cost reuse. All 24 bytes, including
            // matrix index, normals, colour and both UVs, must agree.
            unsigned h=(p[1]*31u+p[3]*17u+p[5]*7u+p[0]*13u+p[2]*5u+p[4])&127u;
            if(last[h] && !std::memcmp(data+24*(last[h]-1),p,24)){
                ids[i]=last[h]-1;
                continue;
            }
            last[h]=i+1;
            ids[i]=i;
            ++unique;
            rigid=rigid && p[9]==0;
            for(int j=0;j<3;++j){
                int x=int(p[2*j])*256+p[2*j+1];
                if(x>=32768)x-=65536;
                lo[j]=std::min(lo[j],x);hi[j]=std::max(hi[j],x);
            }
        }
        for(int j=0;j<3;++j){
            center[j]=.5f*(lo[j]+hi[j]);
            radius[j]=.5f*(hi[j]-lo[j]);
        }
    }
    // Bound view coordinates with the absolute matrix. Skip the test for
    // wide normals, matrix palettes, near-plane crossings and unusual inputs.
    bool outside(const fepor::rt::MapUniform& u,const float* vp,
                 int left,int top,int right,int bottom) const {
        if(!rigid || !(u.nm[2][3]>0 && u.nm[0][3]>0 && vp[2]>0 && vp[3]>0))return false;
        float c[3],r[3];
        for(int j=0;j<3;++j){
            const auto* m=u.pm[j];
            float s=u.nm[0][3];
            c[j]=m[3];r[j]=0;
            float error=std::abs(m[3])+1.f;
            for(int k=0;k<3;++k){
                float v=m[k]*s;
                c[j]+=v*center[k];
                r[j]+=std::abs(v)*radius[k];
                error+=std::abs(v*center[k]);
            }
            r[j]+=(error+r[j])*0.00002f;
            if(!std::isfinite(c[j]) || !std::isfinite(r[j]))return false;
        }
        float nearW=-c[2]-r[2], farW=-c[2]+r[2];
        if(!(nearW>.01f && std::isfinite(farW)))return false;
        for(int j=0;j<2;++j){
            // Same off-axis projection as map.vert. Evaluate a conservative
            // interval of projected positions with a four guest-pixel margin.
            float a=u.proj[j][j]*(j?-1.f:1.f);
            float bias=u.proj[j][2]*(j?1.f:-1.f);
            float l=c[j]*a-r[j]*std::abs(a), h=c[j]*a+r[j]*std::abs(a);
            float low=l/(l<0?nearW:farW), high=h/(h>0?nearW:farW);
            if(!(std::abs(bias)<16.f && std::isfinite(low) && std::isfinite(high)))return false;
            float x=vp[j]+(1.f+bias+low)*(.5f*vp[j+2]);
            float y=vp[j]+(1.f+bias+high)*(.5f*vp[j+2]);
            if(y<(j?top:left)-4.f || x>(j?bottom:right)+5.f)return true;
        }
        return false;
    }
};

struct MapUbo { VertUbo viewport; fepor::rt::MapUniform u; };
static_assert(sizeof(MapUbo)==912);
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
    // V13: the EFB colour buffer is uncompressed by default. Almost every game
    // draw writes RGB only (alpha_update off, RGBA6 EFB), and a partial channel
    // write on a compressed surface needs a tile read/decompress/recompress,
    // where an uncompressed surface takes it as a plain byte-masked write.
    // settings.ini efbcomp=1 restores the compressed buffer.
    const uint32_t colour = menu_state().efbcomp.load() ? render : (uint32_t)DkImageFlags_UsageRender;
    out[0] = {DkImageFormat_RGBA8_Unorm, colour, w, h};
    // V13: GX has no stencil. Z24X8 keeps the same 24-bit depth without the
    // stencil byte a depth-only write would otherwise have to preserve.
    out[1] = {DkImageFormat_Z24X8, render, w, h};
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
uint32_t sampler_id(uint8_t ws, uint8_t wt, bool linear, uint32_t mip = 0) {
    return (uint32_t)((wrap_index(ws) * 3 + wrap_index(wt)) * 2 + (linear ? 1 : 0)) + 18u * (mip > 2 ? 0 : mip);
}
// V9: mip levels to build for a GX texture that asks for mip filtering. The
// level count follows the game's max LOD; tiny or odd textures stay single-level.
uint32_t mip_levels_for(const fepor::rt::GxTextureDesc& td) {
    if (td.mip_mode == 0 || td.max_lod < 16 || td.width < 16 || td.height < 16) return 1;
    uint32_t n = 1, w = td.width, h = td.height;
    const uint32_t cap = 1u + td.max_lod / 16u;
    while (n < cap && n < 11 && (w > 1 || h > 1)) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; n++; }
    return n;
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

struct WideCell;

class Renderer {
public:
    explicit Renderer(std::shared_ptr<FrameQueue> queue) : queue_(std::move(queue)) {}
    ~Renderer() { destroy(); }

    bool create();
    void destroy();
    bool resize();
    static bool docked(){return appletGetOperationMode()==AppletOperationMode_Console;}
    // 2: 1080p, 1: 720p. In handheld a 1080p image is scaled to the panel by the display hardware.
    static int display_target(){return docked() || menu_state().docked.load(std::memory_order_relaxed)?2:1;}
    int current_resolution() const {return resIndex_;}
    bool set_resolution(int index);
    void update_menu();
    bool handle(const Event& ev);
    void poll_stats(bool force);
    void note_busy(uint64_t ns) { busyNs_ += ns; }
    void note_present(uint64_t ns) { presentNs_ += ns; }

private:
    struct DirectBlock { float scale[5][4]; float factors[4]; };
    static_assert(sizeof(DirectBlock)==96);
    struct DirectEntry { DirectBlock data{}; DkGpuAddr addr{}; bool valid=false; };
    struct Slot {
        DirectEntry directCache[4]{};
        DkCmdBuf cb = nullptr;
        DkMemBlock cmdMem = nullptr;
        DkMemBlock dataMem = nullptr;
        DkFence fence{};
        uint8_t* cpu = nullptr;
        DkGpuAddr gpu = 0;
        std::vector<MeshInfo> meshCache;
        size_t meshNumber=0;
        uint64_t meshGeneration=0;
        uint32_t mapUsed = 0, mapValid = 0, dirtyMapEnd = 0;
        const uint8_t* prevMapUbo = nullptr;
        DkGpuAddr prevMapAddr = 0;
        uint32_t uboUsed = 0, vtxUsed = 0, stagingUsed = 0;
        // V15: bytes of each region already flushed from the CPU cache this frame
        // (lists are now submitted in chunks, so each byte is flushed once).
        uint32_t uboFl = 0, vtxFl = 0, stgFl = 0, mapFl = 0;
        // Bind cache: bind a state only when it differs from the last one in this slot.
        bool hasStateKey = false;
        StateKey stateKey{};
        uint32_t stateSerial = 0;  // render state the block was last matched to, 0 = unknown
        float stateTex[8][4] = {};
        DkGpuAddr stateAddr = 0;
        bool hasVp = false;
        DkGpuAddr vpAddr = 0;
        VertUbo vp{};
        bool hasVpBind = false, hasStBind = false;
        bool hasFog = false, hasFogBind = false;  // V36: fog block of the fragment stage
        FogUbo fog{};
        DkGpuAddr fogAddr = 0;
        DkGpuAddr boundVp = 0, boundSt = 0;
        bool hasShaders = false;
        uint16_t shaderKind = 0;
        DkShader const* specFs = nullptr;  // V19: bound specialised TEV shader (or none)
        bool hasAttr = false;
        uint32_t attrNuv = 0xFFFFFFFFu, attrStride = 0;
        // Raw GX fields the built deko3d states come from: ~0 = not bound yet.
        uint32_t keyCull = 0xFFFFFFFFu, keyBm = 0xFFFFFFFFu, keyZm = 0xFFFFFFFFu;
        bool hasScissor = false;
        DkScissor scissor{};
        bool hasTex = false;
        DkResHandle texHandles[8]{};
        // V7 GPU timing: this list opened a game frame / ended with a present.
        bool tsTop = false, tsPresent = false;
        uint32_t nChunkTs = 0;  // V23: chunk boundaries recorded in this slot's frame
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
    uint32_t gpu_texture(const std::shared_ptr<const TexSnap>& snap, int plane, uint32_t levels = 1);
    bool begin_frame();
    void flush_list();
    // V15: submit the commands recorded so far in this slot without ending the
    // frame, so the GPU starts the EFB work while the game is still producing it.
    void submit_chunk();
    bool chunkOn_ = true;          // settings.ini chunk=0 restores end-of-frame submission
    // V19: specialised TEV shaders (tev_spec.h, shaders/spec_keys.txt). settings.ini spec=0
    // keeps the generic shaders.
    bool specOn_ = true;
    std::vector<DkShader> specShaders_[2];  // [1] = with fog, like every [2] below
    std::unordered_map<uint64_t, uint32_t> specIndex_;
    fepor_spec::Key lastSpecKey_;
    DkShader const* lastSpec_ = nullptr;
    bool lastSpecValid_ = false;
    uint64_t gpuDisplayWaitNs_ = 0;  // GPU wait for the swap image, last measured frame
    bool lastSpecFog_ = false;
    std::unordered_set<uint64_t> specMissSeen_;
    uint64_t specDraws_ = 0, specMisses_ = 0;
    struct DrawTraits {
        StateKey key{};
        uint32_t keyWords = 0, serial = 0, stages = 0, nuv = 0, usedMaps = 0;
        uint32_t fastMode = 0, tevKind = 0, shaderKind = 0;
        uint32_t specEfb = ~0u;  // framebuffer-copy maps lastSpec_ was chosen for
        bool shadow = false, valid = false;
    };
    DrawTraits traits_;
    // Texture handles and scales of the last map draw (serial 0 = none).
    struct TexRun {
        uint32_t serial = 0, used = 0, mips = 0;
        uint64_t uid[8] = {};
        DkResHandle handles[8] = {};
        float tex[8][4] = {};
        bool matches(const Event& ev) const {
            if (serial == 0 || used != ev.used_tex) return false;
            for (int m = 0; m < 8; m++) {
                if (!(used & (1u << m))) continue;
                if (ev.efb_tex[m] >= 0 || !ev.snap[m] || ev.snap[m]->uid != uid[m]) return false;
            }
            return true;
        }
    } texRun_;
    const DrawTraits& traits(const fepor::rt::GxRenderState& st);
    DkShader const* spec_shader(const Event& ev);
    uint32_t chunkDraws_ = 0;
    static constexpr uint32_t kChunkDraws = 128;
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
    DkGpuAddr miscGpu_ = 0;
    uint8_t* miscCpu_ = nullptr;
    ImagePool imgPool_, efbPool_, copyPool_;
    DkShader vsMap_[2]{}, rigid5_[2]{}, affineFs_[2][4]{};
    uint64_t rigidCount_=0, affineCount_=0;
    uint64_t longestWait_=0;
    // V7 GPU timing (nanoseconds), read back after each slot fence.
    uint64_t gpuBusyNs_=0, gpuPresentNs_=0, gpuPeakNs_=0, gpuLastEnd_=0;
    uint64_t gpuWorkNs_=0, gpuWorkPeakNs_=0;  // V23
    uint32_t gpuFrames_=0, gpuSplit_=0;
    bool gameFrameOpen_=false;
    DkMemBlock tsMem_=nullptr;
    const uint8_t* tsCpu_=nullptr;
    DkGpuAddr tsGpu_=0;
    DkGpuAddr ts_addr(const Slot& s, uint32_t i) const {
        return tsGpu_ + kTsSlotBytes * (uint32_t)(&s - slots_) + 16u * i;
    }
    void read_gpu_timing(Slot& s);
    DkShader vsFepor_[2]{}, vsFepor1_{}, vsQuad_{}, fsFepor_[2]{}, fsFepor1_[2]{}, fsFeporFast_[2]{}, fsShadow_[2]{}, fsCopy_{}, fsPresent_{}, fsOverlay_{};
    DkShader directFs_[2][4]{};
    DkShader direct3b_[2]{};
    DkShader fsTev5_[2]{}, fsTev4_[2]{}, fsTev3_[2]{}, fsTev2_[2]{};

    DkImage efbColor_{}, efbDepth_{}, whiteImg_{};
    DkImageView efbColorView_{}, efbDepthView_{}, whiteView_{};
    ImagePool overlayPool_;
    DkImage overlayImg_{};
    DkImageView overlayView_{};
    std::vector<uint8_t> overlayPixels_;
    uint32_t overlayRevision_ = 0;
    bool overlayDirty_ = false, smallOverlay_=false, overlayVisible_=false;
    bool overlayBig_ = false, overlayDocked_ = false;
    MenuImage overlaySize_{};

    bool nativeMovie_=false;
    unsigned panelEdges_=0;
    bool unitEdge_=false;
    bool unitLast_=false;
    unsigned faceMatches_=0;
    uint64_t photoDraws_=0, directDraws_=0, directHits_=0;
    unsigned widePacked_=0, wideMulti_=0, wideLeft_=0, wideRight_=0, wideCells_=0;
    // V7 battle dialogue: mid-size unshifted panels (the dialogue box) from
    // this frame and the previous one; small cells inside them never shift.
    struct WidePanel { float l, r, t, b; };
    static constexpr uint32_t kWidePanels = 16;
    WidePanel widePanels_[2][kWidePanels]{};
    uint32_t widePanelN_[2]{}, widePanelCur_=0;
    uint64_t wideKeptRun_=0, wideKeptPanel_=0;
    void wide_adjust(WideCell& cell, bool runFixed);
    bool wideBattle_=false;   // last frame showed the battle gauges
    bool battleHud_=false;    // V38: this frame has drawn a piece of them
    // V38: map windows (menus, item lists, unit panel, stats, forecast, place
    // name) move to the side of the screen they are on, with their contents.
    struct SideWindow { float l, r, t, b, edge, shift; };
    static constexpr uint32_t kSideWindows = 24;
    SideWindow side_[kSideWindows]{};
    uint32_t sideN_=0;
    bool sideWas_=false;
    void side_adjust(WideCell& cell, const GxVertex* v, const fepor::rt::GxRenderState& st,
                     const fepor::rt::GxTextureDesc* tex, int count);
    // V27 map talk: the top box (portrait left) and the bottom box (portrait
    // right) keep their 4:3 places; anchor them to the screen sides instead.
    bool talkLeft_=false, talkRight_=false;
    float talkLeftR_=0, talkRightL_=0;
    uint64_t talkShifted_=0, talkGrown_=0;
    void talk_adjust(WideCell& cell, const GxVertex* v, const fepor::rt::GxRenderState& st,
                     int count, bool panelCandidate);
    float copyGuestX_[kCopySlots] = {}, copyGuestW_[kCopySlots] = {};
    int resIndex_ = 1;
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

    // One private Y/U/V set per fenced frame slot. Never expose mutable
    // descriptors to either immutable snapshot cache.
    struct MoviePlane { uint32_t off, id; uint32_t w=0, h=0; };
    MoviePlane planes_[kFrames][3] = {};
    uint32_t planeMask_ = 0;
    uint32_t nextDesc_ = kDescTexBase;
    bool needTexReset_ = false;
    int textureMode_=0;
    MovieFilm film_;
    struct GpuTex {
        uint32_t desc = 0;
        std::shared_ptr<const TexSnap> keep;
        uint32_t levels = 1;
    };
    std::unordered_map<uint64_t, GpuTex> texMap_;
    // Direct-mapped front cache for texMap_ (texture snapshot id -> descriptor).
    uint64_t texUidKey_[256] = {};
    uint32_t texUidDesc_[256] = {};
    uint64_t meshInput_=0,meshRepeat_=0,meshHidden_=0,meshIndexed_=0,meshRejected_=0;
    uint32_t mapDraws_ = 0, mapHits_ = 0;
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
    uint64_t mipTex_ = 0, mipDraws_ = 0;  // V9 stats
    // V9: level count of each cached descriptor (0/1 = single level).
    uint8_t descLevels_[4096] = {};
    uint64_t fastDraws_ = 0, oneDraws_ = 0, shadowDraws_ = 0, genDraws_ = 0, tevDraws_ = 0;
    uint64_t statTick_ = 0;
    uint64_t statSwitches_ = 0;
    bool warnedUbo_ = false, warnedStage_ = false, warnedImg_ = false;
};

void Renderer::update_efb_dims() {
    const auto grid = nativeGrid(resIndex_);
    // The viewport is fractional, the allocation rounds up. The visible
    // 608x448 region ends exactly on a physical pixel boundary.
    efbW_ = (640u*grid.w + 607u)/608u;
    efbH_ = (528u*grid.h + 447u)/448u;
    efbWf_ = (640.0f*grid.w)/608.0f;
    efbHf_ = (528.0f*grid.h)/448.0f;
    fepor::rt::log_printf("wide: native visible %dx%d, backing %ux%u\n",grid.w,grid.h,efbW_,efbH_);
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

    chunkOn_ = menu_state().chunk.load() != 0;
    specOn_ = menu_state().spec.load() != 0;
    fepor::rt::log_printf("submit-v15: %s\n", chunkOn_ ? "EFB work submitted in 128-draw chunks and before the image acquire"
                                                       : "end-of-frame submission (chunk=0)");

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
    resIndex_ = display_target();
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
    bool enableMap = true;
    if (FILE* disable = std::fopen("sdmc:/switch/fepor-nx/cpu-map.flag", "rb")) {
        std::fclose(disable);
        enableMap = false;
    }
    if (enableMap)
        enableMap = load_cached_shader("map.vert", fepor_nx::kDksh_map_vert,
                                       fepor_nx::kDksh_map_vert_size, vsMap_[0]) &&
                    load_cached_shader("fog map.vert", fepor_nx::kDksh_map_vert_fog,
                                       fepor_nx::kDksh_map_vert_fog_size, vsMap_[1]);
    fepor::rt::gpuMapEnabled.store(enableMap);
    fepor::rt::log_printf("map transform: %s\n", enableMap ? "GPU" : "CPU");
    if (!load_cached_shader("fepor.vert", fepor_nx::kDksh_fepor_vert, fepor_nx::kDksh_fepor_vert_size, vsFepor_[0]) ||
        !load_cached_shader("fog fepor.vert", fepor_nx::kDksh_fepor_vert_fog, fepor_nx::kDksh_fepor_vert_fog_size, vsFepor_[1]) ||
        !load_cached_shader("fepor1.vert", fepor_nx::kDksh_fepor1_vert, fepor_nx::kDksh_fepor1_vert_size, vsFepor1_) ||
        !load_cached_shader("quad.vert", fepor_nx::kDksh_quad_vert, fepor_nx::kDksh_quad_vert_size, vsQuad_) ||
        !load_cached_shader("fepor.frag", fepor_nx::kDksh_fepor_frag, fepor_nx::kDksh_fepor_frag_size, fsFepor_[0]) ||
        !load_cached_shader("fog fepor.frag", fepor_nx::kDksh_fepor_frag_fog, fepor_nx::kDksh_fepor_frag_fog_size, fsFepor_[1]) ||
        !load_cached_shader("fepor1.frag", fepor_nx::kDksh_fepor1_frag, fepor_nx::kDksh_fepor1_frag_size, fsFepor1_[0]) ||
        !load_cached_shader("fog fepor1.frag", fepor_nx::kDksh_fepor1_frag_fog, fepor_nx::kDksh_fepor1_frag_fog_size, fsFepor1_[1]) ||
        !load_cached_shader("fepor_fast.frag", fepor_nx::kDksh_fepor_fast_frag, fepor_nx::kDksh_fepor_fast_frag_size, fsFeporFast_[0]) ||
        !load_cached_shader("fog fepor_fast.frag", fepor_nx::kDksh_fepor_fast_frag_fog, fepor_nx::kDksh_fepor_fast_frag_fog_size, fsFeporFast_[1]) ||
        !load_cached_shader("fepor_shadow.frag", fepor_nx::kDksh_fepor_shadow_frag, fepor_nx::kDksh_fepor_shadow_frag_size, fsShadow_[0]) ||
        !load_cached_shader("fog fepor_shadow.frag", fepor_nx::kDksh_fepor_shadow_frag_fog, fepor_nx::kDksh_fepor_shadow_frag_fog_size, fsShadow_[1]) ||
        !load_cached_shader("rigid5.vert", fepor_nx::kDksh_rigid5, fepor_nx::kDksh_rigid5_size, rigid5_[0]) ||
        !load_cached_shader("fog rigid5.vert", fepor_nx::kDksh_rigid5_fog, fepor_nx::kDksh_rigid5_fog_size, rigid5_[1]) ||
        !load_cached_shader("affine2.frag", fepor_nx::kDksh_affine2, fepor_nx::kDksh_affine2_size, affineFs_[0][0]) ||
        !load_cached_shader("fog affine2.frag", fepor_nx::kDksh_affine2_fog, fepor_nx::kDksh_affine2_fog_size, affineFs_[1][0]) ||
        !load_cached_shader("affine3.frag", fepor_nx::kDksh_affine3, fepor_nx::kDksh_affine3_size, affineFs_[0][1]) ||
        !load_cached_shader("fog affine3.frag", fepor_nx::kDksh_affine3_fog, fepor_nx::kDksh_affine3_fog_size, affineFs_[1][1]) ||
        !load_cached_shader("affine4.frag", fepor_nx::kDksh_affine4, fepor_nx::kDksh_affine4_size, affineFs_[0][2]) ||
        !load_cached_shader("fog affine4.frag", fepor_nx::kDksh_affine4_fog, fepor_nx::kDksh_affine4_fog_size, affineFs_[1][2]) ||
        !load_cached_shader("affine5.frag", fepor_nx::kDksh_affine5, fepor_nx::kDksh_affine5_size, affineFs_[0][3]) ||
        !load_cached_shader("fog affine5.frag", fepor_nx::kDksh_affine5_fog, fepor_nx::kDksh_affine5_fog_size, affineFs_[1][3]) ||
        !load_cached_shader("direct_2.frag", fepor_nx::kDksh_direct_2, fepor_nx::kDksh_direct_2_size, directFs_[0][0]) ||
        !load_cached_shader("fog direct_2.frag", fepor_nx::kDksh_direct_2_fog, fepor_nx::kDksh_direct_2_fog_size, directFs_[1][0]) ||
        !load_cached_shader("direct_3.frag", fepor_nx::kDksh_direct_3, fepor_nx::kDksh_direct_3_size, directFs_[0][1]) ||
        !load_cached_shader("fog direct_3.frag", fepor_nx::kDksh_direct_3_fog, fepor_nx::kDksh_direct_3_fog_size, directFs_[1][1]) ||
        !load_cached_shader("direct_4.frag", fepor_nx::kDksh_direct_4, fepor_nx::kDksh_direct_4_size, directFs_[0][2]) ||
        !load_cached_shader("fog direct_4.frag", fepor_nx::kDksh_direct_4_fog, fepor_nx::kDksh_direct_4_fog_size, directFs_[1][2]) ||
        !load_cached_shader("direct_5.frag", fepor_nx::kDksh_direct_5, fepor_nx::kDksh_direct_5_size, directFs_[0][3]) ||
        !load_cached_shader("fog direct_5.frag", fepor_nx::kDksh_direct_5_fog, fepor_nx::kDksh_direct_5_fog_size, directFs_[1][3]) ||
        !load_cached_shader("direct_3b.frag", fepor_nx::kDksh_direct_3b, fepor_nx::kDksh_direct_3b_size, direct3b_[0]) ||
        !load_cached_shader("fog direct_3b.frag", fepor_nx::kDksh_direct_3b_fog, fepor_nx::kDksh_direct_3b_fog_size, direct3b_[1]) ||
        !load_cached_shader("fepor_tev5.frag", fepor_nx::kDksh_fepor_tev5_frag, fepor_nx::kDksh_fepor_tev5_frag_size, fsTev5_[0]) ||
        !load_cached_shader("fog fepor_tev5.frag", fepor_nx::kDksh_fepor_tev5_frag_fog, fepor_nx::kDksh_fepor_tev5_frag_fog_size, fsTev5_[1]) ||
        !load_cached_shader("fepor_tev4.frag", fepor_nx::kDksh_fepor_tev4_frag, fepor_nx::kDksh_fepor_tev4_frag_size, fsTev4_[0]) ||
        !load_cached_shader("fog fepor_tev4.frag", fepor_nx::kDksh_fepor_tev4_frag_fog, fepor_nx::kDksh_fepor_tev4_frag_fog_size, fsTev4_[1]) ||
        !load_cached_shader("fepor_tev3.frag", fepor_nx::kDksh_fepor_tev3_frag, fepor_nx::kDksh_fepor_tev3_frag_size, fsTev3_[0]) ||
        !load_cached_shader("fog fepor_tev3.frag", fepor_nx::kDksh_fepor_tev3_frag_fog, fepor_nx::kDksh_fepor_tev3_frag_fog_size, fsTev3_[1]) ||
        !load_cached_shader("fepor_tev2.frag", fepor_nx::kDksh_fepor_tev2_frag, fepor_nx::kDksh_fepor_tev2_frag_size, fsTev2_[0]) ||
        !load_cached_shader("fog fepor_tev2.frag", fepor_nx::kDksh_fepor_tev2_frag_fog, fepor_nx::kDksh_fepor_tev2_frag_fog_size, fsTev2_[1]) ||
        !load_cached_shader("efb_copy.frag", fepor_nx::kDksh_efb_copy_frag, fepor_nx::kDksh_efb_copy_frag_size, fsCopy_) ||
        !load_cached_shader("present.frag", fepor_nx::kDksh_present_frag, fepor_nx::kDksh_present_frag_size, fsPresent_) ||
        !load_cached_shader("overlay.frag", fepor_nx::kDksh_overlay_frag, fepor_nx::kDksh_overlay_frag_size, fsOverlay_)) {
        fepor::rt::log_printf("render: shader load failed\n");
        return false;
    }
    fepor::rt::log_printf("render: shaders ok (embedded DKSH, no SD shader I/O)\n");
    if (specOn_) {
        for (auto& set : specShaders_) set.resize(fepor_nx::kSpecShaderCount);
        uint32_t loaded = 0;
        for (uint32_t i = 0; i < fepor_nx::kSpecShaderCount; i++) {
            const auto& e = fepor_nx::kSpecShaders[i];
            if (load_shader_bytes(e.data[0], e.size[0], specShaders_[0][i]) &&
                load_shader_bytes(e.data[1], e.size[1], specShaders_[1][i])) {
                specIndex_.emplace(e.hash, i);
                loaded++;
            }
        }
        fepor::rt::log_printf("spec-v19: %u of %u specialised TEV shaders loaded (code %u KB)\n", loaded,
                              (unsigned)fepor_nx::kSpecShaderCount, (unsigned)(codeUsed_ >> 10));
    } else {
        fepor::rt::log_printf("spec-v19: off (settings.ini spec=0), generic TEV shaders\n");
    }
    if (!create_efb()) {
        fepor::rt::log_printf("render: EFB targets creation failed\n");
        return false;
    }
    if (!create_copies()) {
        fepor::rt::log_printf("render: EFB copy targets creation failed\n");
        return false;
    }
    fepor::rt::log_printf("render: EFB ok\n");
    if (!overlayPool_.create(device_, 4u << 20) ||
        !overlayPool_.make(device_, DkImageFormat_RGBA8_Unorm, 0, kMenuMaxW, kMenuMaxH, overlayImg_,
                           overlayView_)) {
        fepor::rt::log_printf("render: overlay image failed\n");
        return false;
    }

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
        if (i == 0) {
            // V7 GPU timing reports. Optional: frames render without them.
            dkMemBlockMakerDefaults(&m, device_, kTsMemSize);
            m.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
            tsMem_ = dkMemBlockCreate(&m);
            if (tsMem_) {
                tsCpu_ = (const uint8_t*)dkMemBlockGetCpuAddr(tsMem_);
                tsGpu_ = dkMemBlockGetGpuAddr(tsMem_);
            } else {
                fepor::rt::log_printf("render: GPU timing block unavailable\n");
            }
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
            if (tsMem_ && &s == &slots_[0]) { dkMemBlockDestroy(tsMem_); tsMem_ = nullptr; }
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
}

// The build already embeds precompiled DKSH with static lifetime.
bool Renderer::load_cached_shader(const char* name, const unsigned char* data, uint32_t size, DkShader& out) {
    if (load_shader_bytes(data, size, out)) return true;
    fepor::rt::log_printf("render: invalid embedded shader %s\n", name);
    return false;
}

// Everything on_draw needs that depends only on the render state. Consecutive
// draws often share one state, so this is derived once per state serial.
const Renderer::DrawTraits& Renderer::traits(const fepor::rt::GxRenderState& st) {
    DrawTraits& t = traits_;
    if (t.valid && t.serial == st.serial) return t;
    t.valid = true;
    t.serial = st.serial;
    t.specEfb = ~0u;
    t.stages = std::min<uint32_t>(st.num_tev_stages, 16);
    t.nuv = t.usedMaps = 0;
    for (uint32_t n = 0; n < t.stages; n++) {
        if (!st.tev[n].tex_enable) continue;
        t.nuv = std::max<uint32_t>(t.nuv, (uint32_t)(st.tev[n].texcoord & 7) + 1);
        t.usedMaps |= 1u << (st.tev[n].texmap & 7);
    }
    const bool one = t.stages == 1;
    t.fastMode = one ? fast_mode_for(st) : 0;
    t.shadow = t.stages == 2 && is_shadow_2stage(st);
    // 4 = tev5, 5 = tev4, 6 = tev3, 7 = tev2 (specialised multi-stage shaders)
    t.tevKind = 0;
    if (!one && !t.shadow && swap0_identity(st)) {
        if (t.stages == 5 && is_tev5(st)) t.tevKind = 4;
        else if (t.stages == 4 && is_tev4(st)) t.tevKind = 5;
        else if (t.stages == 3 && is_tev3(st)) t.tevKind = 6;
        else if (t.stages == 3 && is_tev3b(st)) t.tevKind = 8;  // direct path only
        else if (t.stages == 2 && is_tev2(st)) t.tevKind = 7;
    }
    t.shaderKind = t.fastMode ? 2u : one ? 1u : t.shadow ? 3u : t.tevKind;
    uint32_t* kw = t.key.w;
    *kw++ = t.stages;
    *kw++ = t.fastMode;
    *kw++ = st.alpha_compare;
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) *kw++ = (uint32_t)st.tev_regs[r][k];
    for (int r = 0; r < 4; r++) *kw++ = pack4(st.konst[r][0], st.konst[r][1], st.konst[r][2], st.konst[r][3]);
    for (int r = 0; r < 4; r++) *kw++ = pack4(st.swaps[r][0], st.swaps[r][1], st.swaps[r][2], st.swaps[r][3]);
    for (uint32_t n = 0; n < t.stages; n++) {
        const GxTevStage& ts = st.tev[n];
        *kw++ = ts.color_env;
        *kw++ = ts.alpha_env;
        *kw++ = pack4(ts.texmap, ts.texcoord, ts.tex_enable, ts.chan);
        *kw++ = pack4(ts.konst_color, ts.konst_alpha, 0, 0);
    }
    t.keyWords = (uint32_t)(kw - t.key.w);
    return t;
}

DkShader const* Renderer::spec_shader(const Event& ev) {
    // The key depends on the state and on which maps sample a framebuffer copy.
    uint32_t efb = 0;
    for (int m = 0; m < 8; m++) efb |= (ev.efb_tex[m] >= 0 ? 1u : 0u) << m;
    if (traits_.specEfb == efb) {
        if (lastSpec_) specDraws_++;
        else specMisses_++;
        return lastSpec_;
    }
    traits_.specEfb = efb;
    const bool fog = ev.state->fog.on();
    fepor_spec::Key key;
    fepor_spec::make_key(*ev.state, ev.used_tex, ev.efb_tex, key);
    if (!lastSpecValid_ || fog != lastSpecFog_ || !key.same(lastSpecKey_)) {
        lastSpecFog_ = fog;
        lastSpec_ = nullptr;
        const auto it = specIndex_.find(key.hash);
        if (it != specIndex_.end()) {
            const auto& e = fepor_nx::kSpecShaders[it->second];
            bool same = e.n == key.n;
            for (uint32_t i = 0; same && i < key.n; i++) same = e.words[i] == key.w[i];
            if (same) lastSpec_ = &specShaders_[fog ? 1 : 0][it->second];
        }
        if (!lastSpec_ && specMissSeen_.size() < 64 && specMissSeen_.insert(key.hash).second) {
            // One line per new configuration, so the next build can include it.
            char t[600];
            int at = 0;
            for (uint32_t i = 0; i < key.n && at < (int)sizeof t - 12; i++)
                at += std::snprintf(t + at, sizeof t - (size_t)at, i ? ".%x" : "%x", key.w[i]);
            fepor::rt::log_printf("spec-miss-v19: %s\n", t);
        }
        lastSpecKey_ = key;
        lastSpecValid_ = true;
    }
    if (lastSpec_) specDraws_++;
    else specMisses_++;
    return lastSpec_;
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
            for (int lin = 0; lin < 2; lin++) for (int mip = 0; mip < 3; mip++) {
                DkSampler s;
                dkSamplerDefaults(&s);
                s.minFilter = lin ? DkFilter_Linear : DkFilter_Nearest;
                s.magFilter = lin ? DkFilter_Linear : DkFilter_Nearest;
                s.mipFilter = mip == 2 ? DkMipFilter_Linear : mip == 1 ? DkMipFilter_Nearest : DkMipFilter_None;
                const DkWrapMode modes[3] = {DkWrapMode_ClampToEdge, DkWrapMode_Repeat, DkWrapMode_MirroredRepeat};
                s.wrapMode[0] = modes[ws];
                s.wrapMode[1] = modes[wt];
                s.wrapMode[2] = DkWrapMode_Repeat;
                DkSamplerDescriptor sd;
                dkSamplerDescriptorInitialize(&sd, &s);
                const uint32_t id = (uint32_t)((ws * 3 + wt) * 2 + lin) + 18u * (uint32_t)mip;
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
    const auto output=nativeGrid(resIndex_);
    width_=output.w;
    height_=output.h;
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
    s.hasFogBind = false;
    s.hasStateKey = false;  // the canvas size in the state block may have changed
    s.hasVp = false;
    s.hasVpBind = false;
    s.hasTex = false;
}

void Renderer::update_menu() {
    const MenuState& ms = menu_state();
    if(ms.save.load(std::memory_order_acquire) && menu_state().save.exchange(false))menu_save();
    const uint32_t rev = ms.revision.load(std::memory_order_relaxed);
    const bool big = height_ > 720, isDocked = docked();
    if (rev == overlayRevision_ && big == overlayBig_ && isDocked == overlayDocked_) return;
    overlayBig_ = big;
    overlayDocked_ = isDocked;
    overlayRevision_ = rev;
    const bool open=ms.open.load();
    overlayVisible_=open || ms.counter.load();
    if(!overlayVisible_)return;
    smallOverlay_=!open;
    if (overlayPixels_.empty()) overlayPixels_.resize(size_t(kMenuMaxW) * kMenuMaxH * 4);
    overlaySize_=menu_render(overlayPixels_.data(),open,overlayBig_,overlayDocked_);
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
        const uint64_t elapsed=armGetSystemTick()-fw0;
        fenceNs_+=elapsed;
        longestWait_=std::max(longestWait_,elapsed);
        g_render_phase.store(0, std::memory_order_relaxed);
    }
    if(!menu_state().open.load() && textureMode_!=menu_state().custom.load()){
        textureMode_=menu_state().custom.load();
        menu_state().loaded=0;
        needTexReset_=true;
    }
    if (needTexReset_) reset_textures();
    planeMask_ = 0;  // slot fence has completed
    read_gpu_timing(s);
    dkCmdBufClear(s.cb);
    dkCmdBufAddMemory(s.cb, s.cmdMem, 0, kCmdMemSize);
    s.tsPresent = false;
    s.tsTop = !gameFrameOpen_;
    s.nChunkTs = 0;
    if (s.tsTop && tsMem_) {
        dkCmdBufReportCounter(s.cb, DkCounter_TimestampPipelineTop, ts_addr(s, 0));
        // V12: work counters removed (diagnostic only)
    }
    gameFrameOpen_ = true;
    s.mapUsed = s.dirtyMapEnd = 0;
    s.uboFl = s.vtxFl = s.stgFl = s.mapFl = 0;
    chunkDraws_ = 0;
    s.meshNumber=0;
    ++s.meshGeneration;
    if(s.meshCache.empty())s.meshCache.reserve(1024);
    s.prevMapUbo = nullptr;
    s.uboUsed = s.vtxUsed = s.stagingUsed = 0;
    for(auto& entry:s.directCache) entry.valid=false;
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
    s.hasFog = s.hasFogBind = false;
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

// V7: GPU time per presented frame. Called after the slot fence, so the
// reports written by that slot's last list are complete. Maxwell timestamps
// count 384 ticks per 625 ns (same conversion as other Switch GPU tools).
void Renderer::read_gpu_timing(Slot& s) {
    if (!s.tsPresent) return;
    s.tsPresent = false;
    const uint8_t* base = tsCpu_ + kTsSlotBytes * (uint32_t)(&s - slots_);
    uint64_t ts[3];
    for (int i = 0; i < 3; i++) std::memcpy(&ts[i], base + 16 * i + 8, 8);
    auto ns = [](uint64_t t) { return t / 384u * 625u + (t % 384u) * 625u / 384u; };
    const uint64_t end = ns(ts[2]), pre = ns(ts[1]);
    if (!s.tsTop) {
        ++gpuSplit_;  // the frame started in the other slot's list
    } else {
        const uint64_t top = std::max(ns(ts[0]), gpuLastEnd_);
        if (end > top && end - top < 1000000000ull) {
            const uint64_t busy = end - top;
            gpuBusyNs_ += busy;
            // V23: real GPU work = span minus the gaps between chunks
            uint64_t gaps = 0;
            for (uint32_t k = 0; k < s.nChunkTs; k++) {
                uint64_t a, b;
                std::memcpy(&a, base + 16 * (16 + 2 * k) + 8, 8);
                std::memcpy(&b, base + 16 * (17 + 2 * k) + 8, 8);
                const uint64_t ea = std::max(ns(a), top), sb = std::min(ns(b), end);
                const uint64_t gap = sb > ea ? sb - ea : 0;
                gaps += gap;
                gpuDisplayWaitNs_ = gap;  // the last gap is the wait for the display image
            }
            const uint64_t work = busy > gaps ? busy - gaps : 0;
            gpuWorkNs_ += work;
            gpuWorkPeakNs_ = std::max(gpuWorkPeakNs_, work);
            gpuPeakNs_ = std::max(gpuPeakNs_, busy);
            if (end > pre) gpuPresentNs_ += end - pre;
            ++gpuFrames_;
        }
    }
    gpuLastEnd_ = end;
}

void Renderer::flush_data(Slot& s) {
    // Every region is filled front to back within a frame, so only the bytes
    // written since the previous flush need to leave the CPU cache.
    if (s.dirtyMapEnd > s.mapFl) dkMemBlockFlushCpuCache(s.dataMem, kMapOff + s.mapFl, s.dirtyMapEnd - s.mapFl);
    if (s.uboUsed > s.uboFl) dkMemBlockFlushCpuCache(s.dataMem, kUboOff + s.uboFl, s.uboUsed - s.uboFl);
    if (s.vtxUsed > s.vtxFl) dkMemBlockFlushCpuCache(s.dataMem, kVtxOff + s.vtxFl, s.vtxUsed - s.vtxFl);
    if (s.stagingUsed > s.stgFl) dkMemBlockFlushCpuCache(s.dataMem, kStagingOff + s.stgFl, s.stagingUsed - s.stgFl);
    s.mapFl = std::max(s.mapFl, s.dirtyMapEnd);
    s.uboFl = s.uboUsed;
    s.vtxFl = s.vtxUsed;
    s.stgFl = s.stagingUsed;
}

void Renderer::submit_chunk() {
    chunkDraws_ = 0;
    if (!frameActive_ || !chunkOn_) return;
    Slot& s = slots_[curSlot_];
    // GPU state carries over between lists on the queue; pending barriers stay
    // flagged and are recorded before the next draw that needs them.
    flush_data(s);
    // V23: end of this chunk's work / start of the next one, so the GPU time
    // between chunks (waiting for the game to produce more) can be subtracted.
    const bool ts = tsMem_ && s.tsTop && s.nChunkTs < kChunkTsMax;
    if (ts) dkCmdBufReportCounter(s.cb, DkCounter_Timestamp, ts_addr(s, 16 + 2 * s.nChunkTs));
    DkCmdList list = dkCmdBufFinishList(s.cb);
    dkQueueSubmitCommands(queue, list);
    dkQueueFlush(queue);
    if (ts) {
        dkCmdBufReportCounter(s.cb, DkCounter_TimestampPipelineTop, ts_addr(s, 17 + 2 * s.nChunkTs));
        s.nChunkTs++;
    }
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
    std::memset(planes_, 0, sizeof planes_);
    imgPool_.used = 0;
    nextDesc_ = kDescTexBase;
    std::memset(descLevels_, 0, sizeof descLevels_);
    needTexReset_ = false;
    texImages_ = 0;
    texRun_.serial = 0;
    frameActive_ = false;
}

uint32_t Renderer::gpu_texture(const std::shared_ptr<const TexSnap>& snap, int plane, uint32_t levels) {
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
    // A second draw in this slot must not overwrite an earlier draw.
    MoviePlane* stream = plane >= 0 && !(planeMask_ & (1u << plane))
        ? &planes_[curSlot_][plane] : nullptr;
    // V38: the movies come in two sizes; an image only takes a picture of its own.
    const bool reuse = stream && stream->id != 0 && stream->w == snap->w && stream->h == snap->h;
    if (!reuse && nextDesc_ >= kMaxImageDescs) {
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
    if (stream || snap->tiled_i8 || !menu_state().mips.load()) levels = 1;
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
            levels = 1;
        }
    }
    if (levels > 1) {
        lm.mipLevels = levels;
        lm.flags |= DkImageFlags_Usage2DEngine;
    }
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const uint32_t sz = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t al = dkImageLayoutGetAlignment(&layout);
    const uint32_t off = reuse ? stream->off : (imgPool_.used + al - 1) / al * al;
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
    if (!reuse) imgPool_.used = off + sz;
    DkImageView view;
    dkImageViewDefaults(&view, &img);
    DkImageDescriptor desc;
    dkImageDescriptorInitialize(&desc, &view, false, false);
    const uint32_t id = reuse ? stream->id : nextDesc_++;
    dkCmdBufPushData(s.cb, miscGpu_ + kMiscImageSet + id * kDescSize, &desc, kDescSize);
    descDirty_ = true;
    uint8_t* dst = s.cpu + kStagingOff + st;
    if (snap->tiled_i8) {
        const uint8_t* texels = snap->rgba.data();
        if (plane == 0 && snap->rgba.size() >= (size_t)snap->w * snap->h && menu_state().film.load(std::memory_order_relaxed)) {
            texels = film_.luma(snap->uid, texels, snap->w, snap->h, snap);
            if (film_.stats.pictures == 300) {
                fepor::rt::log_printf("movie film: of 300 pictures %u rejoined, %u smoothed\n", film_.stats.woven, film_.stats.smoothed);
                film_.stats = {};
            }
        }
        fepor::rt::decode_texture_to(dst, 1, snap->w, snap->h, texels, snap->rgba.size(), nullptr, 0);
    }
    else
        std::memcpy(dst, snap->rgba.data(), bytes);
    if(textureMode_ && plane<0 && !snap->tiled_i8 && snap->rgba.size()==bytes)
        menu_texture(dst,snap->w,snap->h,textureMode_);
    s.stagingUsed = (uint32_t)(st + bytes);
    DkCopyBuf src{s.gpu + kStagingOff + st, 0, 0};
    DkImageRect rect{0, 0, 0, snap->w, snap->h, 1};
    if (levels > 1) {
        // V9: build the chain with the 2D engine (box-filtered halving), level
        // by level, each blit reading the level the previous command wrote.
        DkImageView lv = view;
        lv.mipLevelCount = 1;
        lv.mipLevelOffset = 0;
        dkCmdBufCopyBufferToImage(s.cb, &src, &lv, &rect, 0);
        uint32_t w = snap->w, h = snap->h;
        for (uint32_t l = 1; l < levels; l++) {
            const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
            dkCmdBufBarrier(s.cb, DkBarrier_Full, DkInvalidateFlags_Image);
            DkImageView sv = view, dv = view;
            sv.mipLevelOffset = (uint8_t)(l - 1); sv.mipLevelCount = 1;
            dv.mipLevelOffset = (uint8_t)l;       dv.mipLevelCount = 1;
            DkImageRect sr{0, 0, 0, w, h, 1}, dr{0, 0, 0, nw, nh, 1};
            dkCmdBufBlitImage(s.cb, &sv, &sr, &dv, &dr, DkBlitFlag_FilterLinear, 0);
            w = nw; h = nh;
        }
        dkCmdBufBarrier(s.cb, DkBarrier_Full, DkInvalidateFlags_Image);
        mipTex_++;
    } else
    dkCmdBufCopyBufferToImage(s.cb, &src, &view, &rect, 0);
    texUploadNs_ += fepor::rt::profile_ns() - tu0;
    texUploadBytes_ += bytes;
    texBarrier_ = true;
    if (stream) {
        planeMask_ |= 1u << plane;
        *stream = MoviePlane{off, id, snap->w, snap->h};
        if (!reuse) ++texImages_;
        ++windowTex_;
        return id;
    }
    texMap_.emplace(snap->uid, GpuTex{id, snap, levels});
    if (id < sizeof descLevels_) descLevels_[id] = (uint8_t)levels;
    texUidKey_[ucache] = snap->uid;
    texUidDesc_[ucache] = id;
    texImages_++;
    windowTex_++;
    return id;
}

// Rectangular sprites share pages. Filter inside each cell, including
// flipped/rotated tiles, without changing geometry or global resolution.
// Pixel UI v1. Classify whole draws before choosing a sampler. Never
// modify a mixed batch, a framebuffer copy or a projected mesh.
struct PixelUI {
    enum Kind { Other, Face, Portrait, Glyph, Popup, Dialogue };
    struct Rect {
        float snap[2][2]{}, origin[2], span[2], uv0[2], uv1[2], edge[2], extent[2];
        Kind classify(const GxVertex* v,int count,const fepor::rt::GxRenderState& s,
                      const fepor::rt::GxTextureDesc& t,bool unit,bool font,bool popup) {
            const float w=v->pos[3], q=v->uv[0][2];
            if (!(w>0 && q>0)) return Other;
            unsigned corners=0;
            for(int j=0;j<2;++j) {
                float l=1e8f,r=-1e8f,a=1e8f,b=-1e8f;
                for(int i=0;i<count;++i) {
                    if(v[i].pos[3]!=w || v[i].uv[0][2]!=q) return Other;
                    float x=v[i].pos[j], u=v[i].uv[0][j];
                    l=std::min(l,x); r=std::max(r,x);
                    a=std::min(a,u); b=std::max(b,u);
                }
                const float size=j?t.height:t.width;
                const float d=size*(j?t.uv_t:t.uv_s);
                if(!(d>0 && r>l && s.viewport[j+2]>0)) return Other;
                float lo=a*d/q,hi=b*d/q;
                if(!(lo>=-0.01f && hi<=size+0.01f && hi-lo>=1)) return Other;
                span[j]=(r-l)*s.viewport[2+j]/(2*w);
                origin[j]=s.viewport[j]+s.viewport[2+j]*(0.5f+(j?-r:l)/(2*w));
                edge[j]=j?r:l;
                extent[j]=hi-lo;
                bool flip=(v->pos[j]==(j?r:l))!=(v->uv[0][j]==a);
                uv0[j]=flip?b:a; uv1[j]=flip?a:b;
                for(int i=0;i<count;++i) {
                    const float x=v[i].pos[j];
                    if((x!=l && x!=r) || v[i].uv[0][j]!=(x==(j?r:l)?uv0[j]:uv1[j])) return Other;
                    if(j) corners|=1u<<((x==r?2:0)+(v[i].pos[0]==v[0].pos[0]?0:1));
                }
            }
            if(corners!=15) return Other;
            const float x=origin[0]+span[0]*.5f,y=origin[1]+span[1]*.5f;
            // The moving map photo occupies about 106 x 103 output pixels.
            // Identify it in guest space without depending on cursor position.
            if(popup && span[0]>=44 && span[0]<=52 && span[1]>=58 && span[1]<=66 &&
               extent[0]>=59 && extent[0]<=66 && extent[1]>=56 && extent[1]<=66 &&
               std::abs(span[0]-.75f*extent[0])<1.25f &&
               std::abs(span[1]-extent[1])<1.25f) return Popup;
            if(!unit && t.format==9 &&
               std::abs(extent[0]-t.width)<.02f && std::abs(extent[1]-t.height)<.02f &&
               std::abs(span[0]-.75f*extent[0])<1.25f &&
               std::abs(span[1]-extent[1])<1.25f) {
                const bool base=t.width==192 && t.height==128;
                const bool tile=t.width>=8 && t.width<=48 && t.height>=8 && t.height<=40 &&
                    ((x<229 || x>370) && ((y>=27 && y<=117) || (y>=322 && y<=421)));
                if(base || tile)return Dialogue;
            }
            if(unit && x>=286 && x<=343 && y>=52 && y<=106 &&
               span[0]>=8 && span[0]<=39 && span[1]>=7 && span[1]<=37 &&
               extent[0]>=8 && extent[0]<=48 && extent[1]>=8 && extent[1]<=48) return Face;
            if(unit && x>=285 && x<=344 && y>=42 && y<=92 &&
               span[0]>=64 && span[0]<=160 && span[1]>=64 && span[1]<=144 &&
               extent[0]>=56 && extent[1]>=56) return Portrait;
            // 256x256 I4 font atlas. At widescreen scale a 16 texel
            // glyph occupies 12 guest columns. Include punctuation in
            // batches so a narrow glyph cannot disable the entire run.
            if(font && t.format==0 && t.width==256 && t.height==256 &&
               extent[0]<=32 && extent[1]<=32 && span[0]>.65f && span[1]>.8f &&
               std::abs(span[1]-extent[1])<.15f &&
               (std::abs(span[0]-extent[0]*.75f)<.16f ||
                std::abs(span[0]-extent[0])<.15f)) return Glyph;
            if(font && span[0]>=2 && span[0]<=26 && span[1]>=7 && span[1]<=26 &&
               extent[0]<=32 && extent[1]<=32 && extent[1]>=6 &&
               std::abs(extent[0]-span[0])<1.1f && std::abs(extent[1]-span[1])<1.1f)
                return Glyph;
            return Other;
        }
        // Preserve the covered pixel centres. Make the raster edges exact
        // integers instead of extrapolating UVs beyond a glyph's atlas cell.
        void alignPixels(const NativeGrid& grid,float shift,const fepor::rt::GxRenderState& s,
                         float w) {
            for(int j=0;j<2;++j) {
                const float scale=j?grid.h/448.f:grid.w/608.f;
                const float x=(origin[j]+(j?0:shift))*scale, end=x+span[j]*scale;
                const float left=std::ceil(x-.5f), right=std::ceil(end-.5f);
                const float clip=(j?-2.f:2.f)*w/(scale*s.viewport[j+2]);
                snap[j][0]=right>left?(left-x)*clip:0.f;
                snap[j][1]=right>left?(right-end)*clip:0.f;
            }
        }
    };
};

// Guest-space screen bounds of an orthographic battle cell (l, r, t, b).
static bool wide_box(const GxVertex* v,const fepor::rt::GxRenderState& st,int count,float box[4]) {
    float l=1e6f,r=-1e6f,t=1e6f,b=-1e6f;
    for (int i=0;i<count;i++) {
        const float* p=v[i].pos;
        if (!(p[3]>0.00001f)) return false;
        const float x=st.viewport[0]+(0.5f+0.5f*p[0]/p[3])*st.viewport[2];
        const float y=st.viewport[1]+(0.5f-0.5f*p[1]/p[3])*st.viewport[3];
        l=std::min(l,x); r=std::max(r,x); t=std::min(t,y); b=std::max(b,y);
    }
    box[0]=l; box[1]=r; box[2]=t; box[3]=b;
    return true;
}

struct WideCell {
    float shift=0, low[2]{}, high[2]{};
    float box[4]{};      // V7: guest bounds when hasBox
    bool guard=false, hasBox=false;
    void fit(const GxVertex* v,const fepor::rt::GxRenderState& st,
             const fepor::rt::GxTextureDesc* tex,bool battle,int count) {
        shift=0; guard=false; hasBox=false;
        if (battle && !st.perspective && st.viewport[2]>1) {
            if (!wide_box(v,st,count,box)) return;
            hasBox=true;
            const float l=box[0], r=box[1], t=box[2], b=box[3];
            // Top: crest, gauges, digits, weapon. Bottom: paired nameplates.
            // The original layout has its centre at 304 guest columns.
            if (((t>=3 && b<=103) || (t>=350 && b<=416)) && r-l<=208 && b-t<=82) {
                if (l>=70 && r<=304) shift=-61;
                else if (l>=304 && r<=535) shift=62;
            }
        }
        if (!tex) return;
        if (st.perspective && (tex->width>256 || tex->height>256)) return;
        const float dim[2]={tex->width*tex->uv_s,tex->height*tex->uv_t};
        const float q=v[0].uv[0][2];
        if (!(q>0.00001f)) return;
        bool inset=false;
        for (int k=0;k<2;k++) {
            if (!(dim[k]>=8)) return;
            float a=1e6f,b=-1e6f;
            for(int i=0;i<count;i++){
                if (v[i].uv[0][2]!=q) return;
                const float u=v[i].uv[0][k];
                a=std::min(a,u); b=std::max(b,u);
            }
            for(int i=0;i<count;i++){
                float u=v[i].uv[0][k];
                if (u!=a && u!=b) return; // no general meshes
            }
            const float size=k?float(tex->height):float(tex->width);
            const float x=a*dim[k]/q,y=b*dim[k]/q;
            if (!(x>=-0.01f && y<=size+0.01f && y-x>=4)) return;
            low[k]=a; high[k]=b;
            // Do not contract the outer edges of clamped textures, or
            // re-inset artwork already addressed at texel centres.
            const bool repeat=k?tex->wrap_t:tex->wrap_s;
            const float delta=0.5f*q/dim[k];
            if ((x>0.1f || repeat) && std::abs(x-std::round(x))<0.05f) {
                low[k]+=delta; inset=true;
            }
            if ((y<size-0.1f || repeat) && std::abs(y-std::round(y))<0.05f) {
                high[k]-=delta; inset=true;
            }
        }
        guard=inset;
    }
};


// V7: record unshifted mid-size panels; keep small cells inside them (text
// in the battle dialogue box) and runs across the centre at their place.
// Full-screen layers (fades, backdrops) are not panels.
void Renderer::wide_adjust(WideCell& cell, bool runFixed) {
    const float w = cell.box[1] - cell.box[0], h = cell.box[3] - cell.box[2];
    if (cell.shift == 0) {
        uint32_t& count = widePanelN_[widePanelCur_];
        if (w > 208.f && w < 533.f && h >= 24.f && h <= 200.f && count < kWidePanels)
            widePanels_[widePanelCur_][count++] = WidePanel{cell.box[0], cell.box[1], cell.box[2], cell.box[3]};
        return;
    }
    if (runFixed) {
        cell.shift = 0;
        ++wideKeptRun_;
        return;
    }
    if (w > 40.f || h > 40.f) return;
    for (uint32_t f = 0; f < 2; ++f) {
        for (uint32_t i = 0; i < widePanelN_[f]; ++i) {
            const WidePanel& p = widePanels_[f][i];
            if (cell.box[0] >= p.l - 1.f && cell.box[1] <= p.r + 1.f &&
                cell.box[2] >= p.t - 1.f && cell.box[3] <= p.b + 1.f) {
                cell.shift = 0;
                ++wideKeptPanel_;
                return;
            }
        }
    }
}

// V27: map talk boxes. The background (drawn first) and frame pieces have
// fixed guest geometry: top box 94.0/95.6 left, rows 20-138; bottom box
// 514.0/511.0 right, rows 316-434. Everything drawn inside one this frame
// (portrait, tiles, name plate, text, arrow) moves with it, like the battle HUD.
void Renderer::talk_adjust(WideCell& cell, const GxVertex* v, const fepor::rt::GxRenderState& st,
                           int count, bool panelCandidate) {
    float b[4];
    if (!wide_box(v, st, count, b)) return;
    const float l=b[0], r=b[1], t=b[2], bot=b[3];
    auto nearv=[](float a, float x, float y){ return std::abs(a-x)<1.5f || std::abs(a-y)<1.5f; };
    // Invisible (alpha 0) boxes are drawn before a talk fades in: ignore them.
    if (panelCandidate && r-l>=30.f && v[0].col[0][3]>0.004f) {
        if (nearv(t,20.f,22.f) && nearv(bot,138.f,134.f) && nearv(l,94.0f,95.6f)) {
            talkLeft_=true; talkLeftR_=std::max(talkLeftR_, r);
        } else if (nearv(t,316.f,318.f) && nearv(bot,434.f,430.f) && nearv(r,514.0f,511.0f)) {
            if (!talkRight_ || l<talkRightL_) talkRightL_=l;
            talkRight_=true;
        }
    }
    // Text scrolling out of the box stays under its scissor; it moves too.
    if (talkLeft_ && l>=67.f && r<=talkLeftR_+30.f && t>=-40.f && bot<=165.f) {
        cell.shift=-61; ++talkShifted_;
    } else if (talkRight_ && l>=talkRightL_-30.f && r<=551.f && t>=285.f && bot<=488.f) {
        cell.shift=62; ++talkShifted_;
    }
}

// V38: every one of these windows draws its background before its contents.
// Recognise the background by its texture, note the area it covers, and move
// whatever is drawn inside that area afterwards by the same amount.
void Renderer::side_adjust(WideCell& cell, const GxVertex* v, const fepor::rt::GxRenderState& st,
                           const fepor::rt::GxTextureDesc* tex, int count) {
    if (!tex && !sideN_) return;
    float b[4];
    if (!wide_box(v, st, count, b)) return;
    const float l=b[0], r=b[1], t=b[2], bot=b[3];
    if (tex && (tex->format==14 || tex->format==6) && sideN_<kSideWindows) {
        const auto is=[&](unsigned w, unsigned h) { return tex->width==w && tex->height==h; };
        const float mid=0.5f*(l+r);
        const float shift=std::abs(mid-304.f)<40.f ? 0.f : mid<304.f ? -61.f : 62.f;
        const auto add=[&](float dl, float dr, float dt, float db, float by) {
            side_[sideN_++]=SideWindow{l-dl, r+dr, t-dt, bot+db, is(112,8) ? l : -2.f, by};
        };
        if (tex->format==6) {
            if (is(184,32)) add(2,2,2,2,0);           // command name: already at the side
        } else if (is(112,8)) add(9,9,14,14,shift);   // menu or item list
        else if (is(264,96)) add(8,20,40,6,shift);    // unit panel, portrait above it
        else if (is(272,128)) add(4,4,4,4,shift);     // weapon stats
        else if (is(56,56)) add(12,12,12,12,shift);   // weapon triangle
        else if (is(168,272)) add(8,20,4,4,shift);    // battle forecast
        else if (is(32,40) && t>300.f && r-l>18.f && r-l<21.f && bot-t>38.f && bot-t<42.f &&
                 (!sideN_ || side_[sideN_-1].edge!=-1.f)) {
            // Place name: the right end comes first, then the rest leftwards.
            // Its right edge lines up with the talk box at the bottom right.
            add(230,2,3,3, r>304.f ? std::round(576.f-r) : -61.f);
            side_[sideN_-1].edge=-1.f;
        }
    }
    const bool hand=tex && tex->format==14 && tex->width==40 && tex->height==40;
    for (uint32_t i=sideN_; i-->0;) {
        const SideWindow& w=side_[i];
        // The pointing hand hangs over the left edge of its window.
        const bool in=(l>=w.l && r<=w.r && t>=w.t && bot<=w.b) ||
            (hand && w.edge>=0.f && r>w.edge-12.f && l<w.edge+12.f && t>=w.t-20.f && bot<=w.b+24.f);
        if (in) { cell.shift=w.shift; return; }
    }
    // Any other box over the windows (a question, say) stays, and so does its text.
    if (sideN_ && sideN_<kSideWindows && r-l>=90.f && r-l<560.f && bot-t>=60.f && v[0].col[0][3]>0.004f)
        side_[sideN_++]=SideWindow{l, r, t, bot, -2.f, 0.f};
}

bool Renderer::on_draw(const Event& ev) {
    if (!ev.state) return true;
    const fepor::rt::GxRenderState& st = *ev.state;
    const DrawTraits& tr = traits(st);
    const uint32_t stages = tr.stages, nuv = tr.nuv, usedMaps = tr.usedMaps;

    const auto* map = ev.map.get();
    const size_t n = map ? map->count : ev.verts.size();
    // Detect the two side rails of the dialogue backdrop and lower box.
    // Keep coordinates in guest pixels. Background tiles can be separate draws.
    if (!map && !st.perspective && !widePacked_ && usedMaps && stages<=2 &&
        panelEdges_!=15 && n>=4 && n<=64) {
        for (const auto& v : ev.verts) {
            if (!(v.pos[3]>0.00001f)) continue;
            const float x=st.viewport[0]+(0.5f+0.5f*v.pos[0]/v.pos[3])*st.viewport[2];
            const unsigned edge=std::abs(x-76.f)<2.f ? 1u : std::abs(x-532.f)<2.f ? 2u : 0u;
            if (!edge) continue;
            const float y=st.viewport[1]+(0.5f-0.5f*v.pos[1]/v.pos[3])*st.viewport[3];
            if (std::abs(y)<4.f) panelEdges_|=edge;
            if (std::abs(y-297.f)<6.f || std::abs(y-448.f)<4.f) panelEdges_|=edge<<2;
        }
    }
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

    const auto grid = nativeGrid(resIndex_);
    // scissor (guest pixels) scaled to the full EFB canvas
    const int gx0 = std::max(0, (int)st.scissor[0]);
    const int gy0 = std::max(0, (int)st.scissor[1]);
    const int gx1 = std::min((int)fepor::rt::kEfbW - 1, (int)st.scissor[0] + (int)st.scissor[2] - 1);
    const int gy1 = std::min((int)fepor::rt::kEfbH - 1, (int)st.scissor[1] + (int)st.scissor[3] - 1);
    if (gx0 > gx1 || gy0 > gy1) return true;
    int sx0 = std::clamp(grid.x(gx0), 0, (int)efbW_ - 1);
    const int sy0 = std::clamp(grid.y(gy0), 0, (int)efbH_ - 1);
    int sx1 = std::clamp(grid.x((gx1 + 1)) - 1, 0, (int)efbW_ - 1);
    const int sy1 = std::clamp(grid.y((gy1 + 1)) - 1, 0, (int)efbH_ - 1);
    if (sx0 > sx1 || sy0 > sy1) return true;

    const uint32_t stride = map ? 24u : 24u + 12u * nuv;
    const size_t vbytes = out_n * stride;
    if (vbytes > kVtxSize - 16) return true;
    if (!reserve(map ? 3072 : 2304, (uint32_t)((vbytes + 15) & ~15u))) {
        skipped_++;
        return true;
    }
    Slot& s = slots_[curSlot_];
    DkCmdBuf cb = s.cb;

    // vertices: pos f32x4, colours unorm8x4, nuv texture coordinate sets f32x3
    bool pixelPoint=false, areaCandidate=false, textBatch=false, unitPortrait=false;
    uint8_t* vdst = s.cpu + kVtxOff + s.vtxUsed;
    bool useIndex=false;
    DkGpuAddr vgpu = s.gpu + kVtxOff + s.vtxUsed;
    if (map) {
        ++mapDraws_;
        uint8_t expanded[fepor::rt::MapPacket::limit * 6 / 4][24];
        const void* src = map->bytes;
        if (ev.prim == fepor::rt::GxPrim::Quads) {
            size_t to=0;
            for (size_t q=0;q+3<n;q+=4)
                for (int k : {0,1,2,0,2,3}) std::memcpy(expanded[to++],map->bytes[q+k],24);
            src=expanded;
        }
        // Disjoint ranges in a fenced slot. A byte-for-byte match permits
        // reuse even when draw order changes. Never reuse matrices this way.
        const bool mesh=out_n>=12 && out_n<=128 &&
            (prim==DkPrimitive_TriangleStrip || prim==DkPrimitive_Triangles ||
             prim==DkPrimitive_TriangleFan);
        const uint32_t bytes=uint32_t(vbytes)+(mesh?((uint32_t(out_n)*2+7)&~7u):0u);
        if(s.mapUsed+bytes<=kMapSize){
            auto* dst=s.cpu+kMapOff+s.mapUsed;
            vgpu=s.gpu+kMapOff+s.mapUsed;
            const bool same=s.mapUsed+vbytes<=s.mapValid && std::memcmp(dst,src,vbytes)==0;
            if(same)++mapHits_;
            else std::memcpy(dst,src,vbytes);
            bool changed=!same;
            bool reject=false;
            if(mesh){
                if(s.meshNumber==s.meshCache.size())s.meshCache.emplace_back();
                auto& info=s.meshCache[s.meshNumber++];
                if(!same || info.generation+1!=s.meshGeneration ||
                   info.offset!=s.mapUsed || info.count!=out_n){
                    uint16_t ids[128];
                    info.build(static_cast<const uint8_t*>(src),unsigned(out_n),ids);
                    info.offset=s.mapUsed;
                    info.count=uint32_t(out_n);
                    if(info.unique*5<=out_n*4){
                        std::memcpy(dst+vbytes,ids,2*out_n);
                        changed=true;
                    }
                }
                info.generation=s.meshGeneration;
                meshInput_+=out_n;
                reject=st.perspective && stages>=3 &&
                       info.outside(map->u,st.viewport,gx0,gy0,gx1,gy1);
                if(reject){ ++meshRejected_; meshHidden_+=out_n; }
                else if(info.unique*5<=out_n*4){
                    useIndex=true;
                    ++meshIndexed_;
                    meshRepeat_+=out_n-info.unique;
                }
            }
            s.mapUsed+=bytes;
            if(changed)s.dirtyMapEnd=s.mapUsed;
            s.mapValid=std::max(s.mapValid,s.mapUsed);
            if(reject){
                // Preserve scene classification for the UI and AA passes.
                ++widePacked_; ++wideMulti_; ++movieDraws_;
                return true;
            }
        } else {
            std::memcpy(vdst,src,vbytes);
            s.vtxUsed += (uint32_t)((vbytes+15)&~15u);
        }
    } else {
        s.vtxUsed += (uint32_t)((vbytes + 15) & ~15u);
        WideCell cell;
        const bool one = usedMaps && !(usedMaps & (usedMaps-1)) && nuv==1 && stages<=2;
        const unsigned slot = one ? __builtin_ctz(usedMaps) : 0;
        const auto* tile = one && ev.efb_tex[slot]<0 ? &st.textures[slot] : nullptr;
        // V38: the battle gauges announce themselves with their own texture, before
        // anything that belongs to them. V7 guessed battles from the number of map
        // draws, which small arenas such as the prologue's never reached.
        if (tile && !st.perspective && tile->format==5 && tile->width==600 && tile->height==224) battleHud_=true;
        const bool battle = battleHud_ && stages<=2 && !st.perspective &&
                            (!usedMaps || (one && tile));
        // V27: talk over a 3D scene, not a 4:3 backdrop. V36: battle scenes too.
        const bool talk = kTalkAnchor && widePacked_>=32 && stages<=2 &&
                          !st.perspective && st.viewport[2]>1 && (!usedMaps || (one && tile));
        const bool side = talk && !battleHud_ && (sideN_ || tile);
        const bool talkPanel = talk && (!usedMaps ||
            (tile->format==14 && tile->width==496 && tile->height==152));
        bool grow=false;
        PixelUI::Rect rect{};
        const bool unitUI=tile && !st.perspective && !widePacked_ && !wideMulti_ &&
                          (unitEdge_ || unitLast_);
        const bool fontUI=tile && !st.perspective && tile->format<=3 &&
                          tile->width>=32 && tile->height>=32 && tile->width<=512 &&
                          tile->height<=512;
        const bool photoUI=tile && !st.perspective && widePacked_ && wideMulti_ &&
                           (tile->format==8 || tile->format==9 || tile->format==10 ||
                            tile->format==6 || tile->format==5) &&
                           tile->width>=60 && tile->height>=56 && tile->width<=512 && tile->height<=512;
        // CI8 portrait bases and animation tiles share the same guest scale.
        // The animated layers can precede the portrait and move with the speaker.
        const bool dialogueUI=tile && !st.perspective && tile->format==9 &&
            ((tile->width==192 && tile->height==128) ||
             (tile->width>=8 && tile->width<=48 && tile->height>=8 && tile->height<=40));
        bool eligible=unitUI || fontUI || photoUI || dialogueUI;
        if(eligible && ev.prim==fepor::rt::GxPrim::Quads && n>4) {
            // Sampler state applies to the whole batch. Preflight mixed draws.
            for(size_t i=0;i+3<n;i+=4) {
                if(rect.classify(&ev.verts[i],4,st,*tile,unitUI,fontUI,photoUI)==PixelUI::Other) {
                    eligible=false;
                    break;
                }
            }
        }
        bool allPixels=eligible, hasPixels=false, glyph=false;
        bool safeArea=true, photo=false, aligned=false;
        unsigned matched=0;
        int minShift=0,maxShift=0;
        // V7: one GX draw can carry a whole dialogue line. Group glyph-size
        // quads into runs on one baseline; a run across the layout centre
        // (guest x 304) is text, not a side HUD element, and stays put.
        constexpr size_t kRunQuads = 512;
        uint8_t runFixed[kRunQuads];
        const size_t nquads = n / 4;
        const bool runs = battle && ev.prim == fepor::rt::GxPrim::Quads && nquads >= 2 &&
                          nquads <= kRunQuads && st.viewport[2] > 1;
        if (runs) {
            float bx[kRunQuads][4];
            uint16_t order[kRunQuads];
            size_t m = 0;
            for (size_t q = 0; q < nquads; ++q) {
                runFixed[q] = 0;
                if (!wide_box(&ev.verts[q * 4], st, 4, bx[q])) continue;
                if (bx[q][1] - bx[q][0] > 40.f || bx[q][3] - bx[q][2] > 40.f) continue;
                order[m++] = (uint16_t)q;
            }
            std::sort(order, order + m, [&](uint16_t a, uint16_t b) {
                const float ra = std::floor(bx[a][2] * 0.25f), rb = std::floor(bx[b][2] * 0.25f);
                return ra != rb ? ra < rb : bx[a][0] < bx[b][0];
            });
            for (size_t i = 0; i < m;) {
                size_t j = i + 1;
                float rl = bx[order[i]][0], rr = bx[order[i]][1];
                while (j < m) {
                    const float* c = bx[order[j]];
                    const float* pv = bx[order[j - 1]];
                    if (std::abs(c[2] - pv[2]) > 3.f || std::abs(c[3] - pv[3]) > 3.f || c[0] - rr > 16.f) break;
                    rr = std::max(rr, c[1]);
                    ++j;
                }
                if (j - i >= 2 && rl < 304.f && rr > 304.f)
                    for (size_t k = i; k < j; ++k) runFixed[order[k]] = 1;
                i = j;
            }
        }
        auto prepareCell = [&](size_t base,int count=4) {
            cell.fit(&ev.verts[base],st,tile,battle,count);
            if (battle && cell.hasBox)
                wide_adjust(cell, runs && count == 4 && (base / 4) < nquads && runFixed[base / 4]);
            if (talk) talk_adjust(cell, &ev.verts[base], st, count, talkPanel);
            if (side && cell.shift==0) side_adjust(cell, &ev.verts[base], st, tile, count);
            grow=false;
            if(eligible) {
                const auto kind=rect.classify(&ev.verts[base],count,st,*tile,unitUI,fontUI,photoUI);
                glyph=kind==PixelUI::Glyph; textBatch|=glyph;
                // Match the working nearest mode on both layers, including
                // pixels behind the moving tiles. Keep map photos independent.
                unitPortrait|=kind==PixelUI::Face || kind==PixelUI::Portrait || kind==PixelUI::Dialogue;
                // V27: eye/mouth tiles fill holes in the base portrait, which is
                // drawn after them. A tile edge within the rasteriser's precision
                // of a pixel centre left a 1 px column of neither (the line on Ike
                // in 720p). Grow tiles by 1/16 px; the opaque base covers the rest.
                grow=kTileGrow && kind==PixelUI::Dialogue && count==4 &&
                     !(tile->width==192 && tile->height==128);
                if (grow) ++talkGrown_;
                const bool mini=kind==PixelUI::Popup;
                photo|=mini;
                aligned=glyph || (mini && (std::abs(rect.extent[0]-tile->width)>.001f ||
                                            std::abs(rect.extent[1]-tile->height)>.001f));
                if(kind==PixelUI::Other) allPixels=false;
                else {
                    hasPixels=true;
                    // Draws share one sampler. Filter glyphs only when their
                    // boundaries land on the atlas grid. Portraits must fill
                    // their own texture to avoid drawing neighbouring tiles.
                    if(glyph || mini) {
                        for(int axis=0;axis<2;++axis) {
                            float dim=axis?tile->height*tile->uv_t:tile->width*tile->uv_s;
                            float src=rect.uv0[axis]*dim/ev.verts[base].uv[0][2];
                            if(std::abs(src-std::round(src))>.001f ||
                               std::abs(rect.extent[axis]-std::round(rect.extent[axis]))>.001f)
                                safeArea=false;
                        }
                    } else if(tile->format!=9 ||
                              std::abs(rect.extent[0]-tile->width)>.001f ||
                              std::abs(rect.extent[1]-tile->height)>.001f) safeArea=false;
                    if(kind==PixelUI::Face) ++matched;
                    static unsigned seen[6]{};
                    if(seen[kind]<6) {
                        ++seen[kind];
                        fepor::rt::log_printf("pixel-ui %s fmt=%u %ux%u at %.2f,%.2f size %.2fx%.2f src %.2fx%.2f\n",
                            kind==PixelUI::Dialogue?"dialogue":glyph?"glyph":kind==PixelUI::Face?"face":kind==PixelUI::Popup?"map-photo":"base",unsigned(tile->format),
                            tile->width,tile->height,rect.origin[0],rect.origin[1],rect.span[0],
                            rect.span[1],rect.extent[0],rect.extent[1]);
                    }
                    if(aligned) {
                        rect.alignPixels(grid,cell.shift,st,ev.verts[base].pos[3]);
                        static unsigned textReports=0;
                        if(textReports<12 && rect.extent[0]>=6 && rect.origin[0]>=0) {
                            ++textReports;
                            fepor::rt::log_printf("area-ui glyph fmt=%u atlas=%ux%u src=%.2fx%.2f guest=%.2fx%.2f\n",
                                unsigned(tile->format),tile->width,tile->height,rect.extent[0],
                                rect.extent[1],rect.span[0],rect.span[1]);
                        }
                    }
                    cell.guard=false;
                }
            }
            if (cell.guard) ++wideCells_;
            if (cell.shift<0) {minShift=(int)cell.shift; ++wideLeft_;}
            if (cell.shift>0) {maxShift=(int)cell.shift; ++wideRight_;}
        };
        auto put = [&](size_t idx) {
            const GxVertex& v = ev.verts[idx];
            uint8_t* p = vdst;
            float pos[4] = {v.pos[0], v.pos[1], v.pos[2], v.pos[3]};
            if (aligned) {
                for(int j=0;j<2;++j)
                    pos[j]+=rect.snap[j][v.pos[j]==rect.edge[j]?0:1];
            }
            if (grow) {
                // Edges as classify() saw them: edge[0] is the left x, edge[1] the top y (clip).
                const float gx=2.f*pos[3]*(608.f/grid.w)/(16.f*st.viewport[2]);
                const float gy=2.f*pos[3]*(448.f/grid.h)/(16.f*st.viewport[3]);
                pos[0]+=v.pos[0]==rect.edge[0]?-gx:gx;
                pos[1]+=v.pos[1]==rect.edge[1]?gy:-gy;
            }
            if (cell.shift!=0) pos[0]+=2.f*cell.shift*pos[3]/st.viewport[2];
            std::memcpy(p, pos, 16);
            for (int k = 0; k < 4; k++) p[16 + k] = color_byte(v.col[0][k]);
            for (int k = 0; k < 4; k++) p[20 + k] = color_byte(v.col[1][k]);
            for (uint32_t k = 0; k < nuv; k++) {
                float uv[3] = {v.uv[k][0], v.uv[k][1], v.uv[k][2]};
                if (cell.guard && k==0) {
                    uv[0]=std::clamp(uv[0],cell.low[0],cell.high[0]);
                    uv[1]=std::clamp(uv[1],cell.low[1],cell.high[1]);
                }
                std::memcpy(p + 24 + 12 * k, uv, 12);
            }
            vdst += stride;
        };
        if (ev.prim == fepor::rt::GxPrim::Quads) {
            // GX quads: (0,1,2) and (0,2,3) (same split as the software renderer)
            for (size_t q = 0; q + 3 < n; q += 4) {
                if (tile || battle || talk) prepareCell(q);
                put(q);
                put(q + 1);
                put(q + 2);
                put(q);
                put(q + 2);
                put(q + 3);
            }
        } else {
            if ((tile || battle || talk) && out_n==4 &&
                (ev.prim==fepor::rt::GxPrim::TriangleStrip || ev.prim==fepor::rt::GxPrim::TriangleFan))
                prepareCell(0);
            else if ((tile || battle || talk) && out_n==6 && ev.prim==fepor::rt::GxPrim::Triangles &&
                     !st.perspective) prepareCell(0,6);
            for (size_t i = 0; i < out_n; i++) put(i);
        }
        pixelPoint=hasPixels && allPixels;
        areaCandidate=pixelPoint && !unitPortrait && safeArea &&
                      (textBatch?menu_state().text.load():menu_state().ui.load())==0;
        if(photo && areaCandidate) ++photoDraws_;
        if(pixelPoint) faceMatches_+=matched;
        // Move local scissors with their panel. Full-canvas clips stay fixed.
        if ((minShift || maxShift) && (gx0>0 || gx1<607)) {
            const int a=(minShift && maxShift)?minShift:minShift+maxShift;
            const int b=(minShift && maxShift)?maxShift:minShift+maxShift;
            sx0=grid.x(std::clamp(gx0+a,0,607));
            sx1=grid.x(std::clamp(gx1+1+b,1,608))-1;
        }
    }
    if (map) ++widePacked_;
    if (stages >= 3) { ++wideMulti_; ++movieDraws_; }
    // textures
    DkResHandle handles[8];
    const bool fastFs = stages == 1;
    const uint32_t fastMode = tr.fastMode, tevKind = tr.tevKind, shaderKind = tr.shaderKind;
    const bool shadowFs = tr.shadow;
    if (shadowFs) unitEdge_=true;
    g_render_last_stages.store(stages, std::memory_order_relaxed);
    g_render_last_shader.store(shaderKind, std::memory_order_relaxed);
    if (shaderKind == 2) fastDraws_++;
    else if (shaderKind == 1) oneDraws_++;
    else if (shaderKind == 3) shadowDraws_++;
    else if (shaderKind >= 4) tevDraws_++;
    else genDraws_++;
    bool movieQuad = false;
    uint32_t uvPick = 0;
    // Rebuild the full handle table for each draw, including unused slots.
    float tex[8][4];
    // Runs of map draws share state and textures: reuse the previous result.
    // Framebuffer copies and white fallbacks can change without a new state.
    const bool texRepeat = map && texRun_.serial == st.serial && texRun_.matches(ev);
    if (texRepeat) {
        std::memcpy(handles, texRun_.handles, sizeof handles);
        std::memcpy(tex, texRun_.tex, sizeof tex);
        mipDraws_ += texRun_.mips;
    } else {
    bool keep = map != nullptr;
    const uint64_t mipsBefore = mipDraws_;
    for(int m=0;m<8;++m){
        uint32_t imgId = kDescWhite;
        uint32_t sampId = 0;
        float us = 1.0f, vs = 1.0f;
        float copyMode = 0.0f, wrapPack = 0.0f;
        if ((ev.used_tex & (1u << m)) != 0) {
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            // Use the hardware bilinear sampler on small UI sprites only.
            // Preserve original filtering on perspective geometry and copies.
            const bool uiSprite = !map && !st.perspective && stages <= 2 &&
                                  ev.efb_tex[m] < 0 && td.width <= 512 && td.height <= 256 &&
                                  ev.used_tex && !(ev.used_tex & (ev.used_tex-1));
            const bool areaUI=areaCandidate && !shadowFs && (usedMaps & (1u<<m)) &&
                              ev.efb_tex[m]<0 && td.width && td.height;
            const bool linear = pixelPoint ? (!unitPortrait && (areaUI || (textBatch?menu_state().text.load():menu_state().ui.load())==2))
                : uiSprite ? menu_state().ui.load()!=1 : (td.mag_linear | td.min_linear)!=0;
            if(areaUI) {
                static unsigned emitted[2]{};
                if(emitted[td.format==9]++<4)
                    fepor::rt::log_printf("area-ui active fmt=%u %ux%u shader=%u\n",
                        unsigned(td.format),td.width,td.height,shaderKind);
            }
            sampId = sampler_id(td.wrap_s, td.wrap_t, linear);
            // V9: game-requested mip filtering on regular (non-UI) textures.
            const bool mipOK = !pixelPoint && !uiSprite && !areaUI && ev.efb_tex[m] < 0;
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
                const auto& pic = ev.snap[m];
                const bool movie = m < 3 && ev.used_tex == 7 && stages == 4 &&
                    td.format == 1 && pic &&
                    ((pic->w == (m ? 304 : 608) && pic->h == (m ? 224 : 448)) ||
                     (pic->w == (m ? 320 : 640) && pic->h == (m ? 240 : 480)));  // V38: chapter movies
                if (movie && m == 0) movieQuad = true;
                const uint32_t want = mipOK && !movie ? mip_levels_for(td) : 1;
                imgId = gpu_texture(pic, movie ? m : -1, want);
                if (want > 1 && imgId < sizeof descLevels_ && descLevels_[imgId] > 1) {
                    sampId = sampler_id(td.wrap_s, td.wrap_t, linear, td.mip_mode);
                    mipDraws_++;
                }
            }
        }
        if ((ev.used_tex & (1u << m)) && copyMode == 0.0f) {
            const fepor::rt::GxTextureDesc& td = st.textures[m];
            us *= td.uv_s;
            vs *= td.uv_t;
            // Pass dimensions through the existing per-map state cache.
            // Positive z is still reserved for framebuffer copies.
            if(areaCandidate && !shadowFs && (usedMaps & (1u<<m)) && td.width && td.height) {
                copyMode=-float(td.width);
                wrapPack=float(td.height);
            }
        }
        tex[m][0] = us;
        tex[m][1] = vs;
        tex[m][2] = copyMode;
        tex[m][3] = wrapPack;
        handles[m] = dkMakeTextureHandle(imgId, sampId);
        if ((ev.used_tex & (1u << m)) && (ev.efb_tex[m] >= 0 || imgId == kDescWhite)) keep = false;
    }
    texRun_.serial = 0;
    if (keep && !movieQuad) {
        texRun_.serial = st.serial;
        texRun_.mips = (uint32_t)(mipDraws_ - mipsBefore);
        texRun_.used = ev.used_tex;
        for (int m = 0; m < 8; m++) texRun_.uid[m] = ev.snap[m] ? ev.snap[m]->uid : 0;
        std::memcpy(texRun_.handles, handles, sizeof handles);
        std::memcpy(texRun_.tex, tex, sizeof tex);
    }
    }
    // One-stage fast shader: it samples tex0 and interpolates one uv set, so
    // bind the stage's texture map there and pass its texcoord index.
    if (fastFs && st.tev[0].tex_enable) {
        const int m0 = st.tev[0].texmap & 7;
        handles[0] = handles[m0];
        uvPick = (uint32_t)(st.tev[0].texcoord & 7);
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
    // Fit already pillarboxed THP quads once. Align an EFB silhouette
    // with its source when the wide UI projection compressed the overlay.
    float correctedVp[4];
    const float* drawVp = st.viewport;
    const bool silhouette = shadowFs && ev.efb_tex[0] >= 0 &&
                            ev.efb_tex[0] == ev.efb_tex[1];
    if (!map && (movieQuad || silhouette) && ev.verts.size() >= 4 && ev.verts.size() <= 8) {
        float left=1e9f, right=-1e9f, top=1e9f, bottom=-1e9f;
        float u0=1e9f, u1=-1e9f;
        bool valid=true;
        for (const auto& vert : ev.verts) {
            const float w=vert.pos[3];
            if (!(w > 0.00001f)) {valid=false; break;}
            const float x=drawVp[0]+(0.5f+0.5f*vert.pos[0]/w)*drawVp[2];
            const float y=drawVp[1]+(0.5f-0.5f*vert.pos[1]/w)*drawVp[3];
            if (!std::isfinite(x) || !std::isfinite(y)) {valid=false; break;}
            left=std::min(left,x); right=std::max(right,x);
            top=std::min(top,y); bottom=std::max(bottom,y);
            if (silhouette) {
                const float q=vert.uv[0][2];
                if (!(q > 0.00001f)) {valid=false; break;}
                const float u=vert.uv[0][0]/q;
                u0=std::min(u0,u); u1=std::max(u1,u);
            }
        }
        const float span=right-left;
        float wanted=span, origin=left;
        if (valid && movieQuad && span>=430 && span<=612 && top>=-8 &&
            top<=8 && bottom>=440 && bottom<=456) {
            // 456 of the 608 visible columns -> 960 of 1280 pixels.
            nativeMovie_=true;
            wanted=456.0f;
            origin=76.0f;
        } else if (valid && movieQuad && span>=456 && span<=612 && top<-8 && bottom>456) {
            // V38: chapter movies overfill the 4:3 picture on all sides, in proportion.
            // Keep that, and black out the sides a 4:3 screen never showed.
            nativeMovie_=true;
        } else if (valid && silhouette && span>32 && u0>=-0.025f && u1<=1.025f && u1>u0) {
            const unsigned slot=unsigned(ev.efb_tex[0]) % kCopySlots;
            const float sourceSpan=(u1-u0)*copyGuestW_[slot];
            const float sourceX=copyGuestX_[slot]+u0*copyGuestW_[slot];
            // Only correct known wide compression. Keep partial effects,
            // intentional translations, stale copies and other TEV passes intact.
            if (copyId_[slot]==ev.efb_tex[0] && sourceSpan>0 &&
                span>0.69f*sourceSpan && span<0.85f*sourceSpan &&
                std::abs(left+span*0.5f-sourceX-sourceSpan*0.5f)<16.0f) {
                wanted=sourceSpan;
                origin=sourceX;
            }
        }
        const int fill=movieQuad && nativeMovie_ ? menu_state().movie.load(std::memory_order_relaxed) : 0;
        if (valid && span>0 && (wanted!=span || origin!=left || fill)) {
            const float factor=wanted/span;
            std::memcpy(correctedVp,drawVp,sizeof correctedVp);
            correctedVp[0]=origin+(drawVp[0]-left)*factor;
            correctedVp[2]=drawVp[2]*factor;
            // V39: grow the 4:3 picture (456 x 448 guest pixels around the centre) over the
            // whole screen: 1 stretches it sideways, 2 also cuts off the top and bottom.
            if (fill) {
                constexpr float grow=608.f/456.f;
                correctedVp[0]=304.f+(correctedVp[0]-304.f)*grow;
                correctedVp[2]*=grow;
                if (fill==2) {
                    correctedVp[1]=224.f+(correctedVp[1]-224.f)*grow;
                    correctedVp[3]*=grow;
                }
            }
            drawVp=correctedVp;
        }
        static unsigned loggedMovie=0, loggedShadow=0;
        unsigned& logged=movieQuad?loggedMovie:loggedShadow;
        if (valid && logged<3) {
            ++logged;
            fepor::rt::log_printf("wide layout: %s x %.2f width %.2f -> x %.2f width %.2f, y %.2f..%.2f\n",
                movieQuad?"video":"outline",left,span,origin,wanted,top,bottom);
        }
    }
    DkGpuAddr vpAddr, stAddr;
    const unsigned fogged = st.fog.on() ? 1 : 0;
    const bool fogCurve = st.fog.a[3] > 3.f;  // only the generic shaders have the exponential curves
    VertUbo v{{drawVp[0],drawVp[1],drawVp[2],drawVp[3]},
              {0.5f*float(fepor::rt::kEfbW),0,0,0}, {float(uvPick),0,0,0}, {}, {}, {}};
    if (fogged) {
        const auto& f = st.fog;
        v = {{v.vp[0],v.vp[1],v.vp[2],v.vp[3]}, {v.efb[0],0,0,0}, {v.pick[0],0,0,0},
             {f.a[0],f.a[1],f.a[2],f.c[3]}, {f.b[0],f.b[1],f.b[2],f.a[3]}, {f.c[0],std::sqrt(std::max(f.b[3],0.f)),0,0}};
    }
    if (map) {
        if (s.prevMapUbo && !std::memcmp(s.prevMapUbo,&v,sizeof v) &&
            !std::memcmp(s.prevMapUbo+sizeof v,&map->u,sizeof map->u)) {
            vpAddr=s.prevMapAddr;
        } else {
            auto* dst=alloc_ubo(sizeof(MapUbo),vpAddr);
            std::memcpy(dst,&v,sizeof v);
            std::memcpy(dst+sizeof v,&map->u,sizeof map->u);
            s.prevMapUbo=dst;
            s.prevMapAddr=vpAddr;
        }
    } else if (s.hasVp && !std::memcmp(&s.vp, &v, sizeof v)) {
        vpAddr = s.vpAddr;
    } else {
        uint8_t* pu = alloc_ubo(sizeof(VertUbo), vpAddr);
        std::memcpy(pu, &v, sizeof v);
        s.hasVp = true;
        s.vpAddr = vpAddr;
        s.vp = v;
    }
    // Each exact TEV match samples consecutive maps starting at zero.
    // Keep the original programs for EFB copies and UI. Include variant
    // in the binding cache so a copy can follow an ordinary draw safely.
    bool direct=!fogCurve && tevKind>=4 && tevKind<=8 && !areaCandidate && (map || st.perspective)
        && usedMaps==((1u<<stages)-1u) && (ev.used_tex & usedMaps)==usedMaps;
    if(direct) {
        for(unsigned idx=0;idx<stages;++idx)
            if(ev.efb_tex[idx]>=0) { direct=false; break; }
        if(direct) ++directDraws_;
    }
    if(direct) {
        // Only these fields are read by the 2-5 stage direct programs.
        DirectBlock data{};
        for(unsigned i=0;i<stages;++i) {
            data.scale[i][0]=tex[i][0];
            data.scale[i][1]=tex[i][1];
        }
        auto alpha=[&](unsigned i) {
            int k=st.tev[i].konst_alpha;
            if(k<=7) return 1.f-.125f*float(k);
            if(k>=16 && k<=31) return float(st.konst[k&3][(k-16)>>2])/255.f;
            return 1.f;
        };
        if(stages==3) data.factors[0]=alpha(tevKind==8 ? 1 : 0);
        if(stages>=3) data.factors[1]=alpha(2);
        if(stages<=3) data.factors[2]=float(st.alpha_compare&255);
        auto& saved=s.directCache[stages-2];
        if(saved.valid && std::memcmp(&saved.data,&data,sizeof data)==0) {
            stAddr=saved.addr;
            ++directHits_;
        } else {
            auto* bytes=alloc_ubo(sizeof data,stAddr);
            std::memcpy(bytes,&data,sizeof data);
            saved.data=data;
            saved.valid=true;
            saved.addr=stAddr;
        }
    } else if (texRepeat && s.hasStateKey && s.stateSerial == st.serial) {
        stAddr = s.stateAddr;
    } else {
        const StateKey& key = tr.key;
        const uint32_t keyWords = tr.keyWords;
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
        // Only a map draw has inputs fixed by the serial (see texRun_).
        s.stateSerial = map ? texRun_.serial : 0;
    }
    if (!s.hasVpBind || s.boundVp != vpAddr) {
        dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, vpAddr, map ? sizeof(MapUbo) : sizeof(VertUbo));
        s.hasVpBind = true;
        s.boundVp = vpAddr;
    }
    if (!s.hasStBind || s.boundSt != stAddr) {
        dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 0, stAddr, direct ? sizeof(DirectBlock) : sizeof(FeporStateBlock));
        s.hasStBind = true;
        s.boundSt = stAddr;
    }

    if (fogged) {
        FogUbo f;
        std::memcpy(&f, v.fogA, sizeof f);
        if (!s.hasFog || std::memcmp(&s.fog, &f, sizeof f) != 0) {
            std::memcpy(alloc_ubo(sizeof f, s.fogAddr), &f, sizeof f);
            s.fog = f;
            s.hasFog = true;
            s.hasFogBind = false;
        }
        if (!s.hasFogBind) {
            dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 1, s.fogAddr, sizeof(FogUbo));
            s.hasFogBind = true;
        }
    }

    // GX five-generator packets never use the indexed matrix palette.
    // Only the exact direct fragment programs omit secondary colour.
    const bool rigid=direct && map && map->u.nm[1][3]==5.f && map->u.nm[2][3]>0.f &&
        map->u.flags[3]<=2.f;  // light falloff is only in map.vert
    // coord() emits Q=1 for identity rows or non-projective generators.
    // Unknown/missing generators stay on the normal divide path.
    bool affine=direct && tevKind!=8 && map && map->u.nm[1][3]>=float(stages);
    if(affine){
        for(unsigned j=0;j<stages;++j){
            const auto& info=map->u.info[j];
            if(info[1]==0.f && info[3]!=0.f){affine=false;break;}
        }
    }
    rigidCount_+=rigid;
    affineCount_+=affine;
    const uint16_t shaderKey=uint16_t(shaderKind | (map?16:0) | (direct?32:0) |
                                      (rigid?64:0) | (affine?128:0) | (fogged<<8));
    // V19: the generic paths (fepor_fast / fepor1 / fepor) run a shader built
    // for this exact TEV configuration when the build has one.
    DkShader const* specFs = nullptr;
    if (specOn_ && !direct && !fogCurve && (shaderKind <= 2 || shaderKind == 8)) specFs = spec_shader(ev);
    if (!s.hasShaders || s.shaderKind != shaderKey || s.specFs != specFs) {
        const bool oneStage = shaderKind == 1 || shaderKind == 2;
        const unsigned g = fogged;
        DkShader const* fs = specFs ? specFs : affine ? &affineFs_[g][stages-2]
            : direct ? (tevKind == 8 ? &direct3b_[g] : &directFs_[g][stages-2])
            : shaderKind == 2 ? &fsFeporFast_[g] : shaderKind == 3 ? &fsShadow_[g]
            : shaderKind == 4 ? &fsTev5_[g] : shaderKind == 5 ? &fsTev4_[g]
            : shaderKind == 6 ? &fsTev3_[g] : shaderKind == 7 ? &fsTev2_[g]
            : shaderKind == 1 ? &fsFepor1_[g] : &fsFepor_[g];
        DkShader const* shaders[2] = {rigid ? &rigid5_[g] : map ? &vsMap_[g] : oneStage && !g ? &vsFepor1_ : &vsFepor_[g], fs};
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, shaders, 2);
        s.hasShaders = true;
        s.shaderKind = shaderKey;
        s.specFs = specFs;
    }
    // Preserve all eight bindings, including white fallback slots.
    // Invalidated command buffers always receive the full table.
    unsigned firstSlot=0,endSlot=8;
    if(s.hasTex){
        while(firstSlot<endSlot && s.texHandles[firstSlot]==handles[firstSlot])++firstSlot;
        while(firstSlot<endSlot && s.texHandles[endSlot-1]==handles[endSlot-1])--endSlot;
    }
    if(firstSlot<endSlot){
        dkCmdBufBindTextures(cb,DkStage_Fragment,firstSlot,handles+firstSlot,endSlot-firstSlot);
        std::memcpy(s.texHandles+firstSlot,handles+firstSlot,(endSlot-firstSlot)*sizeof(handles[0]));
        s.hasTex=true;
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

    // V37: subtract (bit 11) is destination minus source on the hardware: it wins
    // over the enable bit and ignores the factors. With them the menus lost their
    // moving light, whose source alpha is 0.
    uint32_t bm = st.blend_mode;
    if (bm & 0x800u) bm = (bm & ~0x7e0u) | 0x121u;
    if (s.keyBm != bm) {
        DkColorState cs{};
        dkColorStateDefaults(&cs);
        cs.blendEnableMask = bm & 1u;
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

    // All packed GPU draws share one layout. An untextured CPU draw
    // also has stride 24, but needs different attribute types.
    // V34: a fogged one-stage draw runs fepor.vert, where the coordinate set
    // the stage samples takes the place of the first one.
    const uint32_t firstUv = !map && fogged && (shaderKind == 1 || shaderKind == 2) && uvPick < nuv ? uvPick : 0;
    const uint32_t layoutKey = map ? 0x100u : nuv | firstUv << 4;
    if (!s.hasAttr || s.attrNuv != layoutKey || s.attrStride != stride) {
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
                set_attrib(attr[3 + k], 24u + 12u * (k == 0 ? firstUv : (uint32_t)k), DkVtxAttribSize_3x32, DkVtxAttribType_Float);
            } else {
                attr[3 + k] = {};
                attr[3 + k].isFixed = 1;
                attr[3 + k].offset = 0;
                attr[3 + k].size = DkVtxAttribSize_3x32;
                attr[3 + k].type = DkVtxAttribType_Float;
            }
        }
        if (map) {
            for (int i=0;i<6;i++) set_attrib(attr[i],4*i,DkVtxAttribSize_4x8,
                i==3 ? DkVtxAttribType_Unorm : DkVtxAttribType_Uint);
            for (int i=6;i<11;i++) { attr[i].isFixed=1; attr[i].offset=0; }
        }
        DkVtxBufferState vbs{stride, 0};
        dkCmdBufBindVtxAttribState(cb, attr, 11);
        dkCmdBufBindVtxBufferState(cb, &vbs, 1);
        s.hasAttr = true;
        s.attrNuv = layoutKey;
        s.attrStride = stride;
    }
    dkCmdBufBindVtxBuffer(cb, 0, vgpu, (uint32_t)vbytes);
    if(useIndex){
        dkCmdBufBindIdxBuffer(cb,DkIdxFormat_Uint16,vgpu+vbytes);
        dkCmdBufDrawIndexed(cb,prim,uint32_t(out_n),1,0,0,0);
    }else dkCmdBufDraw(cb, prim, (uint32_t)out_n, 1, 0, 0);
    if (++chunkDraws_ >= kChunkDraws) submit_chunk();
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
    const auto grid = nativeGrid(resIndex_);
    const int wx = (int)ev.x;
    const int cx0 = std::clamp(grid.x(wx), 0, (int)efbW_ - 1);
    const int cy0 = std::clamp(grid.y((int)ev.y), 0, (int)efbH_ - 1);
    const int cx1 = std::clamp(grid.x((wx + (int)ev.w)), 0, (int)efbW_);
    const int cy1 = std::clamp(grid.y((int)(ev.y + ev.h)), 0, (int)efbH_);
    copyW_[slotc] = (uint32_t)std::max(1, cx1 - cx0);
    copyH_[slotc] = (uint32_t)std::max(1, cy1 - cy0);
    copyGuestX_[slotc] = float(wx);
    copyGuestW_[slotc] = float(ev.w);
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

static unsigned omittedSwaps = 0;  // render thread only

// V28/V32: display queue level.
// V28 skipped a swap after three long waits to empty a full queue. That also
// removed the image in reserve, so the next slightly late frame missed its
// refresh, filled the queue again and cost another skip. Now the game clock is
// steered to keep a short wait (display_next_vi), and a swap is only skipped when
// the queue stays full for most of a second in spite of that.
struct SwapDrain {
    static constexpr uint64_t kMs = 19200;           // system ticks
    static constexpr uint64_t kFull = kMs * 3;       // CPU wait that means "too full"
    static constexpr uint64_t kStuck = kMs * 6;
    static constexpr uint64_t kThinNs = 2000000;     // GPU wait below this: no reserve
    static constexpr unsigned kStuckFrames = 60;
    unsigned full = 0, thin = 0, stuck = 0;          // consecutive frames
    // cpu: ticks in acquire; gpuNs: how long the GPU waited for the image (a
    // frame or two ago), which is where a small reserve shows up.
    int waited(uint64_t cpu, uint64_t gpuNs) {
        full = cpu >= kFull ? full + 1 : 0;
        thin = cpu < kMs && gpuNs < kThinNs ? thin + 1 : 0;
        stuck = cpu >= kStuck ? stuck + 1 : 0;
        return full >= 3 ? 1 : thin >= 3 ? -1 : 0;   // one frame is only jitter
    }
    bool skip() {
        if (stuck < kStuckFrames) return false;
        stuck = 0;
        return true;
    }
};
static SwapDrain swapDrain;
static unsigned drainedSwaps = 0;

bool Renderer::on_present(const Event& ev) {
    const bool movieMatte=nativeMovie_;
    // The stats page shares the dialogue rails but also draws a
    // two-stage outline. Use this frame's pass even on a skipped swap.
    const bool statsLayer=unitEdge_ && !widePacked_ && !wideMulti_ && panelEdges_==15;
    const bool dialogMatte=!movieMatte && !unitEdge_ && !widePacked_ && !wideMulti_ && panelEdges_==15;
    static unsigned reports=0;
    if (statsLayer && (!unitLast_ || reports<4)) {
        fepor::rt::log_printf("unit layout: full width, %u face tiles\n",faceMatches_);
        ++reports;
    }
    unitLast_=statsLayer;
    faceMatches_=0;
    unitEdge_=false;
    nativeMovie_=false;
    panelEdges_=0;
    static unsigned previousMatte=0;
    const unsigned matte=movieMatte?(menu_state().movie.load(std::memory_order_relaxed)?0u:1u):dialogMatte?2u:0u;
    if (matte!=previousMatte) {
        fepor::rt::log_printf("layout: %s\n", movieMatte?"THP clean edges":dialogMatte?"dialogue centered":"full width");
        previousMatte=matte;
    }
    // Frame-local evidence, independent of FPS or how long a scene lasts.
    const bool nextBattle = battleHud_;
    static unsigned wideReports=0;
    if (nextBattle!=wideBattle_ || (wideBattle_ && wideReports<4 && (wideLeft_ || wideRight_))) {
        fepor::rt::log_printf("wide HUD: battle %u -> %u packed %u multi %u left %u right %u atlas %u\n",
            unsigned(wideBattle_),unsigned(nextBattle),widePacked_,wideMulti_,wideLeft_,wideRight_,wideCells_);
        if (wideBattle_ && (wideLeft_ || wideRight_)) ++wideReports;
    }
    wideBattle_=nextBattle;
    battleHud_=false;
    if ((sideN_!=0)!=sideWas_) {
        sideWas_=sideN_!=0;
        fepor::rt::log_printf("map windows: %s\n", sideWas_?"at the sides":"off");
    }
    sideN_=0;
    widePacked_=wideMulti_=wideLeft_=wideRight_=wideCells_=0;
    widePanelCur_ ^= 1u;
    widePanelN_[widePanelCur_] = 0;
    {
        static bool talkWas=false;
        const bool talkNow=talkLeft_||talkRight_;
        if (talkNow!=talkWas)
            fepor::rt::log_printf("talk boxes: %s (moved %llu cells, grown %llu tiles)\n",
                talkNow?"anchored to sides":"off", (unsigned long long)talkShifted_, (unsigned long long)talkGrown_);
        talkWas=talkNow;
        talkLeft_=talkRight_=false; talkLeftR_=talkRightL_=0;
    }
    const bool drain = !ev.omit_swap && !movieMatte && !menu_state().open.load() &&
                       swapDrain.skip();
    if (drain) ++drainedSwaps;
    if (ev.omit_swap || drain) {
        // Submit the original EFB work, including copies and the slot fence.
        // Only bypass the fullscreen blit and swapchain wait for stale frames.
        flush_list();
        dkQueueFlush(queue);
        if (!drain) ++omittedSwaps;
        gameFrameOpen_ = false;
        return true;
    }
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
    const auto grid = nativeGrid(resIndex_);
    // Use an integer source crop and an equally sized centred viewport.
    // There is no rescale at 720p. Clear the uncovered pixels to solid black.
    const bool mask = matte && gx==0 && gy==0 && gw==608 && gh==448;
    const uint32_t sx=mask ? grid.x(76) : grid.x(gx), sy=grid.y(gy);
    const uint32_t sw=mask ? grid.x(532)-sx : grid.x(gx+gw)-sx;
    const uint32_t sh=grid.y(gy+gh)-sy;
    const float aspect = 16.0f/9.0f;
    const float baseWidth = std::min(float(width_),float(height_)*aspect);
    const float dw = mask ? std::round(baseWidth*float(sw)/float(grid.w)) : baseWidth;
    const float dh = std::min(float(height_), float(width_)/aspect);
    const float dx = (float(width_)-dw)*0.5f, dy=(float(height_)-dh)*0.5f;
    const bool coversScreen = dw == float(width_) && dh == float(height_);

    // V15: dkQueueAcquireImage queues a GPU wait for the display to release an
    // image. Submit the frame's EFB work first so only the present pass waits
    // for it; before, the whole frame's rendering waited (snapping to vsync).
    submit_chunk();
    g_render_phase.store(2, std::memory_order_relaxed);
    const uint64_t v0 = armGetSystemTick();
    const int islot = dkQueueAcquireImage(queue, swapchain_);
    const uint64_t acquireTicks = armGetSystemTick() - v0;
    vsyncNs_ += acquireTicks;
    fepor::rt::display_level(swapDrain.waited(acquireTicks, gpuDisplayWaitNs_), fepor::rt::now_ns());
    g_render_phase.store(0, std::memory_order_relaxed);
    if (islot < 0 || islot >= (int)kSwapImages) {
        fepor::rt::log_printf("render: dkQueueAcquireImage failed (%d)\n", islot);
        return false;
    }
    // V7: end of the EFB work for this frame (before the present pass).
    if (tsMem_) {
        // V12: work counters removed (diagnostic only)
        dkCmdBufReportCounter(cb, DkCounter_Timestamp, ts_addr(s, 1));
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
    if (!coversScreen) dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);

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

    if (overlayVisible_ && !overlayPixels_.empty()) {
        const uint32_t iw = overlaySize_.w, ih = overlaySize_.h;
        const size_t obytes = size_t(iw) * ih * 4;
        if (overlayDirty_) {
            const uint32_t st = (s.stagingUsed + 63u) & ~63u;
            if (st + obytes <= kStagingSize) {
                std::memcpy(s.cpu + kStagingOff + st, overlayPixels_.data(), obytes);
                s.stagingUsed = (uint32_t)(st + obytes);
                DkCopyBuf src{s.gpu + kStagingOff + st, 0, 0};
                DkImageRect rect{0, 0, 0, iw, ih, 1};
                dkCmdBufCopyBufferToImage(cb, &src, &overlayView_, &rect, 0);
                overlayDirty_ = false;
            }
        }
        // One image pixel is one screen pixel.
        const uint32_t ox = smallOverlay_ ? height_/60 : (width_-iw)/2;
        const uint32_t oy = smallOverlay_ ? height_/60 : (height_-ih)/2;
        dkCmdBufBarrier(cb, DkBarrier_Fragments, DkInvalidateFlags_Image);
        DkViewport ovp{float(ox),float(oy),float(iw),float(ih),0.f,1.f};
        DkScissor osc{ox,oy,iw,ih};
        dkCmdBufSetViewports(cb, 0, &ovp, 1);
        dkCmdBufSetScissors(cb, 0, &osc, 1);
        DkShader const* oshaders[2] = {&vsQuad_, &fsOverlay_};
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, oshaders, 2);
        DkGpuAddr oubo;
        uint8_t* op = alloc_ubo(sizeof(OverlayUbo), oubo);
        OverlayUbo ou{{float(ox),float(oy),0,0}};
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
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
    if (tsMem_) dkCmdBufReportCounter(cb, DkCounter_Timestamp, ts_addr(s, 2));
    s.tsPresent = tsMem_ != nullptr;
    gameFrameOpen_ = false;
    dkCmdBufSignalFence(cb, &s.fence, false);
    flush_data(s);
    DkCmdList list = dkCmdBufFinishList(cb);
    dkQueueSubmitCommands(queue, list);
    g_render_phase.store(3, std::memory_order_relaxed);
    dkQueuePresentImage(queue, swapchain_, islot);
    g_render_phase.store(0, std::memory_order_relaxed);
    saltynx_present(grid.x(gx+gw)-grid.x(gx), sh);  // optional SaltyNX FPS/resolution block (no-op without it)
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
    if (omittedSwaps) {
        fepor::rt::log_printf("latency: bypassed %u stale swaps with 2+ newer frames ready\n", omittedSwaps);
        omittedSwaps = 0;
    }
    if (drainedSwaps) {
        fepor::rt::log_printf("latency: skipped %u swaps to empty the display queue\n", drainedSwaps);
        drainedSwaps = 0;
    }
    const double secs = (double)ns / 1e9;
    if (!force && secs > 0) {
        auto& ms = menu_state();
        const unsigned fps = unsigned(double(presents_) / secs + 0.5);
        if (ms.fps.exchange(fps, std::memory_order_relaxed) != fps &&
            (ms.open.load() || ms.counter.load()))
            ms.revision.fetch_add(1, std::memory_order_relaxed);
    }
    fepor::rt::log_printf(
        "render: %.1f fps, %llu draws, %llu copies, %u textures (+%llu new, %llu hits), %u image descs, "
        "%llu tex resets, %llu copy clobbers, %llu skipped, %llu multi-stage draws, queue %zu, "
        "paths %llu/%llu/%llu/%llu, tev %llu, copy fp miss %llu, spec %llu/%llu\n",
        secs > 0 ? (double)presents_ / secs : 0.0, (unsigned long long)draws_, (unsigned long long)copies_,
        (unsigned)texImages_, (unsigned long long)windowTex_, (unsigned long long)texHits_,
        (unsigned)(nextDesc_ - kDescTexBase), (unsigned long long)texResets_, (unsigned long long)copyClobbers_,
        (unsigned long long)skipped_, (unsigned long long)movieDraws_,
        queue_ ? queue_->pending() : (size_t)0,
        (unsigned long long)fastDraws_, (unsigned long long)oneDraws_,
        (unsigned long long)shadowDraws_, (unsigned long long)genDraws_, (unsigned long long)tevDraws_,
        (unsigned long long)fepor::rt::frame_queue_copy_fp_misses_and_reset(),
        (unsigned long long)specDraws_, (unsigned long long)specMisses_);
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
        const uint64_t flush_wait = fepor::rt::g_guest_perf.flush_wait_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t switches = fepor::rt::sched_switches();
        const uint64_t switch_delta = switches - statSwitches_;
        statSwitches_ = switches;
        fepor::rt::log_printf("render: guest timing: gx feed %llu ms, guest waits for gx %llu ms, guest switches %llu\n",
                              (unsigned long long)(gx / 1000000ull), (unsigned long long)(flush_wait / 1000000ull),
                              (unsigned long long)switch_delta);
        // Link registers identify guest return sites, not exact instruction
        // addresses. Sort and report off the guest thread.
        static uint32_t sites[fepor::rt::GuestPerf::capacity];
        const uint32_t samples = fepor::rt::g_guest_perf.drain(sites);
        if (samples) {
            std::sort(sites, sites+samples);
            struct Site { uint32_t addr, hits; };
            Site top[10]{};
            for (uint32_t i=0, j; i<samples; i=j) {
                j=i+1;
                while (j<samples && sites[j]==sites[i]) ++j;
                Site item{sites[i],j-i};
                for (auto& best : top)
                    if (item.hits > best.hits) std::swap(item,best);
            }
            char line[400];
            int at = std::snprintf(line, sizeof line, "guest lr: %u samples", samples);
            for (const auto& t : top)
                if (t.hits) at += std::snprintf(line + at, sizeof line - (size_t)at, " %08x/%u", t.addr, t.hits);
            fepor::rt::log_printf("%s\n", line);
        }
        const uint64_t frames = presents_;
        const double inv = frames ? 1.0 / (double)frames : 0.0;
        fepor::rt::log_printf(
            "render: per frame (avg of %llu): queue wait %.2f ms, present %.2f ms (vsync %.2f ms), "
            "texture upload %.2f ms (%.0f KB), fence wait %.2f ms\n",
            (unsigned long long)frames,
            (double)qwait_ns * inv / 1e6, (double)present_ns * inv / 1e6, (double)vsync_ns * inv / 1e6,
            (double)texUploadNs_ * inv / 1e6, (double)texUploadBytes_ * inv / 1024.0,
            (double)fence_ns * inv / 1e6);
        busyNs_ = 0;
        presentNs_ = 0;
        fenceNs_ = 0;
        vsyncNs_ = 0;
        texUploadNs_ = 0;
        texUploadBytes_ = 0;
    }
    statTick_ = now;
    draws_ = copies_ = presents_ = 0;
    fepor::rt::log_printf("map gpu: %u draws, %u reused\n",mapDraws_,mapHits_);
    if(meshInput_) fepor::rt::log_printf("geometry-v3: %llu input, %llu hidden (%llu draws), %llu repeats (%llu indexed draws)\n",
        (unsigned long long)meshInput_,(unsigned long long)meshHidden_,(unsigned long long)meshRejected_,
        (unsigned long long)meshRepeat_,(unsigned long long)meshIndexed_);
    if(meshInput_) fepor::rt::log_printf("gpu-v4: rigid %llu, affine %llu, direct %llu\n",
        (unsigned long long)rigidCount_,(unsigned long long)affineCount_,(unsigned long long)directDraws_);
    if(longestWait_) fepor::rt::log_printf("dialogue-v5: safe peak fence %.2f ms\n",
        double(armTicksToNs(longestWait_))/1e6);
    if(gpuFrames_ || gpuSplit_) {
        const double inv = gpuFrames_ ? 1.0 / double(gpuFrames_) : 0.0;
        fepor::rt::log_printf("gpu-v7: %u frames, busy avg %.2f ms (present pass %.2f ms), peak %.2f ms, %u split; "
            "gpu-v23 work avg %.2f ms, peak %.2f ms\n",
            gpuFrames_, double(gpuBusyNs_) * inv / 1e6, double(gpuPresentNs_) * inv / 1e6,
            double(gpuPeakNs_) / 1e6, gpuSplit_, double(gpuWorkNs_) * inv / 1e6, double(gpuWorkPeakNs_) / 1e6);
    }
    gpuBusyNs_=gpuPresentNs_=gpuPeakNs_=0;
    gpuWorkNs_=gpuWorkPeakNs_=0;
    if(wideKeptRun_ || wideKeptPanel_)
        fepor::rt::log_printf("wide-v7: kept %llu cells in panels, %llu in centred runs\n",
            (unsigned long long)wideKeptPanel_, (unsigned long long)wideKeptRun_);
    wideKeptRun_=wideKeptPanel_=0;
    gpuFrames_=gpuSplit_=0;
    longestWait_=0;
    rigidCount_=affineCount_=0;
    meshInput_=meshRepeat_=meshHidden_=meshIndexed_=meshRejected_=0;
    mapDraws_=mapHits_=0;
    if(mipTex_ || mipDraws_)
        fepor::rt::log_printf("mip-v9: %llu new mipmapped textures, %llu draws sampled with mips\n",
            (unsigned long long)mipTex_,(unsigned long long)mipDraws_);
    mipTex_ = mipDraws_ = 0;
    windowTex_ = 0;
    texHits_ = 0;
    movieDraws_ = 0;
    if(photoDraws_ || directDraws_)
        fepor::rt::log_printf("map-fast: area photos %llu, direct TEV %llu of %llu\n",
            (unsigned long long)photoDraws_,(unsigned long long)directDraws_,(unsigned long long)tevDraws_);
    fepor::rt::log_printf("scene-v2: state reuse %llu/%llu, counter %d\n",
        (unsigned long long)directHits_,(unsigned long long)directDraws_,
        menu_state().counter.load());
    directHits_=0;
    photoDraws_=directDraws_=0;
    fastDraws_ = oneDraws_ = shadowDraws_ = genDraws_ = tevDraws_ = 0;
    specDraws_ = specMisses_ = 0;
}


}  // namespace

bool run_renderer(std::shared_ptr<FrameQueue> queue, void (*on_ready)(), void (*on_tick)()) {
    fepor::rt::pin_thread("renderer", 2, -1);
    fepor::rt::log_printf("render: creating renderer\n");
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
    int appliedRes = renderer.current_resolution();
    fepor::rt::log_printf("render: settings: internal resolution %s\n", resolution_label(appliedRes));
    if (on_ready) on_ready();  // start the guest threads only after the renderer is up
    std::vector<Event> batch;
    batch.reserve(512);
    bool ok = true;
    while (appletMainLoop() && !queue->stopped() && !menu_state().quit.load(std::memory_order_relaxed)) {
        bool any = false;
        for (int iter = 0; ok && iter < 4; iter++) {
            queue->take(batch);
            if (batch.empty()) break;
            any = true;
            const uint64_t t0 = armGetSystemTick();
            unsigned handled = 0;
            for (const Event& ev : batch) {
                g_render_last_kind.store((int)ev.kind, std::memory_order_relaxed);
                const uint64_t te = ev.kind == EventKind::Present && !ev.omit_swap ? armGetSystemTick() : 0;
                if (!renderer.handle(ev)) {
                    ok = false;
                    break;
                }
                ++handled;
                if (ev.kind == EventKind::Present && !ev.omit_swap) {
                    g_render_presents.fetch_add(1, std::memory_order_relaxed);
                    renderer.note_present(armGetSystemTick() - te);
                    // Only change targets after submitting a complete frame.
                    const int target=renderer.display_target();
                    if(target!=appliedRes){
                        if(!renderer.set_resolution(target) || !renderer.resize()){
                            ok=false;
                            break;
                        }
                        appliedRes=target;
                    }
                }
            }
            g_render_events.fetch_add(handled, std::memory_order_relaxed);
            renderer.note_busy(armGetSystemTick() - t0);
            queue->recycle(batch);  // returns the vertex buffers to the guest side
        }
        if (!ok) break;
        renderer.update_menu();
        if (on_tick) on_tick();
        if (!any) queue->wait(1);
        renderer.poll_stats(false);
    }
    if (menu_state().save.exchange(false)) menu_save();
    input.stop();
    queue->stop();
    renderer.poll_stats(true);
    renderer.destroy();
    saltynx_stop();
    return ok;
}

}  // namespace fepor_nx
