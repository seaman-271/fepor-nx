// SPDX-License-Identifier: GPL-2.0-or-later
// Loading the shaders and choosing one for a draw.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "draw_call.h"
#include "renderer.h"
#include "shaders_embedded.h"

namespace fepor_nx {

using fepor::rt::log_printf;

namespace {

struct DkshHeader {
    uint32_t magic, header_sz, control_sz, code_sz, programs_off, num_programs;
};
constexpr uint32_t kDkshMagic = 0x48534B44u;  // "DKSH"

uint32_t pack4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) | ((uint32_t)d << 24);
}

}  // namespace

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

bool Renderer::load_shader(const char* name, const unsigned char* data, uint32_t size, DkShader& out) {
    if (load_shader_bytes(data, size, out)) return true;
    log_printf("render: invalid embedded shader %s\n", name);
    return false;
}

// Arrays from shaders_embedded.h. LOAD_BOTH also loads the variant with fog, into out[1].
#define LOAD(symbol, out) load_shader(#symbol, kDksh_##symbol, kDksh_##symbol##_size, out)
#define LOAD_BOTH(symbol, plain, fogged) (LOAD(symbol, plain) && LOAD(symbol##_fog, fogged))
#define LOAD_KIND(symbol, kind) LOAD_BOTH(symbol, fsByKind_[0][kind], fsByKind_[1][kind])

bool Renderer::load_map_shaders() {
    if (FILE* disable = std::fopen("sdmc:/switch/fepor-nx/cpu-map.flag", "rb")) {
        std::fclose(disable);
        return false;
    }
    return LOAD_BOTH(map_vert, vsMap_[0], vsMap_[1]);
}

bool Renderer::load_shaders() {
    const bool loaded =
        LOAD_BOTH(fepor_vert, vsFepor_[0], vsFepor_[1]) && LOAD(fepor1_vert, vsOneStage_) && LOAD(quad_vert, vsQuad_) &&
        LOAD_KIND(fepor_frag, kGeneric) && LOAD_KIND(fepor1_frag, kOneStage) && LOAD_KIND(fepor_fast_frag, kFast) &&
        LOAD_KIND(fepor_shadow_frag, kShadow) && LOAD_BOTH(rigid5, vsMapRigid_[0], vsMapRigid_[1]) &&
        LOAD_BOTH(affine2, fsAffine_[0][0], fsAffine_[1][0]) && LOAD_BOTH(affine3, fsAffine_[0][1], fsAffine_[1][1]) &&
        LOAD_BOTH(affine4, fsAffine_[0][2], fsAffine_[1][2]) && LOAD_BOTH(affine5, fsAffine_[0][3], fsAffine_[1][3]) &&
        LOAD_BOTH(direct_2, fsDirect_[0][0], fsDirect_[1][0]) &&
        LOAD_BOTH(direct_3, fsDirect_[0][1], fsDirect_[1][1]) &&
        LOAD_BOTH(direct_4, fsDirect_[0][2], fsDirect_[1][2]) &&
        LOAD_BOTH(direct_5, fsDirect_[0][3], fsDirect_[1][3]) && LOAD_BOTH(direct_3b, fsDirect3b_[0], fsDirect3b_[1]) &&
        LOAD_KIND(fepor_tev5_frag, kTev5) && LOAD_KIND(fepor_tev4_frag, kTev4) && LOAD_KIND(fepor_tev3_frag, kTev3) &&
        LOAD_KIND(fepor_tev2_frag, kTev2) && LOAD(efb_copy_frag, fsCopy_) && LOAD(present_frag, fsPresent_) &&
        LOAD(overlay_frag, fsOverlay_) && LOAD(smaa_edges_frag, fsSmaaEdges_) &&
        LOAD(smaa_weights_frag, fsSmaaWeights_) && LOAD(smaa_blend_frag, fsSmaaBlend_) && LOAD(crt_frag, fsCrt_);
    // Without a direct shader this formula takes the generic path.
    for (auto& kinds : fsByKind_) kinds[kTev3b] = kinds[kGeneric];
    return loaded;
}

