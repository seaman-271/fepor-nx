// SPDX-License-Identifier: GPL-2.0-or-later
// High-level emulation of the AX audio microcode (port of crates/runtime/src/ax.rs,
// which follows Dolphin's DSPHLE AX implementation, GPL-2.0-or-later).
// Renders 5 ms per command list on guest RAM and ARAM: voices, resampling,
// mixing, aux sends and output. Save states and trace dumps are not ported.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include "ax_internal.h"
#include "fepor/rt.h"

namespace fepor::rt {

// ---- guest memory (ax.rs Mem) -------------------------------------------------------------

uint16_t AxMem::r16(uint32_t addr) const {
    const uint32_t a = phys(addr);
    if (!ram || (size_t)a > ram_len || ram_len - a < 2) return 0;
    return (uint16_t)(((uint16_t)ram[a] << 8) | ram[a + 1]);
}

uint32_t AxMem::r32(uint32_t addr) const {
    const uint32_t a = phys(addr);
    if (!ram || (size_t)a > ram_len || ram_len - a < 4) return 0;
    return ((uint32_t)ram[a] << 24) | ((uint32_t)ram[a + 1] << 16) | ((uint32_t)ram[a + 2] << 8) | ram[a + 3];
}

void AxMem::w16(uint32_t addr, uint16_t v) {
    const uint32_t a = phys(addr);
    if (!ram || (size_t)a > ram_len || ram_len - a < 2) return;
    ram[a] = (uint8_t)(v >> 8);
    ram[a + 1] = (uint8_t)v;
}

void AxMem::w32(uint32_t addr, uint32_t v) {
    const uint32_t a = phys(addr);
    if (!ram || (size_t)a > ram_len || ram_len - a < 4) return;
    ram[a] = (uint8_t)(v >> 24);
    ram[a + 1] = (uint8_t)(v >> 16);
    ram[a + 2] = (uint8_t)(v >> 8);
    ram[a + 3] = (uint8_t)v;
}

uint8_t AxMem::aram_at(uint32_t addr) const {
    if (!aram || aram_len == 0) return 0;
    return aram[addr & (uint32_t)(aram_len - 1)];
}

namespace {

constexpr size_t FRAME = 5 * 32;
constexpr size_t PB_WORDS = 122;

constexpr uint32_t MAIL_CMDLIST = 0xBABE0000u;
constexpr uint32_t MAIL_CMDLIST_MASK = 0xFFFF0000u;
constexpr uint32_t TASK_MAIL_MASK = 0xFFFF0000u;
constexpr uint32_t TASK_MAIL_TO_DSP = 0xCDD10000u;
constexpr uint32_t MAIL_RESUME = 0xCDD10000u;
constexpr uint32_t MAIL_NEW_UCODE = 0xCDD10001u;
constexpr uint32_t MAIL_RESET = 0xCDD10002u;
constexpr uint32_t MAIL_CONTINUE = 0xCDD10003u;
constexpr uint32_t DSP_RESUME = 0xDCD10001u;
constexpr uint32_t DSP_YIELD = 0xDCD10002u;

// Buffer indices.
constexpr size_t MAIN_L = 0;
constexpr size_t MAIN_R = 1;
constexpr size_t MAIN_S = 2;
constexpr size_t AUXA_L = 3;
constexpr size_t AUXB_L = 6;

// Mixer control bits (AXMixControl).
constexpr uint32_t MIX_MAIN_L = 0x000001u;
constexpr uint32_t MIX_MAIN_L_RAMP = 0x000002u;
constexpr uint32_t MIX_MAIN_R = 0x000004u;
constexpr uint32_t MIX_MAIN_R_RAMP = 0x000008u;
constexpr uint32_t MIX_MAIN_S = 0x000010u;
constexpr uint32_t MIX_MAIN_S_RAMP = 0x000020u;
constexpr uint32_t MIX_AUXA_L = 0x000040u;
constexpr uint32_t MIX_AUXA_L_RAMP = 0x000080u;
constexpr uint32_t MIX_AUXA_R = 0x000100u;
constexpr uint32_t MIX_AUXA_R_RAMP = 0x000200u;
constexpr uint32_t MIX_AUXA_S = 0x000400u;
constexpr uint32_t MIX_AUXA_S_RAMP = 0x000800u;
constexpr uint32_t MIX_AUXB_L = 0x001000u;
constexpr uint32_t MIX_AUXB_L_RAMP = 0x002000u;
constexpr uint32_t MIX_AUXB_R = 0x004000u;
constexpr uint32_t MIX_AUXB_R_RAMP = 0x008000u;
constexpr uint32_t MIX_AUXB_S = 0x010000u;
constexpr uint32_t MIX_AUXB_S_RAMP = 0x020000u;

uint32_t hilo(uint16_t hi, uint16_t lo) {
    return ((uint32_t)hi << 16) | lo;
}

int16_t clamp16(int64_t v) {
    if (v < -0x8000) return -0x8000;
    if (v > 0x7FFF) return 0x7FFF;
    return (int16_t)v;
}

uint32_t abs_u32(int32_t v) {
    return v < 0 ? (0u - (uint32_t)v) : (uint32_t)v;
}

// ---- DSP accelerator: decodes voice samples from ARAM --------------------------------------

struct Accel {
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t cur = 0;
    uint16_t format = 0;
    int16_t gain = 0;
    int16_t yn1 = 0;
    int16_t yn2 = 0;
    uint16_t pred_scale = 0;
    bool reads_stopped = false;

