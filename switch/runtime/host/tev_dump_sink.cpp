// SPDX-License-Identifier: GPL-2.0-or-later
// FEPOR_DUMP_TEV sink for tools/tev-check.sh: forwards to the inner sink (or
// counts XFB copies when there is none) and writes each new TEV -> GLSL shader
// variant once, for offline compilation with uam.
#include "tev_dump_sink.h"

#include <cstdio>
#include <set>
#include <utility>

#include "fepor/tev_glsl.h"

namespace fepor::rt {
namespace {

class TevDumpSink final : public GxSink {
public:
    TevDumpSink(std::string dir, std::unique_ptr<GxSink> inner) : dir_(std::move(dir)), inner_(std::move(inner)) {}

    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override {
        if (inner_) inner_->on_draw(d, ram, tluts);
        const GxRenderState& s = d.state;
        bool changed = false;
        const uint64_t key = tev_shader_key(s);
        if (frags_.insert(key).second) {
            char name[64];
            std::snprintf(name, sizeof name, "frag_%016llx.glsl", (unsigned long long)key);
            write(name, tev_glsl_frag(s));
            changed = true;
        }
        const int nuv = tev_tex_inputs(s);
        if (verts_.insert(nuv).second) {
            char name[32];
            std::snprintf(name, sizeof name, "vert_%d.glsl", nuv);
            write(name, tev_glsl_vert(nuv));
            changed = true;
        }
        if (changed) write_summary();
    }

    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override {
        if (inner_) {
            inner_->on_copy(c, ram, tluts);
        } else if (c.to_xfb) {
            g_stats.game_frames += 1;  // the frame clock of FEPOR_PAD_CLOCK=frames
        }
    }

    void on_finish() override {
        if (inner_) inner_->on_finish();
    }

    void on_token(uint16_t t) override {
        if (inner_) inner_->on_token(t);
    }

    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override {
        return inner_ ? inner_->peek_efb(x, y, depth, out) : false;
    }

private:
    void write(const char* name, const std::string& src) {
        const std::string path = dir_ + "/" + name;
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(src.data(), 1, src.size(), f);
            std::fclose(f);
        } else {
            std::fprintf(stderr, "tev: cannot write %s\n", path.c_str());
        }
    }

    void write_summary() {
        const std::string path = dir_ + "/summary.txt";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fprintf(f, "frag %zu\nvert %zu\n", frags_.size(), verts_.size());
            std::fclose(f);
        }
    }

    std::string dir_;
    std::unique_ptr<GxSink> inner_;
    std::set<uint64_t> frags_;
    std::set<int> verts_;
};

}  // namespace

std::unique_ptr<GxSink> make_tev_dump_sink(const std::string& dir, std::unique_ptr<GxSink> inner) {
    return std::make_unique<TevDumpSink>(dir, std::move(inner));
}

}  // namespace fepor::rt
