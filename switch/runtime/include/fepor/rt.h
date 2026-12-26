// SPDX-License-Identifier: GPL-2.0-or-later
// Portable C++ runtime for the Switch port (phase P2/P3): guest memory, hardware
// registers, devices, scheduler, interrupts and the fepor_* C ABI. It follows
// reference/fepor-recomp/crates/runtime (Rust); each part names its source.
// No libnx or deko3d calls here: it builds and runs on the PC too.
#pragma once

#include <array>
#include <atomic>
#include <csetjmp>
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
class StateIo;    // state_io.h
struct StateShot;  // state.h

// ---- constants (machine.rs)
inline constexpr uint32_t kRamSize = 0x01800000;  // 24 MiB MEM1
inline constexpr size_t kRamSlack = 64;
inline constexpr size_t kAramSize = 0x01000000;  // 16 MiB ARAM

// Context::spr slots the runtime and generated code share (abi.rs, hle.rs).
inline constexpr int kSprPollPc = 1020;     // loop head for a resumed thread
inline constexpr int kSprResumePc = 1021;   // resume entry address
inline constexpr int kSprUnwind = 1022;     // nonzero while JIT frames unwind
inline constexpr int kSprHleStatus = 1023;  // OSLoadContext result (1 = unwound by interrupt)

// ---- fatal error (abi.cpp)
[[noreturn]] void die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// ---- clock.cpp: guest time in nanoseconds since start (fixed 1x speed)
uint64_t now_ns();
void set_clock_ns(uint64_t ns);
int clock_milli();
void clock_set_milli(int milli);
// Cheap monotonic clock in nanoseconds for coarse profiling only (no mutex, no guest-speed scaling).
uint64_t profile_ns();
/// log the calling host thread's current core, ideal core and affinity
/// mask once (no-op off the console). Shows whether threads share a core.
void log_thread_core(const char* name);
/// pin the calling host thread to one application core (0..2) and, when
/// prio >= 0, set its priority; then log the result. No-op off the console.
void pin_thread(const char* name, int core, int prio);