    uint16_t size() const { return format & 3; }
    uint16_t decode() const { return (format >> 2) & 3; }
    uint16_t gain_scale() const { return (format >> 4) & 3; }

    uint16_t current_sample(const AxMem& mem) const {
        switch (size()) {
            case 0: {
                const uint16_t v = mem.aram_at(cur >> 1);
                return (cur & 1) != 0 ? (uint16_t)(v & 0xF) : (uint16_t)(v >> 4);
            }
            case 1:
                return mem.aram_at(cur);
            case 2: {
                const uint32_t c = cur * 2u;
                return (uint16_t)(((uint16_t)mem.aram_at(c) << 8) | mem.aram_at(c + 1u));
            }
            default:
                return 0;
        }
    }

    int16_t read_sample(uint16_t* pb, const AxMem& mem) {
        if (reads_stopped) return 0;
        const int16_t raw = (int16_t)current_sample(mem);
        const uint32_t coef_idx = (pred_scale >> 4) & 7;
        const int32_t coef1 = (int32_t)(int16_t)pb[63 + coef_idx * 2];
        const int32_t coef2 = (int32_t)(int16_t)pb[63 + coef_idx * 2 + 1];
        int16_t val;
        uint32_t step;
        if (decode() == 0) {
            int32_t r = (int32_t)((uint16_t)raw & 0xF);
            const int32_t scale = 1 << (pred_scale & 0xF);
            if (r >= 8) r -= 16;
            const int32_t v32 = scale * r + ((0x400 + coef1 * (int32_t)yn1 + coef2 * (int32_t)yn2) >> 11);
            val = clamp16(v32);
            step = 2;
            yn2 = yn1;
            yn1 = val;
            cur = cur + 1u;
            if ((end & 0xF) == 0 && cur == end) {
                cur = start + 1u;
            } else if ((end & 0xF) == 1 && cur == end - 1u) {
                cur = start;
            } else if ((cur & 15u) == 0) {
                pred_scale = mem.aram_at((cur & ~15u) >> 1);
                cur += 2u;
                return finish(val, step + 2u, pb);
            }
        } else {
            int shift;
            switch (gain_scale()) {
                case 0: shift = 11; break;
                case 1: shift = 0; break;
                case 2: shift = 16; break;
                default: shift = 0; break;
            }
            const int32_t v32 = (((int32_t)gain * (int32_t)raw) >> shift) +
                                (((coef1 * (int32_t)yn1) >> shift) + ((coef2 * (int32_t)yn2) >> shift));
            val = (int16_t)(uint16_t)(uint32_t)v32;
            yn2 = yn1;
            yn1 = val;
            step = 2;
            if (decode() != 1) cur = cur + 1u;
        }
        return finish(val, step, pb);
    }

    int16_t finish(int16_t val, uint32_t step, uint16_t* pb) {
        if (cur == end + step - 1u) {
            cur = start;
            reads_stopped = true;
            end_exception(pb);
        }
        return val;
    }