#undef LOAD_KIND
#undef LOAD_BOTH
#undef LOAD

void Renderer::load_spec_shaders() {
    if (!specOn_) {
        log_printf("spec-v19: off (settings.ini spec=0), generic TEV shaders\n");
        return;
    }
    for (auto& set : specShaders_) set.resize(kSpecShaderCount);
    uint32_t loaded = 0;
    for (uint32_t i = 0; i < kSpecShaderCount; i++) {
        const SpecShader& shader = kSpecShaders[i];
        if (load_shader_bytes(shader.data[0], shader.size[0], specShaders_[0][i]) &&
            load_shader_bytes(shader.data[1], shader.size[1], specShaders_[1][i])) {
            specIndex_.emplace(shader.hash, i);
            loaded++;
        }
    }
    log_printf("spec-v19: %u of %u specialised TEV shaders loaded (code %u KB)\n", loaded, (unsigned)kSpecShaderCount,
               (unsigned)(codeUsed_ >> 10));
}

static uint32_t tev_kind(const GxRenderState& st, uint32_t stages) {
    using namespace fepor_spec;
    if (stages < 2 || !swap0_identity(st)) return kGeneric;
    if (stages == 5 && is_tev5(st)) return kTev5;
    if (stages == 4 && is_tev4(st)) return kTev4;
    if (stages == 3 && is_tev3(st)) return kTev3;
    if (stages == 3 && is_tev3b(st)) return kTev3b;
    if (stages == 2 && is_tev2(st)) return kTev2;
    return kGeneric;
}

// Consecutive draws often share one state, so this is worked out once per state serial.
const DrawTraits& Renderer::traits(const GxRenderState& st) {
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
    const bool oneStage = t.stages == 1;
    t.fastMode = oneStage ? fepor_spec::fast_mode_for(st) : 0;
    t.shadow = t.stages == 2 && fepor_spec::is_shadow_2stage(st);
    t.tevKind = t.shadow ? kGeneric : tev_kind(st, t.stages);
    t.shaderKind = t.fastMode ? kFast : oneStage ? kOneStage : t.shadow ? kShadow : t.tevKind;

    uint32_t* w = t.key.w;
    *w++ = t.stages;
    *w++ = t.fastMode;
    *w++ = st.alpha_compare;
    for (const auto& reg : st.tev_regs)
        for (int32_t component : reg) *w++ = (uint32_t)component;
    for (const auto& konst : st.konst) *w++ = pack4(konst[0], konst[1], konst[2], konst[3]);
    for (const auto& swap : st.swaps) *w++ = pack4(swap[0], swap[1], swap[2], swap[3]);
    for (uint32_t n = 0; n < t.stages; n++) {
        const GxTevStage& stage = st.tev[n];
        *w++ = stage.color_env;
        *w++ = stage.alpha_env;
        *w++ = pack4(stage.texmap, stage.texcoord, stage.tex_enable, stage.chan);
        *w++ = pack4(stage.konst_color, stage.konst_alpha, 0, 0);
    }
    t.keyWords = (uint32_t)(w - t.key.w);
    return t;
}

