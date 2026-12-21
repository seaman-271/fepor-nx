// SPDX-License-Identifier: GPL-2.0-or-later
// Portable C++ runtime for the Switch port (phase P2/P3): guest memory, hardware
// registers, devices, scheduler, interrupts and the fepor_* C ABI. It follows
// reference/fepor-recomp/crates/runtime (Rust); each part names its source.
// No libnx or deko3d calls here: it builds and runs on the PC too.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "fepor/ppc.h"

namespace fepor::rt {

struct Machine;

// ---- constants (machine.rs)
inline constexpr uint32_t kRamSize = 0x01800000;  // 24 MiB MEM1
inline constexpr size_t kRamSlack = 64;
inline constexpr size_t kAramSize = 0x01000000;  // 16 MiB ARAM

// Context::spr slots the runtime and generated code share (abi.rs, hle.rs).
inline constexpr int kSprPollPc = 1020;    // loop head for a resumed thread
inline constexpr int kSprResumePc = 1021;  // resume entry address
inline constexpr int kSprUnwind = 1022;    // nonzero while JIT frames unwind
inline constexpr int kSprHleStatus = 1023; // OSLoadContext result (1 = unwound by interrupt)

// ---- fatal error (abi.cpp)
[[noreturn]] void die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ---- clock.cpp: guest time in nanoseconds since start (fixed 1x speed)
uint64_t now_ns();
void set_clock_ns(uint64_t ns);
int clock_milli();
void clock_set_milli(int milli);
// Cheap monotonic clock in nanoseconds for coarse profiling only (no mutex, no guest-speed scaling).
uint64_t profile_ns();

// ---- guest-side time spent in the Switch renderer's producer (frame_queue.cpp,
// gx.cpp, hw.cpp): printed and reset by the renderer's stats line (frame_queue.cpp).
struct GuestPerf {
    std::atomic<uint64_t> gx_feed_ns{0};  // GX FIFO decode (Hw::flush_fifo -> Gx::feed)
    std::atomic<uint64_t> decode_ns{0};   // vertex decode (decode_vertices)
    std::atomic<uint64_t> sink_ns{0};     // FrameSink::on_draw (whole draw event build)
    std::atomic<uint64_t> snap_ns{0};     // texture snapshot lookup/decode inside on_draw
    std::atomic<uint64_t> flush_wait_ns{0};  // guest waits in flush_pending for the GX worker
};
extern GuestPerf g_guest_perf;

// ---- trace.cpp: FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats
struct Trace {
    bool hw = false, calls = false, irq = false, vi = false, di = false, gxstats = false, switch_log = false;
    bool want(const char* key) const;
    void enter(uint32_t addr);
    std::vector<uint32_t> recent(size_t n) const;
    void di_read(uint32_t word_offset);
    static constexpr size_t kRing = 4096;
    std::vector<uint32_t> ring = std::vector<uint32_t>(kRing, 0);
    uint64_t next = 0;
    std::vector<uint32_t> first_seen;
    std::unordered_set<uint32_t> seen;
    bool has_mark_di = false;
    uint32_t mark_di = 0;
    bool has_mark = false;
    size_t mark = 0;
    std::vector<uint32_t> after_mark;
};
void trace_init(Trace& t);

// ---- counters (stats.rs)
struct Stats {
    uint64_t retraces = 0;
    uint64_t game_frames = 0;
    uint64_t ax_frames = 0;
    uint64_t ai_buffers = 0;
    uint64_t switches = 0;
};
extern Stats g_stats;

// ---- GX write-gather pipe (gx.cpp: decoder; render.cpp: software renderer)
// Types follow reference/fepor-recomp/crates/gx/src/{state,cp,bp,xf,vertex}.rs.
enum class GxPrim { Quads, Triangles, TriangleStrip, TriangleFan, Lines, LineStrip, Points };
// Plain data with no default member initializers: decoding a vertex writes
// every field, and skipping the implicit value-initialization saves filling
// 144 bytes per vertex twice. Unused texture coordinate sets are explicitly
// set to (0, 0, 1) by the decoder.
struct GxVertex {
    GxVertex() {}    // no zero-fill when a vector grows; the decoder writes every field
    float pos[4];    // clip x, y, depth * w, w
    float col[2][4]; // channel colours (r, g, b, a)
    float uv[8][3];  // texture coordinate sets (s, t, q)
};
struct GxTevStage {
    uint32_t color_env = 0, alpha_env = 0;
    uint8_t texmap = 0, texcoord = 0, tex_enable = 0, chan = 0, konst_color = 0, konst_alpha = 0;
};
struct GxTextureDesc {
    uint32_t addr = 0, width = 0, height = 0;
    uint8_t format = 0, wrap_s = 0, wrap_t = 0, mag_linear = 0, min_linear = 0;
    float uv_s = 1.0f, uv_t = 1.0f;  // GX SU/TS manual texcoord scale over texture size
    uint32_t tlut_offset = 0;
    uint8_t tlut_format = 0;
};
struct GxRenderState {
    uint32_t num_tev_stages = 0, num_tex_gens = 0, num_colors = 0;
    uint32_t used_tex = 0;  // bit m: texture map m is sampled by a TEV stage
    uint8_t nuv = 0;        // texture coordinate sets the TEV stages read (max texcoord + 1)
    uint8_t cull = 0;
    GxTevStage tev[16];
    uint8_t swaps[4][4] = {};
    int32_t tev_regs[4][4] = {};
    uint8_t konst[4][4] = {};
    uint32_t alpha_compare = 0, z_mode = 0, blend_mode = 0, constant_alpha = 0;
    bool color_update = false, alpha_update = false;
    int32_t scissor[4] = {0, 0, 0, 0};
    float viewport[6] = {0, 0, 0, 0, 0, 0};
    bool perspective = true;
    GxTextureDesc textures[8];
};
struct GxDrawCall {
    GxPrim prim = GxPrim::Triangles;
    std::vector<GxVertex> vertices;
    GxRenderState state;
    uint32_t state_serial = 0;  // bumped whenever `state` is rebuilt
    uint32_t tlut_serial = 0;   // bumped whenever a TLUT is loaded into the GX
};
struct GxCopyEfb {
    uint32_t x = 0, y = 0, width = 0, height = 0, dest = 0, stride = 0;
    bool to_xfb = false, clear = false, half_scale = false;
    uint8_t format = 0, intensity = 0;
    bool color_update = false, alpha_update = false, z_update = false;
    uint8_t clear_color[4] = {0, 0, 0, 0};
    uint32_t clear_z = 0;
};
using GxTluts = std::unordered_map<uint32_t, std::vector<uint8_t>>;
class GxSink {
public:
    virtual ~GxSink() = default;
    // d is non-const: a sink may swap the vertex vector out (and give a recycled buffer back).
    virtual void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) {
        (void)d;
        (void)ram;
        (void)tluts;
    }
    virtual void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) {
        (void)c;
        (void)ram;
        (void)tluts;
    }
    virtual void on_finish() {}
    virtual void on_token(uint16_t token) { (void)token; }
    // EFB pixel as GXPeekZ/GXPeekARGB read it; false when there is no picture.
    virtual bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) {
        (void)x;
        (void)y;
        (void)depth;
        (void)out;
        return false;
    }
};
class CountingSink final : public GxSink {
public:
    uint64_t frames = 0;
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override;
};
// CPU renderer for the PC harness: EFB 640x528, draws, EFB copies, frame dumps
// (FEPOR_DUMP_FRAMES=dir, FEPOR_DUMP_EVERY=n; PPM files frame_%05d.ppm).
std::unique_ptr<GxSink> make_software_renderer();
struct GxStats {
    uint64_t draws = 0, vertices = 0, copies = 0, unknown = 0, bytes = 0;
};
class Gx {
public:
    Gx();
    ~Gx();
    Gx(const Gx&) = delete;
    Gx& operator=(const Gx&) = delete;
    void feed(const uint8_t* data, size_t len, const uint8_t* ram, GxSink* sink);
    GxStats stats;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- boot.cpp: the player's disc image (GC ISO/GCM, read by disc offset)
class Disc {
public:
    Disc();
    ~Disc();
    Disc(const Disc&) = delete;
    Disc& operator=(const Disc&) = delete;
    bool open(const std::string& iso_path, std::string* err);
    const std::string& game_id() const { return game_id_; }
    const std::vector<uint8_t>& boot() const { return boot_; }
    const std::vector<uint8_t>& bi2() const { return bi2_; }
    // name: boot.bin, bi2.bin, apploader.img, fst.bin or main.dol
    bool sys_file(const char* name, std::vector<uint8_t>& out, std::string* err) const;
    bool read_at(uint64_t offset, uint8_t* buf, size_t len) const;
    uint64_t size() const { return size_; }

private:
    int fd_ = -1;
    uint64_t size_ = 0;
    std::string game_id_;
    std::vector<uint8_t> boot_, bi2_;
    uint32_t dol_off_ = 0, fst_off_ = 0, fst_size_ = 0;
};

// Load the DOL and boot environment into RAM (boot.rs); returns false with a message on error.
bool boot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err);