    void end_exception(uint16_t* pb) {
        if (pb[55] != 0) {
            // Looping: continue from the loop point.
            pred_scale = pb[90] & 0x7F;
            if (pb[8] != 1) {
                yn1 = (int16_t)pb[91];
                yn2 = (int16_t)pb[92];
                reads_stopped = false;
            } else {
                // Streams refresh yn1/yn2 (which resumes reads) and count loops.
                reads_stopped = false;
                pb[97] = (uint16_t)(pb[97] + 1);
            }
        } else {
            pb[7] = 0;  // a one-shot voice reached its end
        }
    }
};

// ---- polyphase resampler table -------------------------------------------------------------

struct PolyTable {
    int16_t t[3][128][4];
};

const PolyTable& poly() {
    static const PolyTable table = [] {
        PolyTable out{};
        // (cutoff, window offset a in a + (1 - a) cos(pi x / 2), overall gain)
        const double sets[3][3] = {
            {0.510, 0.55, 0.9998},
            {0.785, 0.48, 1.0002},
            {1.005, 0.56, 0.9837},
        };
        const double pi = 3.14159265358979323846;
        for (int s = 0; s < 3; s++) {
            const double fc = sets[s][0], a = sets[s][1], gain = sets[s][2];
            for (int p = 0; p < 128; p++) {
                const double phase = (double)p / 128.0;
                double h[4];
                for (int k = 0; k < 4; k++) {
                    const double x = (double)k - 1.0 - phase;
                    const double sinc = (x == 0.0) ? 1.0 : std::sin(pi * fc * x) / (pi * fc * x);
                    const double window = (std::fabs(x) <= 2.0) ? (a + (1.0 - a) * std::cos(pi * x / 2.0)) : 0.0;
                    h[k] = fc * sinc * window;
                }
                const double sum = h[0] + h[1] + h[2] + h[3];
                for (int k = 0; k < 4; k++) {
                    out.t[s][p][k] = (int16_t)std::llround(h[k] / sum * gain * 32768.0);
                }
            }
        }
        return out;
    }();
    return table;
}

// Which filter set a voice's resampling ratio uses (the smallest cutoff that covers it); -1 above 1.0.
int poly_set(uint32_t ratio) {
    if (ratio <= 0x8000u) return 0;
    if (ratio <= 0xCCCCu) return 1;
    if (ratio <= 0x10000u) return 2;
    return -1;
}

template <typename F>
uint32_t resample(F&& input, int16_t* out, size_t count, int16_t last[4], uint32_t pos, uint32_t ratio,
                  uint16_t srctype) {
    if (srctype == 0 || srctype == 1) {
        int16_t temp[4] = {0, 0, 0, 0};
        size_t idx = 0;
        for (size_t k = 0; k < 4; k++) {
            temp[idx & 3] = last[k];
            idx++;
        }
        for (size_t o = 0; o < count; o++) {
            pos = pos + ratio;
            while (pos >= 0x10000u) {
                temp[idx & 3] = input();
                idx++;
                pos -= 0x10000u;
            }
            const uint16_t frac = (uint16_t)(pos & 0xFFFFu);
            const uint16_t inv = (uint16_t)(0u - (uint32_t)frac);
            int16_t sample;
            const int set = poly_set(ratio);
            if (srctype == 0 && set >= 0) {
                // 4-tap polyphase: 128 phases per set.
                const int16_t* taps = poly().t[set][frac >> 9];
                int32_t acc = 0;
                for (size_t k = 0; k < 4; k++) acc += (int32_t)taps[k] * (int32_t)temp[(idx + k) & 3];
                idx += 4;
                int32_t v = acc >> 15;
                if (v < -0x8000) v = -0x8000;
                else if (v > 0x7FFF) v = 0x7FFF;
                sample = (int16_t)v;
            } else if (frac != 0) {
                const int32_t s0 = temp[idx & 3];
                idx++;
                const int32_t s1 = temp[idx & 3];
                idx++;
                idx += 2;
                const int32_t v = ((s0 * (int32_t)inv) + (s1 * (int32_t)frac)) >> 16;
                sample = (int16_t)(uint16_t)(uint32_t)v;
            } else {
                const int16_t s = temp[idx & 3];
                idx++;
                idx += 3;
                sample = s;
            }
            out[o] = sample;
        }
        idx -= 1;
        last[3] = temp[idx & 3];
        idx -= 1;
        last[2] = temp[idx & 3];
        idx -= 1;
        last[1] = temp[idx & 3];
        idx -= 1;
        last[0] = temp[idx & 3];
    } else {
        for (size_t o = 0; o < count; o++) out[o] = input();
        const size_t n = count < 4 ? 4 : count;
        for (size_t k = 0; k < 4; k++) last[k] = out[n - 4 + k];
    }
    return pos;
}

void mix_add(int32_t* out, const int16_t* input, size_t count, uint16_t* pb, size_t vol_at, size_t dpop_at,
             bool ramp) {
    uint16_t volume = pb[vol_at];
    const uint16_t delta = ramp ? pb[vol_at + 1] : 0;
    for (size_t i = 0; i < count; i++) {
        const int64_t s = ((int64_t)input[i] * (int64_t)volume) >> 15;
        const int16_t s16 = clamp16(s);
        out[i] += (int32_t)s16;
        volume = (uint16_t)(volume + delta);
        pb[dpop_at] = (uint16_t)s16;
    }
    pb[vol_at] = volume;
}

uint32_t convert_mixer_control(uint32_t m) {
    uint32_t r = 0;
    auto set = [&r](bool cond, uint32_t bits) {
        if (cond) r |= bits;
    };
    set((m & 0x0001) != 0, MIX_MAIN_L);
    set((m & 0x0002) != 0, MIX_MAIN_R);
    set((m & 0x0004) != 0, MIX_MAIN_S);
    set((m & 0x0008) != 0, MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP | MIX_MAIN_S_RAMP);
    set((m & 0x0010) != 0, MIX_AUXA_L);
    set((m & 0x0020) != 0, MIX_AUXA_R);
    set((m & 0x0040) != 0, MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP);
    set((m & 0x0080) != 0, MIX_AUXA_S);
    set((m & 0x0100) != 0, MIX_AUXA_S_RAMP);
    set((m & 0x0200) != 0, MIX_AUXB_L);
    set((m & 0x0400) != 0, MIX_AUXB_R);
    set((m & 0x0800) != 0, MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP);
    set((m & 0x1000) != 0, MIX_AUXB_S);
    set((m & 0x2000) != 0, MIX_AUXB_S_RAMP);
    return r;
}

}  // namespace

// ---- AX state (ax.rs) ----------------------------------------------------------------------

struct Ax::Impl {
    enum class MailState { WaitingForCmdListSize, WaitingForCmdListAddress, WaitingForNextTask };