// ---- guest-side time spent in the Switch renderer's producer (frame_queue.cpp,
// gx.cpp, hw.cpp): printed and reset by the renderer's stats line (frame_queue.cpp).
struct GuestPerf {
    // Single guest producer, renderer consumer. Sample only on the existing
    // audio timer. A full queue drops samples without stalling the game.
    static constexpr uint32_t capacity = 4096;
    uint32_t lr[capacity]{};
    std::atomic<uint32_t> written{0}, read{0};
    void sample(uint32_t addr) {
        const uint32_t i = written.load(std::memory_order_relaxed);
        if (i - read.load(std::memory_order_acquire) >= capacity) return;
        lr[i % capacity] = addr;
        written.store(i + 1, std::memory_order_release);
    }
    uint32_t drain(uint32_t* dst) {
        const uint32_t i = read.load(std::memory_order_relaxed);
        const uint32_t n = written.load(std::memory_order_acquire) - i;
        for (uint32_t j = 0; j < n; ++j) dst[j] = lr[(i + j) % capacity];
        read.store(i + n, std::memory_order_release);
        return n;
    }
    std::atomic<uint64_t> gx_feed_ns{0};     // GX FIFO decode (Hw::flush_fifo -> Gx::feed)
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
    GxVertex() {}     // no zero-fill when a vector grows; the decoder writes every field
    float pos[4];     // clip x, y, depth * w, w
    float col[2][4];  // channel colours (r, g, b, a)
    float uv[8][3];   // texture coordinate sets (s, t, q)
};
struct GxTevStage {
    uint32_t color_env = 0, alpha_env = 0;
    uint8_t texmap = 0, texcoord = 0, tex_enable = 0, chan = 0, konst_color = 0, konst_alpha = 0;
};
struct GxTextureDesc {
    uint32_t addr = 0, width = 0, height = 0;
    uint8_t format = 0, wrap_s = 0, wrap_t = 0, mag_linear = 0, min_linear = 0;
    // GX mip filtering. mip_mode 0 none, 1 nearest level, 2 linear between
    // levels (TX_SETMODE0 min filter bits 5-6); max_lod in 1/16 levels (TX_SETMODE1).
    uint8_t mip_mode = 0, max_lod = 0;
    float uv_s = 1.0f, uv_t = 1.0f;  // GX SU/TS manual texcoord scale over texture size
    uint32_t tlut_offset = 0;
    uint8_t tlut_format = 0;
};
// GX pixel fog (BP 0xE8-0xF2) in the form the fragment shaders use. With z the
// 0..1 depth and x the framebuffer column in guest pixels:
//   ze = a[0] / (a[1] - z)  (or a[0] * z when c[3] is 1, orthographic fog)
//   ze *= sqrt(1 + b[3] * (x - c[0])^2)      range correction to the sides
//   f = clamp(ze - a[2], 0, 1), shaped by the curve a[3] (2 = linear)
//   colour = mix(colour, b[0..2], f)
// a[3] = 0 means no fog; every other field is then zero too.
struct GxFog {
    float a[4] = {}, b[4] = {}, c[4] = {};
    bool on() const { return a[3] != 0.0f; }
};
struct GxRenderState {
    uint32_t serial = 0;  // equal serials mean equal contents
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
    uint32_t pe_control = 0;  // BP 0x43 (bits 0-2 EFB pixel format: 0 RGB8_Z24, 1 RGBA6_Z24, 2 RGB565_Z16)
    bool wide2d = false;      // the 16:9 patch's 2D projection, x from -101.3 to 752 instead of 0 to 640
    int32_t scissor[4] = {0, 0, 0, 0};
    float viewport[6] = {0, 0, 0, 0, 0, 0};
    GxFog fog;
    bool perspective = true;
    GxTextureDesc textures[8];
};
// std140 payload for map.vert. Padded rows match GLSL vec4 arrays. A sixth coordinate
// set has its matrix in lp[4..6] and its info in lp[7].
struct MapUniform {
    float pm[3][4], nm[3][4], proj[4][4], depth[4], mat[4], amb[4], flags[4], second[4];
    float lp[8][4], lc[8][4], tex[5][3][4], info[5][4];
};
static_assert(sizeof(MapUniform) == 51 * 16);
// What map.vert needs besides the vertices. Neighbouring draws of a model share one.
struct MapSetup {
    MapUniform u{};
    uint64_t id = 0;  // equal ids mean equal contents; never used again
};
// Packed vertices of one draw. They do not change while anybody else holds a reference.
struct MapMesh {
    // The strips of battle characters have up to 302 vertices. Merged batches still
    // stop at 64 because the repeated-vertex mask has 64 bits.
    static constexpr size_t limit = 320;
    uint64_t id = 0;  // equal ids mean equal contents; 0: packed for this draw only
    uint32_t count = 0;
    std::unique_ptr<uint8_t[][24]> bytes;
    explicit MapMesh(size_t room) : bytes(new uint8_t[room][24]) {}
};
inline std::atomic<bool> gpuMapEnabled{false};

struct GxDrawCall {
    std::shared_ptr<const MapMesh> map;
    std::shared_ptr<const MapSetup> setup;  // with map only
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
    uint32_t pe_control = 0;  // BP 0x43 at the copy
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
    virtual void on_idle() {}  // no more commands for now
    virtual void on_token(uint16_t token) { (void)token; }
    // EFB pixel as GXPeekZ/GXPeekARGB read it; false when there is no picture.
    virtual bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) {
        (void)x;
        (void)y;
        (void)depth;
        (void)out;
        return false;
    }
    // Save states. The guest thread, with no commands left to decode. The shot is
    // for the renderer, which has the pictures of the EFB copies.
    virtual void state(StateIo& io, const std::shared_ptr<StateShot>& shot) {
        (void)io;
        (void)shot;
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
    void state(StateIo& io);
    GxStats stats;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- boot.cpp: the player's disc image (GC ISO/GCM, read by disc offset)
class Rvz;
/// The game disc: a plain image (.iso) or an .rvz.
class DiscCopy;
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
    void find_sword_event(const std::vector<uint8_t>& fst);
    /// Copy the game's files into spare memory while it runs, see disc_copy.h.
    void start_copy();
    void stop_copy();
    /// Lay the installer's japan.dat (see tools/japan.py) over the disc. Call after open().
    bool add_japan(const std::string& path, std::string* err);
    uint64_t size() const { return size_; }

private:
    uint64_t sword_fix_ = 0;  // disc offset of the event, 0: not found
    static bool read_file(int fd, uint64_t offset, uint8_t* buf, size_t len);
    bool read_disc(uint64_t offset, uint8_t* buf, size_t len) const;
    bool lay_japan(uint64_t offset, uint8_t* buf, size_t len) const;
    int fd_ = -1;
    struct Piece {
        uint32_t at, len, from;  // disc offset, bytes, offset in japan.dat
    };
    std::vector<Piece> japan_;  // by disc offset
    int japan_fd_ = -1;
    uint64_t disc_size_ = 0;  // without the pieces after its end
    std::unique_ptr<Rvz> rvz_;  // null: a plain image
    std::string path_;
    std::unique_ptr<DiscCopy> copy_;
    uint64_t size_ = 0;
    std::string game_id_;
    std::vector<uint8_t> boot_, bi2_;
    uint32_t dol_off_ = 0, fst_off_ = 0, fst_size_ = 0;
};