// The shader built for this exact TEV configuration, or null. The key depends
// on the state and on which maps sample an EFB copy.
DkShader const* Renderer::spec_shader(const Event& ev) {
    uint32_t efbMaps = 0;
    for (int m = 0; m < 8; m++) efbMaps |= (ev.efb_tex[m] >= 0 ? 1u : 0u) << m;
    if (traits_.specEfb != efbMaps) {
        traits_.specEfb = efbMaps;
        const bool fog = ev.state->fog.on();
        fepor_spec::Key key;
        fepor_spec::make_key(*ev.state, ev.used_tex, ev.efb_tex, key);
        if (!lastSpecValid_ || fog != lastSpecFog_ || !key.same(lastSpecKey_)) {
            lastSpec_ = nullptr;
            const auto it = specIndex_.find(key.hash);
            if (it != specIndex_.end()) {
                const SpecShader& shader = kSpecShaders[it->second];
                if (shader.n == key.n && std::equal(key.w, key.w + key.n, shader.words))
                    lastSpec_ = &specShaders_[fog ? 1 : 0][it->second];
            }
            if (!lastSpec_ && specMissSeen_.size() < 64 && specMissSeen_.insert(key.hash).second) {
                // One line per new configuration, so the next build can include it.
                char text[600];
                int at = 0;
                for (uint32_t i = 0; i < key.n && at < (int)sizeof text - 12; i++)
                    at += std::snprintf(text + at, sizeof text - (size_t)at, i ? ".%x" : "%x", key.w[i]);
                log_printf("spec-miss-v19: %s\n", text);
            }
            lastSpecFog_ = fog;
            lastSpecKey_ = key;
            lastSpecValid_ = true;
        }
    }
    ++(lastSpec_ ? stats_.specDraws : stats_.specMisses);
    return lastSpec_;
}

// rigid5.vert: five texture coordinate sets, one matrix, no light falloff.
static bool uses_rigid_shader(const fepor::rt::MapUniform& u) {
    return u.nm[0][3] > 0.f && u.nm[1][3] == 5.f && u.nm[2][3] > 0.f && u.flags[3] <= 2.f;
}

// affine*.frag leave out the division by Q. It is 1 for identity rows and
// generators without projection; missing generators keep the division.
static bool uses_affine_shader(const fepor::rt::MapUniform& u, uint32_t stages) {
    if (!(u.nm[1][3] >= float(stages))) return false;
    for (uint32_t j = 0; j < stages; ++j)
        if (u.info[j][1] == 0.f && u.info[j][3] != 0.f) return false;
    return true;
}

void Renderer::bind_shaders(Slot& s, const DrawCall& d) {
    const uint32_t kind = d.traits.shaderKind, tevKind = d.traits.tevKind;
    const unsigned fog = d.fogged();
    const bool rigid = d.direct && d.map && uses_rigid_shader(d.setup->u);
    const bool affine = d.direct && tevKind != kTev3b && d.map && uses_affine_shader(d.setup->u, d.traits.stages);
    stats_.rigidDraws += rigid;
    stats_.affineDraws += affine;

    DkShader const* spec = nullptr;
    // The specialised shaders cannot draw pictures with an inset (see uiAreaUV in the shaders).
    bool inset = false;
    for (int m = 0; m < 8 && d.flat(); m++) inset |= (d.traits.usedMaps & (1u << m)) && d.texScale[m][3] < 0;
    const bool genericPath = !inset && (kind == kGeneric || d.one_stage_kind() || kind == kTev3b);
    if (specOn_ && !d.direct && !d.fog_curve() && genericPath) spec = spec_shader(d.ev);

    const uint16_t key =
        uint16_t(kind | (d.map ? 16 : 0) | (d.direct ? 32 : 0) | (rigid ? 64 : 0) | (affine ? 128 : 0) | (fog << 8));
    if (s.hasShaders && s.boundShaders == key && s.boundSpec == spec) return;

    DkShader const* fragment = &fsByKind_[fog][kind];
    if (spec) fragment = spec;
    else if (affine) fragment = &fsAffine_[fog][d.traits.stages - 2];
    else if (d.direct && tevKind == kTev3b) fragment = &fsDirect3b_[fog];
    else if (d.direct) fragment = &fsDirect_[fog][d.traits.stages - 2];

    DkShader const* vertex = &vsFepor_[fog];
    if (rigid) vertex = &vsMapRigid_[fog];
    else if (d.map) vertex = &vsMap_[fog];
    else if (d.one_stage_kind() && !fog) vertex = &vsOneStage_;

    DkShader const* shaders[2] = {vertex, fragment};
    dkCmdBufBindShaders(s.cb, DkStageFlag_GraphicsMask, shaders, 2);
    s.hasShaders = true;
    s.boundShaders = key;
    s.boundSpec = spec;
}

}  // namespace fepor_nx