    MailState state = MailState::WaitingForCmdListSize;
    size_t cmd_size = 0;
    std::array<uint16_t, 512> cmdlist{};
    // main L/R/S, auxA L/R/S, auxB L/R/S, 5 ms each.
    std::array<std::array<int32_t, FRAME>, 9> bufs{};
    uint16_t compressor_pos = 0;
    // Mails left to swallow while the CPU uploads a new ucode.
    uint32_t upload_mails = 0;

    void copy_cmdlist(uint32_t addr, size_t size, const AxMem& mem);
    void run_cmdlist(Ax& self, AxMem& mem);
    void setup(uint32_t init_addr, const AxMem& mem);
    void download_and_mix(uint32_t addr, uint16_t vol_main, uint16_t vol_auxa, uint16_t vol_auxb, const AxMem& mem);
    static std::array<uint16_t, PB_WORDS> read_pb(const AxMem& mem, uint32_t addr);
    static void write_pb(AxMem& mem, uint32_t addr, const std::array<uint16_t, PB_WORDS>& pb);
    void process_pb_list(uint32_t pb_addr, AxMem& mem);
    void process_voice(std::array<uint16_t, PB_WORDS>& pb, size_t ms, const AxMem& mem);
    void mix_aux(size_t aux_id, uint32_t write_addr, uint32_t read_addr, AxMem& mem);
    void upload_lrs(uint32_t dst, AxMem& mem);
    void set_main_lr(uint32_t src, const AxMem& mem);
    void set_opposite_lr(uint32_t src, const AxMem& mem);
    void compressor(uint16_t threshold, uint16_t release_frames, uint32_t table, const AxMem& mem);
    void output(Ax& self, uint32_t lr, uint32_t surround, AxMem& mem);
    void mix_auxb_lr(uint32_t ul, uint32_t dl, AxMem& mem);
    void send_aux_and_mix(const uint32_t a[6], AxMem& mem);
};

Ax::Ax() : impl_(std::make_unique<Impl>()) {}
Ax::~Ax() = default;

void Ax::reset() {
    impl_ = std::make_unique<Impl>();
    frames = 0;
    out.clear();
    out_addrs.clear();
    unknown_cmds = 0;
    reset_requested = false;
}

bool Ax::handle_mail(uint32_t mail, AxMem& mem, uint32_t* reply) {
    Impl& s = *impl_;
    if (s.upload_mails > 0) {
        s.upload_mails -= 1;
        if (s.upload_mails == 0) {
            *reply = DSP_RESUME;
            return true;
        }
        return false;
    }
    switch (s.state) {
        case Impl::MailState::WaitingForCmdListSize:
            if ((mail & MAIL_CMDLIST_MASK) == MAIL_CMDLIST) {
                s.cmd_size = mail & 0xFFFF;
                s.state = Impl::MailState::WaitingForCmdListAddress;
            }
            return false;
        case Impl::MailState::WaitingForCmdListAddress:
            s.copy_cmdlist(mail, s.cmd_size, mem);
            s.run_cmdlist(*this, mem);
            frames += 1;
            s.state = Impl::MailState::WaitingForNextTask;
            *reply = DSP_YIELD;
            return true;
        case Impl::MailState::WaitingForNextTask: {
            if ((mail & TASK_MAIL_MASK) != TASK_MAIL_TO_DSP) mail = TASK_MAIL_TO_DSP | (mail & ~TASK_MAIL_MASK);
            switch (mail) {
                case MAIL_RESUME:
                    s.state = Impl::MailState::WaitingForCmdListSize;
                    *reply = DSP_RESUME;
                    return true;
                case MAIL_NEW_UCODE:
                    // Ten mails describe the next ucode; the game only swaps to ucodes we do not model.
                    s.upload_mails = 10;
                    s.state = Impl::MailState::WaitingForCmdListSize;
                    return false;
                case MAIL_RESET:
                    reset_requested = true;
                    return false;
                case MAIL_CONTINUE:
                    s.state = Impl::MailState::WaitingForCmdListSize;
                    return false;
                default:
                    return false;
            }
        }
    }
    return false;
}

void Ax::Impl::copy_cmdlist(uint32_t addr, size_t size, const AxMem& mem) {
    if (size >= cmdlist.size()) return;
    for (size_t i = 0; i < size; i++) cmdlist[i] = mem.r16(addr + 2u * (uint32_t)i);
}

void Ax::Impl::setup(uint32_t init_addr, const AxMem& mem) {
    for (size_t b = 0; b < 9; b++) {
        const uint16_t w0 = mem.r16(init_addr + 6u * (uint32_t)b);
        const uint16_t w1 = mem.r16(init_addr + 6u * (uint32_t)b + 2u);
        const int32_t delta = (int32_t)(int16_t)mem.r16(init_addr + 6u * (uint32_t)b + 4u);
        const int32_t value = (int32_t)(((uint32_t)w0 << 16) | w1);
        for (size_t j = 0; j < FRAME; j++) {
            bufs[b][j] = value == 0 ? 0 : (int32_t)((uint32_t)value + (uint32_t)((int32_t)j * delta));
        }
    }
}

void Ax::Impl::download_and_mix(uint32_t addr, uint16_t vol_main, uint16_t vol_auxa, uint16_t vol_auxb,
                                const AxMem& mem) {
    uint32_t a = addr;
    const uint16_t vols[3] = {vol_main, vol_auxa, vol_auxb};
    for (size_t group = 0; group < 3; group++) {
        for (size_t ch = 0; ch < 3; ch++) {
            for (size_t k = 0; k < FRAME; k++) {
                const int64_t s = (int64_t)(int32_t)mem.r32(a);
                a += 4;
                const int32_t add = (int32_t)((s * (int64_t)vols[group]) >> 15);
                int32_t& dst = bufs[group * 3 + ch][k];
                dst = (int32_t)((uint32_t)dst + (uint32_t)add);
            }
        }
    }
}

std::array<uint16_t, PB_WORDS> Ax::Impl::read_pb(const AxMem& mem, uint32_t addr) {
    std::array<uint16_t, PB_WORDS> pb{};
    for (size_t i = 0; i < PB_WORDS; i++) pb[i] = mem.r16(addr + 2u * (uint32_t)i);
    return pb;
}

void Ax::Impl::write_pb(AxMem& mem, uint32_t addr, const std::array<uint16_t, PB_WORDS>& pb) {
    for (size_t i = 0; i < PB_WORDS; i++) mem.w16(addr + 2u * (uint32_t)i, pb[i]);
}

void Ax::Impl::process_pb_list(uint32_t pb_addr, AxMem& mem) {
    int guard = 0;
    while (pb_addr != 0 && guard < 256) {
        guard++;
        std::array<uint16_t, PB_WORDS> pb = read_pb(mem, pb_addr);
        // Per-millisecond parameter updates.
        std::array<std::pair<uint16_t, uint16_t>, 32> updates{};
        const uint32_t ua = hilo(pb[39], pb[40]);
        for (size_t i = 0; i < updates.size(); i++) {
            updates[i].first = mem.r16(ua + 4u * (uint32_t)i);
            updates[i].second = mem.r16(ua + 4u * (uint32_t)i + 2u);
        }
        for (size_t ms = 0; ms < 5; ms++) {
            size_t start = 0;
            for (size_t i = 0; i < ms; i++) start += pb[34 + i];
            if (start < updates.size()) {
                const size_t count = pb[34 + ms];
                if (count <= updates.size() - start) {
                    for (size_t j = 0; j < count; j++) {
                        const uint16_t idx = updates[start + j].first;
                        if (idx < PB_WORDS) pb[idx] = updates[start + j].second;
                    }
                }
            }
            process_voice(pb, ms, mem);
        }
        write_pb(mem, pb_addr, pb);
        pb_addr = hilo(pb[0], pb[1]);
    }
}

// One millisecond (32 samples) of one voice.
void Ax::Impl::process_voice(std::array<uint16_t, PB_WORDS>& pb, size_t ms, const AxMem& mem) {
    constexpr size_t COUNT = 32;
    if (pb[7] != 1) return;
    int16_t samples[COUNT] = {};
    Accel acc;
    acc.start = hilo(pb[57], pb[58]) & 0x3FFFFFFFu;
    acc.end = hilo(pb[59], pb[60]) & 0x3FFFFFFFu;
    acc.cur = hilo(pb[61], pb[62]) & 0xBFFFFFFFu;
    acc.format = pb[56];
    acc.gain = (int16_t)pb[79];
    acc.yn1 = (int16_t)pb[81];
    acc.yn2 = (int16_t)pb[82];
    acc.pred_scale = pb[80] & 0x7F;
    acc.reads_stopped = false;
    const uint32_t ratio = hilo(pb[83], pb[84]);
    int16_t last[4] = {(int16_t)pb[86], (int16_t)pb[87], (int16_t)pb[88], (int16_t)pb[89]};
    const uint32_t frac = pb[85];
    const uint16_t src_type = pb[4];
    std::array<uint16_t, PB_WORDS> pb_tmp = pb;
    const uint32_t pos = resample([&acc, &pb_tmp, &mem]() -> int16_t { return acc.read_sample(pb_tmp.data(), mem); },
                                  samples, COUNT, last, frac, ratio, src_type);
    pb = pb_tmp;
    pb[85] = (uint16_t)(pos & 0xFFFFu);
    pb[86] = (uint16_t)last[0];
    pb[87] = (uint16_t)last[1];
    pb[88] = (uint16_t)last[2];
    pb[89] = (uint16_t)last[3];
    pb[61] = (uint16_t)(acc.cur >> 16);
    pb[62] = (uint16_t)(acc.cur & 0xFFFFu);
    pb[81] = (uint16_t)acc.yn1;
    pb[82] = (uint16_t)acc.yn2;
    pb[80] = acc.pred_scale;

    // Volume envelope.
    for (size_t i = 0; i < COUNT; i++) {
        const int64_t v = ((int32_t)samples[i] * (int32_t)(int16_t)pb[50]) >> 15;
        samples[i] = clamp16(v);
        pb[50] = (uint16_t)(pb[50] + pb[51]);
    }
    if (pb[93] != 0) {
        // Low-pass filter.
        const int32_t a0 = (int32_t)pb[95];
        const int32_t b0 = (int32_t)(int16_t)pb[96];
        int16_t yn1 = (int16_t)pb[94];
        for (size_t i = 0; i < COUNT; i++) {
            const int32_t sum = (int32_t)((uint32_t)a0 * (uint32_t)(int32_t)samples[i] +
                                          (uint32_t)b0 * (uint32_t)(int32_t)yn1);
            const int16_t v = clamp16((int64_t)(sum >> 15));
            yn1 = v;
            samples[i] = v;
        }
        pb[94] = (uint16_t)yn1;
    }

    const uint32_t m = convert_mixer_control(pb[6]);
    struct Route {
        size_t buf, vol, dpop;
        uint32_t bit, ramp;
    };
    static const Route routes[9] = {
        {0, 9, 41, MIX_MAIN_L, MIX_MAIN_L_RAMP},   {1, 11, 44, MIX_MAIN_R, MIX_MAIN_R_RAMP},
        {2, 23, 47, MIX_MAIN_S, MIX_MAIN_S_RAMP},  {3, 13, 42, MIX_AUXA_L, MIX_AUXA_L_RAMP},
        {4, 15, 45, MIX_AUXA_R, MIX_AUXA_R_RAMP},  {5, 25, 48, MIX_AUXA_S, MIX_AUXA_S_RAMP},
        {6, 17, 43, MIX_AUXB_L, MIX_AUXB_L_RAMP},  {7, 19, 46, MIX_AUXB_R, MIX_AUXB_R_RAMP},
        {8, 21, 49, MIX_AUXB_S, MIX_AUXB_S_RAMP},
    };
    for (const Route& r : routes) {
        if ((m & r.bit) != 0) {
            mix_add(bufs[r.buf].data() + ms * COUNT, samples, COUNT, pb.data(), r.vol, r.dpop, (m & r.ramp) != 0);
        }
    }
}

void Ax::Impl::mix_aux(size_t aux_id, uint32_t write_addr, uint32_t read_addr, AxMem& mem) {
    const size_t base = aux_id == 0 ? AUXA_L : AUXB_L;
    if (write_addr != 0) {
        uint32_t a = write_addr;
        for (size_t ch = 0; ch < 3; ch++) {
            for (size_t k = 0; k < FRAME; k++) {
                mem.w32(a, (uint32_t)bufs[base + ch][k]);
                a += 4;
            }
        }
    }
    uint32_t a = read_addr;
    for (size_t ch = 0; ch < 3; ch++) {
        for (size_t k = 0; k < FRAME; k++) {
            int32_t& dst = bufs[MAIN_L + ch][k];
            dst = (int32_t)((uint32_t)dst + mem.r32(a));
            a += 4;
        }
    }
}

void Ax::Impl::upload_lrs(uint32_t dst, AxMem& mem) {
    for (size_t ch = 0; ch < 3; ch++) {
        for (size_t k = 0; k < FRAME; k++) {
            mem.w32(dst, (uint32_t)bufs[MAIN_L + ch][k]);
            dst += 4;
        }
    }
}

void Ax::Impl::set_main_lr(uint32_t src, const AxMem& mem) {
    for (size_t k = 0; k < FRAME; k++) {
        const int32_t s = (int32_t)mem.r32(src + 4u * (uint32_t)k);
        bufs[MAIN_L][k] = s;
        bufs[MAIN_R][k] = s;
        bufs[MAIN_S][k] = 0;
    }
}

void Ax::Impl::set_opposite_lr(uint32_t src, const AxMem& mem) {
    for (size_t k = 0; k < FRAME; k++) {
        const int32_t s = (int32_t)mem.r32(src + 4u * (uint32_t)k);
        bufs[MAIN_L][k] = (int32_t)(0u - (uint32_t)s);
        bufs[MAIN_R][k] = s;
        bufs[MAIN_S][k] = 0;
    }
}

void Ax::Impl::compressor(uint16_t threshold, uint16_t release_frames, uint32_t table, const AxMem& mem) {
    constexpr size_t MILLIS = 5;
    constexpr size_t n = 32 * MILLIS;
    bool triggered = false;
    for (size_t i = 0; i < n; i++) {
        if (abs_u32(bufs[MAIN_L][i]) > (uint32_t)threshold || abs_u32(bufs[MAIN_R][i]) > (uint32_t)threshold) {
            triggered = true;
            break;
        }
    }
    const uint32_t frame_bytes = (uint32_t)(32 * MILLIS * 2);
    uint32_t offset;
    if (triggered) {
        offset = (uint32_t)compressor_pos * frame_bytes;
        compressor_pos = release_frames;
    } else if (compressor_pos != 0) {
        compressor_pos = (uint16_t)(compressor_pos - 1);
        offset = (11u + compressor_pos) * frame_bytes;
    } else {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const int64_t coef = (int64_t)(int16_t)mem.r16(table + offset + 2u * (uint32_t)i);
        bufs[MAIN_L][i] = (int32_t)(((int64_t)bufs[MAIN_L][i] * coef) >> 15);
        bufs[MAIN_R][i] = (int32_t)(((int64_t)bufs[MAIN_R][i] * coef) >> 15);
    }
}

void Ax::Impl::output(Ax& self, uint32_t lr, uint32_t surround, AxMem& mem) {
    const uint32_t phys_addr = lr & 0x03FFFFFFu;
    if (std::find(self.out_addrs.begin(), self.out_addrs.end(), phys_addr) == self.out_addrs.end()) {
        if (self.out_addrs.size() >= 16) self.out_addrs.clear();
        self.out_addrs.push_back(phys_addr);
    }
    for (size_t k = 0; k < FRAME; k++) mem.w32(surround + 4u * (uint32_t)k, (uint32_t)bufs[MAIN_S][k]);
    for (size_t k = 0; k < FRAME; k++) {
        const int16_t l = clamp16(bufs[MAIN_L][k]);
        const int16_t r = clamp16(bufs[MAIN_R][k]);
        // Interleaved R, L as the ucode writes them (the AI plays word 1 as the left channel).
        mem.w16(lr + 4u * (uint32_t)k, (uint16_t)r);
        mem.w16(lr + 4u * (uint32_t)k + 2u, (uint16_t)l);
        self.out.push_back(l);
        self.out.push_back(r);
    }
    // The sink takes it every few milliseconds; a stalled one must not grow it for ever (1 s at 32 kHz).
    if (self.out.size() > 2 * 32000) {
        self.out.erase(self.out.begin(), self.out.begin() + (self.out.size() - 2 * 32000));
    }
}

void Ax::Impl::mix_auxb_lr(uint32_t ul, uint32_t dl, AxMem& mem) {
    for (size_t k = 0; k < FRAME; k++) {
        mem.w32(ul + 4u * (uint32_t)k, (uint32_t)bufs[AUXB_L][k]);
        mem.w32(ul + 4u * (uint32_t)(FRAME + k), (uint32_t)bufs[AUXB_L + 1][k]);
    }
    for (size_t k = 0; k < FRAME; k++) {
        const int32_t s = (int32_t)mem.r32(dl + 4u * (uint32_t)k);
        bufs[AUXB_L][k] = s;
        bufs[MAIN_L][k] = (int32_t)((uint32_t)bufs[MAIN_L][k] + (uint32_t)s);
    }
    for (size_t k = 0; k < FRAME; k++) {
        const int32_t s = (int32_t)mem.r32(dl + 4u * (uint32_t)(FRAME + k));
        bufs[AUXB_L + 1][k] = s;
        bufs[MAIN_R][k] = (int32_t)((uint32_t)bufs[MAIN_R][k] - (uint32_t)s);
    }
}

void Ax::Impl::send_aux_and_mix(const uint32_t a[6], AxMem& mem) {
    const uint32_t auxa_up = a[0], auxb_s_up = a[1], main_l_dl = a[2], main_r_dl = a[3], auxb_l_dl = a[4],
                   auxb_r_dl = a[5];
    for (size_t ch = 0; ch < 3; ch++) {
        for (size_t k = 0; k < FRAME; k++) {
            mem.w32(auxa_up + 4u * (uint32_t)(ch * FRAME + k), (uint32_t)bufs[AUXA_L + ch][k]);
        }
    }
    for (size_t k = 0; k < FRAME; k++) mem.w32(auxb_s_up + 4u * (uint32_t)k, (uint32_t)bufs[AUXB_L + 2][k]);
    const size_t dsts[4] = {MAIN_L, MAIN_R, AUXB_L, AUXB_L + 1};
    const uint32_t addrs[4] = {main_l_dl, main_r_dl, auxb_l_dl, auxb_r_dl};
    for (size_t j = 0; j < 4; j++) {
        for (size_t k = 0; k < FRAME; k++) {
            bufs[dsts[j]][k] = (int32_t)((uint32_t)bufs[dsts[j]][k] + mem.r32(addrs[j] + 4u * (uint32_t)k));
        }
    }
}

void Ax::Impl::run_cmdlist(Ax& self, AxMem& mem) {
    size_t idx = 0;
    uint32_t pb_addr = 0;
    auto arg = [&]() -> uint16_t {
        const uint16_t v = cmdlist[idx % 512];
        idx += 1;
        return v;
    };
    while (true) {
        if (idx >= cmdlist.size()) break;
        const uint16_t cmd = cmdlist[idx];
        idx += 1;
        switch (cmd) {
            case 0x00: {
                const uint32_t a = hilo(arg(), arg());
                setup(a, mem);
                break;
            }
            case 0x01: {
                const uint32_t a = hilo(arg(), arg());
                const uint16_t vm = arg(), va = arg(), vb = arg();
                download_and_mix(a, vm, va, vb, mem);
                break;
            }
            case 0x02:
                pb_addr = hilo(arg(), arg());
                break;
            case 0x03:
                process_pb_list(pb_addr, mem);
                break;
            case 0x04:
            case 0x05: {
                const uint32_t a = hilo(arg(), arg());
                const uint32_t b = hilo(arg(), arg());
                mix_aux((size_t)(cmd - 4), a, b, mem);
                break;
            }
            case 0x06: {
                const uint32_t a = hilo(arg(), arg());
                upload_lrs(a, mem);
                break;
            }
            case 0x07: {
                const uint32_t a = hilo(arg(), arg());
                set_main_lr(a, mem);
                break;
            }
            case 0x08:
                idx += 10;
                break;
            case 0x09: {
                const uint32_t b = hilo(arg(), arg());
                mix_aux(1, 0, b, mem);
                break;
            }
            case 0x0A:
            case 0x0B:
            case 0x0C:
                break;
            case 0x0D: {
                const uint32_t a = hilo(arg(), arg());
                const size_t size = arg();
                copy_cmdlist(a, size, mem);
                idx = 0;
                break;
            }
            case 0x0E: {
                const uint32_t surround = hilo(arg(), arg());
                const uint32_t lr = hilo(arg(), arg());
                output(self, lr, surround, mem);
                break;
            }
            case 0x0F:
                return;
            case 0x10: {
                const uint32_t a = hilo(arg(), arg());
                const uint32_t b = hilo(arg(), arg());
                mix_auxb_lr(a, b, mem);
                break;
            }
            case 0x11: {
                const uint32_t a = hilo(arg(), arg());
                set_opposite_lr(a, mem);
                break;
            }
            case 0x12: {
                const uint16_t threshold = arg();
                const uint16_t frames = arg();
                const uint32_t a = hilo(arg(), arg());
                compressor(threshold, frames, a, mem);
                break;
            }
            case 0x13: {
                uint32_t v[6];
                for (size_t k = 0; k < 6; k++) v[k] = hilo(arg(), arg());
                send_aux_and_mix(v, mem);
                break;
            }
            default:
                self.unknown_cmds += 1;
                return;
        }
    }
}

}  // namespace fepor::rt