// Load the DOL and boot environment into RAM (boot.rs); returns false with a message on error.
bool boot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err);
bool reboot_machine(Machine& m, Disc& disc, uint32_t* entry, std::string* err);  // soft reset
/// 16:9 or the original 4:3. The game follows at its next frame.
extern std::atomic<bool> g_wide_wanted;
/// leave out the logo screens. Call after boot_machine.
void skip_logos(Machine& m);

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
    void state(StateIo& io);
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
    // A card made of the .gci files in a folder; saves of other games are left alone.
    bool open_folder(const std::string& dir, const char* game, std::string* err);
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

// Wait until every change to the memory card is in its file (exit and fatal paths).
void card_flush();
/// profile_ns() time of the game's last access to a memory card, 0: none yet.
uint64_t card_last_used();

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
    void state(StateIo& io);  // without the cards: they stay as they are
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
    void reset();
    uint32_t read(uint32_t off, uint32_t size);
    void write(uint32_t off, uint32_t value, uint8_t* ram);
    bool interrupt_pending() const;
    bool loading() const;  // guest thread: a read is still writing guest RAM
    bool busy() const;     // guest thread: the game has not been told of the end of a read
    void state(StateIo& io);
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
    void state(StateIo& io);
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
    bool audio_due() const;  // an audio interrupt waits for the game
    void state(StateIo& io);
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
    /// graphics commands handed over so far (guest thread), and whether
    /// the GX worker has decoded that many (any thread).
    uint32_t gx_ticket();
    bool gx_decoded(uint32_t ticket);
    bool disc_loading() const;
    bool disc_busy() const;
    void state(StateIo& io, const std::shared_ptr<StateShot>& shot);  // call reset() before loading
    void reset();  // power-on register state; keeps the card, controller, disc and sinks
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
    uint64_t timebase_offset = 0;  // after a save state is loaded, the time base goes on from there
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
void log_async_start();  // from here on a background thread does the SD writes
void log_flush();        // write everything pending now (exit and fatal paths)
// Display refresh times, so the emulated video interrupt can follow the screen.
// Renderer: how full the display queue is after a frame (1 full, 0 good, -1 thin).
void display_level(int level, uint64_t ns);
void display_movie(uint64_t ns);                         // a movie frame was decoded: keep the original rate
uint64_t display_next_vi(uint64_t at, uint64_t period);  // guest thread: next video interrupt after `at`
void log_crash_dump();                                   // lock-free flush for the crash handler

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
/// Save states: the guest threads that can still run, and the same threads again.
/// False if one of them was interrupted at a point that cannot be described.
struct SavedThread {
    fepor::Context context;
    uint32_t entry = 0;  // of the thread
    uint32_t last_save = 0;
    bool has_last_save = false, running = false, after_irq = false;
    uint32_t parked = 0;  // its OSContext, unless it is the running one
};
bool sched_export(std::vector<SavedThread>& out);
/// Replaces all threads and enters the running one. body(thread, context) runs on a new
/// host stack once that thread gets its turn, and does not return.
[[noreturn]] void sched_import(const std::vector<SavedThread>& threads,
                               void (*body)(const SavedThread&, fepor::Context*));
void sched_set_entry(uint32_t entry);  // of the current thread
void sched_serve_boot();
bool sched_unwinding();
std::jmp_buf* sched_set_catcher(std::jmp_buf* to);  // of the running thread; gives the one before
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
// Run a generated function; true when the host stack was unwound (fepor::unwind).
bool hle_run(fepor::HostFn f, fepor::Context* c);
// Soft reset. guest_run() runs the game from its entry point and starts it
// again whenever the game calls OSResetSystem; reboot reloads RAM and returns the
// entry point (0: failed). request_soft_reset() presses the console's reset
// button: the game itself then stops its sound and picture and resets, waiting
// for a save in progress. Any thread.
void guest_run(uint32_t entry, uint32_t (*reboot)());
void resume_saved(const SavedThread& thread, fepor::Context* context);  // body for sched_import()
[[noreturn]] void guest_leave_for_state();  // guest thread: give everything up and load a state (state.cpp)
void request_soft_reset();
void hle_dump_log();

}  // namespace fepor::rt