// ---- SI (si.cpp)
struct PadState {
    uint16_t buttons = 0;
    uint8_t sx = 128, sy = 128, cx = 128, cy = 128, lt = 0, rt = 0;
};
class Si {
public:
    Si();
    ~Si();
    Si(const Si&) = delete;
    Si& operator=(const Si&) = delete;
    void set_pad(const PadState& p);
    void retrace(uint64_t frame);
    bool interrupt_pending() const;
    uint32_t read(uint32_t off, uint32_t size);
    void write(uint32_t off, uint32_t value, uint32_t size);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- memory card (card.rs)
class MemCard {
public:
    MemCard();
    ~MemCard();
    MemCard(MemCard&&) noexcept;
    MemCard& operator=(MemCard&&) noexcept;
    MemCard(const MemCard&) = delete;
    MemCard& operator=(const MemCard&) = delete;
    // Open a Dolphin .raw card (created blank when the file does not exist).
    bool open(const std::string& path, size_t default_mbit, std::string* err);
    // A fresh card in memory (tests).
    bool create_blank(size_t mbit, std::string* err);
    bool valid() const;
    uint32_t card_id() const;
    // First 20 header bytes (the card's serial/random fields, for EXI).
    std::array<uint8_t, 20> header() const;
    bool interrupt_pending() const;
    void set_cs(bool selected);
    uint8_t transfer_byte(uint8_t byte);
    std::vector<uint8_t> dma_read(size_t len);
    void dma_write(const uint8_t* bytes, size_t len);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- EXI channels: RTC/SRAM and the memory cards (exi.rs)
class Exi {
public:
    Exi();
    ~Exi();
    Exi(const Exi&) = delete;
    Exi& operator=(const Exi&) = delete;
    void set_language(uint8_t code);
    uint32_t read(uint32_t off, uint32_t size);
    void write(uint32_t off, uint32_t value, uint8_t* ram);
    void insert_card(int slot, MemCard card);
    bool interrupt_pending() const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- DI: the DVD drive, answered from the disc image (di.rs)
class Di {
public:
    Di();
    ~Di();
    Di(const Di&) = delete;
    Di& operator=(const Di&) = delete;
    void attach(Disc* disc);
    uint32_t read(uint32_t off, uint32_t size);
    void write(uint32_t off, uint32_t value, uint8_t* ram);
    bool interrupt_pending() const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- audio: DSP mailbox, AX microcode HLE and AI DMA (dsp.rs, ax.rs, ai.rs)
class AudioSink {
public:
    virtual ~AudioSink() = default;
    virtual void push(uint32_t rate, const int16_t* samples, size_t count) = 0;
};
class Ai {
public:
    Ai();
    ~Ai();
    Ai(const Ai&) = delete;
    Ai& operator=(const Ai&) = delete;
    uint64_t rate() const;
    uint32_t read(uint32_t off);
    void write(uint32_t off, uint32_t value);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
class Dsp {
public:
    Dsp();
    ~Dsp();
    Dsp(const Dsp&) = delete;
    Dsp& operator=(const Dsp&) = delete;
    void tick(uint32_t rate);
    void tick_at(uint32_t rate, uint64_t now_ns);
    void drain_audio(const uint8_t* ram, AudioSink* sink);
    bool interrupt_pending() const;
    uint32_t read(uint32_t off, uint32_t size);
    void write(uint32_t off, uint32_t value, uint32_t size, uint8_t* ram);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- hardware registers at 0xCC000000 (hw.rs)
// Fast append to the GX write-gather pipe (called by ppc.h for FIFO stores).
void fifo_push_fast(uint32_t value, uint32_t size);
class Hw {
public:
    Hw();
    ~Hw();
    Hw(const Hw&) = delete;
    Hw& operator=(const Hw&) = delete;
    void set_video_mode(bool pal);
    bool interrupt_pending();
    bool interrupt_pending_at(uint64_t now_ns);
    uint32_t read(uint32_t ea, uint32_t size);
    void write(uint32_t ea, uint32_t value, uint32_t size, uint8_t* ram);
    void lc_dma(uint32_t mem, uint32_t lc, size_t blocks, bool load, uint8_t* ram);
    void pump_audio(const uint8_t* ram);
    void attach_disc(Disc* disc);
    void insert_card(int slot, MemCard card);
    void set_language(uint8_t code);
    void set_pad(const PadState& p);
    void set_sink(std::unique_ptr<GxSink> sink);
    void set_audio_sink(AudioSink* sink);
    uint64_t retraces() const;
    GxStats gx_stats() const;
    uint8_t* locked_ptr();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- guest machine (machine.rs)
struct Machine {
    std::vector<uint8_t> ram;  // kRamSize + kRamSlack bytes, zeroed
    Hw hw;
    Trace trace;
    uint32_t enter_count = 0;
    // CPU-wide SPRs carried between guest threads (hle.rs CPU_SPRS).
    uint32_t cpu_sprs[7] = {};
    bool dec_armed = false;
    uint64_t dec_deadline = 0;
    Machine();
    ~Machine();
    uint64_t timebase() const;
    uint32_t read_u32(uint32_t ea) const;
    void write_u32(uint32_t ea, uint32_t v);
    void write_bytes(uint32_t ea, const uint8_t* data, size_t len);
    uint8_t* ram_ptr() { return ram.data(); }
};
Machine& machine_slow();
extern Machine* g_machine_fast;
inline Machine& machine() {
    if (__builtin_expect(g_machine_fast == nullptr, 0)) return machine_slow();
    return *g_machine_fast;
}

// ---- scheduler: one host thread per guest thread, one at a time (sched.rs)
struct IrqFrame {
    fepor::v2d f[32] = {};
    uint32_t fpscr = 0;
    uint32_t pc = 0;
};
struct ParkToken {
    bool valid = false;
    uint32_t ctx = 0;
    bool after_irq = false;
};
/// Thread-safe log line to file descriptor 2. The Switch has several guest
/// threads and the renderer thread writing one log file; newlib stdio is not
/// safe for that, so every runtime and renderer message goes through here.
void log_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void sched_init(fepor::Context* main_ctx);
int sched_current();
fepor::Context* sched_current_context();
void sched_set_last_save(int me, uint32_t ctx);
void sched_set_irq_ctx(int me, bool has, uint32_t ctx);
bool sched_irq_ctx(int me, uint32_t* ctx);
void sched_enter_irq(int me, const IrqFrame& frame);
void sched_leave_irq(int me);
ParkToken sched_token(int me);
ParkToken sched_woken_as(int me);
bool sched_irq_frame(int me, IrqFrame* out);
// Index of the thread parked at this OSContext address, or -1.
int sched_parked_at(uint32_t ctx);
bool sched_switch_to(int me, int other, ParkToken token);
int sched_try_switch(int me, uint32_t target, ParkToken token);
bool sched_spawn_and_switch(int me, ParkToken token, std::unique_ptr<fepor::Context> ctx,
                            std::function<void(fepor::Context*)> body);
void sched_serve_boot();
bool sched_unwinding();
void sched_set_unwinding();
uint64_t sched_switches();

// ---- C ABI support (abi.cpp)
void abi_set_current(fepor::Context* c);
fepor::Context* abi_current();
// Generated function for a guest address, or nullptr.
fepor::HostFn abi_find_function(uint32_t target);
[[noreturn]] void abi_die_str(const std::string& msg);

// ---- interrupts (intr.cpp) and HLE (hle.cpp)
void intr_poll(fepor::Context* c);
// Run a generated function; true when the host stack was unwound (fepor::Unwind).
bool hle_run(fepor::HostFn f, fepor::Context* c);
void hle_dump_log();

}  // namespace fepor::rt
