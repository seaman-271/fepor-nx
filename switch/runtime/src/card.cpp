// SPDX-License-Identifier: GPL-2.0-or-later
// GameCube memory card on an EXI channel: the card's command protocol over a raw image file
// (card.rs). The image is Dolphin's raw format: the card contents byte for byte, no header,
// size = megabits * 131072. The command set and status behaviour follow Dolphin's EXI memory
// card device (GPL-2.0-or-later) so saves made here load in Dolphin and the other way round.
// V37: the card can also be a folder of .gci files, one per save (Dolphin's "GCI folder"): the
// image is put together from them at start, and changed saves are written back as .gci files.
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "fepor/rt.h"

namespace fepor::rt {
namespace {

constexpr uint8_t STATUS_BUSY = 0x80;
constexpr uint8_t STATUS_UNLOCKED = 0x40;
constexpr uint8_t STATUS_ERASE_ERROR = 0x10;
constexpr uint8_t STATUS_PROGRAM_ERROR = 0x08;
constexpr uint8_t STATUS_READY = 0x01;

// Bytes per megabit of card capacity.
constexpr size_t kMbit = 1024 * 8 * 16;
// Erase unit (one card block).
constexpr size_t kBlock = 0x2000;

namespace cmd {
constexpr uint8_t NINTENDO_ID = 0x00;
constexpr uint8_t READ_ARRAY = 0x52;
constexpr uint8_t SET_INTERRUPT = 0x81;
constexpr uint8_t READ_STATUS = 0x83;
constexpr uint8_t READ_ID = 0x85;
constexpr uint8_t CLEAR_STATUS = 0x89;
constexpr uint8_t SECTOR_ERASE = 0xF1;
constexpr uint8_t PAGE_PROGRAM = 0xF2;
constexpr uint8_t CHIP_ERASE = 0xF4;
}  // namespace cmd

// ---- Card file system (V37), all big-endian: header, directory, directory copy,
// block map, block map copy, then the saves. A .gci file is a 64-byte directory
// entry followed by the save's blocks.
constexpr size_t kEntry = 0x40, kEntries = 127, kFirstData = 5;
constexpr size_t kEntryFirst = 0x36, kEntryBlocks = 0x38;

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
void put16(uint8_t* p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

// Sum of the 16-bit words and of their complements; 0xFFFF is stored as 0.
std::array<uint8_t, 4> checksum(const uint8_t* p, size_t n) {
    uint16_t a = 0, b = 0;
    for (size_t i = 0; i < n; i += 2) {
        a = (uint16_t)(a + be16(p + i));
        b = (uint16_t)(b + (uint16_t)~be16(p + i));
    }
    std::array<uint8_t, 4> out;
    put16(out.data(), a == 0xFFFF ? 0 : a);
    put16(out.data() + 2, b == 0xFFFF ? 0 : b);
    return out;
}
bool sum_ok(const uint8_t* p, size_t n, const uint8_t* stored) {
    return std::memcmp(checksum(p, n).data(), stored, 4) == 0;
}
void seal_directory(uint8_t* d) { std::memcpy(d + 0x1FFC, checksum(d, 0x1FFC).data(), 4); }
void seal_map(uint8_t* m) { std::memcpy(m, checksum(m + 4, 0x1FFC).data(), 4); }

// The current one of two copies: valid, with the higher update counter. Null: neither is valid.
const uint8_t* newest(const uint8_t* a, bool a_ok, const uint8_t* b, bool b_ok, size_t counter) {
    if (!a_ok || !b_ok) return a_ok ? a : b_ok ? b : nullptr;
    return (int16_t)be16(b + counter) > (int16_t)be16(a + counter) ? b : a;
}
const uint8_t* current_directory(const std::vector<uint8_t>& card) {
    const uint8_t *a = card.data() + kBlock, *b = a + kBlock;
    return newest(a, sum_ok(a, 0x1FFC, a + 0x1FFC), b, sum_ok(b, 0x1FFC, b + 0x1FFC), 0x1FFA);
}
const uint8_t* current_map(const std::vector<uint8_t>& card) {
    const uint8_t *a = card.data() + 3 * kBlock, *b = a + kBlock;
    return newest(a, sum_ok(a + 4, 0x1FFC, a), b, sum_ok(b + 4, 0x1FFC, b), 4);
}

std::vector<uint8_t> blank_card(size_t mbit) {
    std::vector<uint8_t> card(mbit * kMbit, 0xFF);
    uint8_t* h = card.data();
    static constexpr uint8_t kSerial[20] = {'F', 'E', 'P', 'o', 'R', '-', 'n', 'x', 0x47, 0x43, 0x49, 0x31};
    std::memset(h, 0, 0x26);
    std::memcpy(h, kSerial, sizeof kSerial);
    h[0x1C] = 0x80;
    put16(h + 0x22, (unsigned)mbit);
    std::memcpy(h + 0x1FC, checksum(h, 0x1FC).data(), 4);
    for (unsigned copy = 0; copy < 2; copy++) {
        uint8_t* dir = h + (1 + copy) * kBlock;
        put16(dir + 0x1FFA, copy);
        seal_directory(dir);
        uint8_t* map = h + (3 + copy) * kBlock;
        std::memset(map, 0, kBlock);
        put16(map + 4, copy);
        put16(map + 6, (unsigned)(card.size() / kBlock - kFirstData));
        put16(map + 8, kFirstData - 1);
        seal_map(map);
    }
    return card;
}

// Append one save to a card made by blank_card(). False: no room, or a save of that name exists.
bool add_save(std::vector<uint8_t>& card, const std::vector<uint8_t>& gci) {
    uint8_t* c = card.data();
    const unsigned n = be16(gci.data() + kEntryBlocks);
    const unsigned freeBlocks = be16(c + 3 * kBlock + 6), first = be16(c + 3 * kBlock + 8) + 1u;
    size_t slot = 0;
    for (;; slot++) {
        if (slot == kEntries) return false;
        const uint8_t* e = c + kBlock + slot * kEntry;
        if (be16(e) == 0xFFFF && be16(e + 2) == 0xFFFF) break;
        if (!std::memcmp(e, gci.data(), 6) && !std::memcmp(e + 8, gci.data() + 8, 32)) return false;
    }
    if (n > freeBlocks) return false;
    std::memcpy(c + first * kBlock, gci.data() + kEntry, n * kBlock);
    for (unsigned copy = 0; copy < 2; copy++) {
        uint8_t* dir = c + (1 + copy) * kBlock;
        std::memcpy(dir + slot * kEntry, gci.data(), kEntry);
        put16(dir + slot * kEntry + kEntryFirst, first);
        seal_directory(dir);
        uint8_t* map = c + (3 + copy) * kBlock;
        for (unsigned i = 0; i < n; i++) put16(map + (first + i) * 2, i + 1 < n ? first + i + 1 : 0xFFFF);
        put16(map + 6, freeBlocks - n);
        put16(map + 8, first + n - 1);
        seal_map(map);
    }
    return true;
}

// A directory entry and its blocks as a .gci file. Empty: the block chain is broken.
std::vector<uint8_t> extract_save(const std::vector<uint8_t>& card, const uint8_t* entry, const uint8_t* map) {
    const size_t total = card.size() / kBlock, n = be16(entry + kEntryBlocks);
    std::vector<uint8_t> out(entry, entry + kEntry);
    size_t b = be16(entry + kEntryFirst);
    for (size_t i = 0; i < n; i++) {
        if (b < kFirstData || b >= total) return {};
        out.insert(out.end(), card.begin() + (ptrdiff_t)(b * kBlock), card.begin() + (ptrdiff_t)((b + 1) * kBlock));
        b = be16(map + b * 2);
    }
    if (n == 0 || b != 0xFFFF) return {};
    return out;
}

bool same_save(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {  // where it sits does not matter
    return a.size() == b.size() && !std::memcmp(a.data(), b.data(), kEntryFirst) &&
           !std::memcmp(a.data() + kEntryBlocks, b.data() + kEntryBlocks, a.size() - kEntryBlocks);
}

// Dolphin's file name: maker, game, save name; characters a file system may refuse as __xx__.
std::string gci_name(const uint8_t* e) {
    std::string s((const char*)e + 4, 2);
    s += '-';
    s.append((const char*)e, 4);
    s += '-';
    for (size_t i = 8; i < 40 && e[i]; i++) s += (char)e[i];
    std::string out;
    for (const char ch : s) {
        const uint8_t u = (uint8_t)ch;
        if (u < 0x20 || u > 0x7E || std::strchr("\"*/:<>?\\|", ch)) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "__%02x__", u);
            out += hex;
        } else {
            out += ch;
        }
    }
    return out + ".gci";
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t chunk[16384];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0 && out.size() < (size_t)128 * kMbit)
        out.insert(out.end(), chunk, chunk + n);
    const bool good = !std::ferror(f);
    std::fclose(f);
    return good;
}

// The old file stays until the new one is complete. SD cards cannot rename over a file.
bool replace_file(const std::string& path, const std::vector<uint8_t>& data) {
    const std::string tmp = path + ".tmp", bak = path + ".bak";
    errno = 0;
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool wrote = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    if ((std::fclose(f) != 0) | !wrote) return false;
    std::remove(bak.c_str());
    const bool had = std::rename(path.c_str(), bak.c_str()) == 0;
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (had) std::rename(bak.c_str(), path.c_str());
        return false;
    }
    if (had) std::remove(bak.c_str());
    return true;
}

struct SaveFile {
    std::string path;
    std::vector<uint8_t> gci;  // as in the file
};

}  // namespace

struct MemCard::Impl {
    FILE* file = nullptr;          // raw image
    std::string folder;            // or a folder of .gci files
    std::vector<SaveFile> saves;   // writer thread, once running
    std::vector<uint8_t> data;
    uint8_t status = STATUS_BUSY | STATUS_UNLOCKED | STATUS_READY;
    uint8_t interrupt_switch = 0;
    bool interrupt_set = false;
    uint8_t command = cmd::NINTENDO_ID;
    uint32_t position = 0;
    uint32_t address = 0;
    uint8_t buffer[128] = {};

    // V30: write-behind. The game programs the card in 128-byte pages, and every
    // page was one flushed SD write on the guest thread, which also mixes the
    // sound: saving stuttered. Changed blocks are now marked and a thread writes
    // them, grouped, once the card has been quiet for kQuiet (at most kLongest
    // after the first change). card_flush() waits for it on every exit path.
    static constexpr auto kQuiet = std::chrono::milliseconds(100);
    static constexpr auto kLongest = std::chrono::milliseconds(500);
    static constexpr size_t kSystemBlocks = 5;  // header, directory and block map with their copies
    std::thread writer;
    std::mutex mu;  // data (writes), dirty and the fields below
    std::condition_variable cv, idle_cv;
    std::vector<uint8_t> dirty;
    size_t dirty_count = 0;
    std::chrono::steady_clock::time_point first_change, last_change;
    bool stop = false, urgent = false, writing = false, failed = false;

    ~Impl() {
        flush();
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv.notify_all();
        if (writer.joinable()) writer.join();
        Impl* self = this;
        current.compare_exchange_strong(self, nullptr);
        if (file) std::fclose(file);
    }

    static inline std::atomic<Impl*> current{nullptr};

    void start_writer() {
        dirty.assign((data.size() + kBlock - 1) / kBlock, 0);
        writer = std::thread([this] { writer_loop(); });
        current.store(this);
    }

    // Wait until everything changed so far is in the file (or a write failed).
    void flush() {
        std::unique_lock<std::mutex> lk(mu);
        if (!writer.joinable()) return;
        urgent = true;
        cv.notify_all();
        idle_cv.wait_for(lk, std::chrono::seconds(5), [&] { return (dirty_count == 0 && !writing) || failed; });
        urgent = false;
    }

    void writer_loop() {
        pin_thread("card writer", 1, -1);
        std::vector<uint8_t> copy;
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return stop || dirty_count != 0; });
            if (dirty_count == 0) return;  // stopping, nothing left
            while (!stop && !urgent) {
                // A .gci is written whole: wait for the game to finish the save.
                const auto due = file ? std::min(last_change + kQuiet, first_change + kLongest)
                                      : std::min(last_change + 2 * kQuiet, first_change + 10 * kLongest);
                if (std::chrono::steady_clock::now() >= due) break;
                cv.wait_until(lk, due);
            }
            writing = true;
            // Save data first, directory and block map last: an interrupted write
            // must not leave a directory that points at missing data.
            bool good = file ? write_range(lk, copy, kSystemBlocks, dirty.size()) : write_saves(lk, copy);
            if (good && file) good = write_range(lk, copy, 0, std::min(kSystemBlocks, dirty.size()));
            writing = false;
            if (!good) {
                if (!failed) log_printf("card: writing the save file failed (errno %d); will retry\n", errno);
                failed = true;
                idle_cv.notify_all();
                if (stop) return;
                cv.wait_for(lk, std::chrono::seconds(1), [&] { return stop; });
                if (stop) return;
                continue;
            }
            failed = false;
            if (dirty_count == 0) idle_cv.notify_all();
            else first_change = last_change;
        }
    }

    // Write the dirty blocks in [from, to), joining neighbours. mu is released
    // during file access; a block changed meanwhile is marked dirty again.
    bool write_range(std::unique_lock<std::mutex>& lk, std::vector<uint8_t>& copy, size_t from, size_t to) {
        for (size_t b = from; b < to;) {
            if (!dirty[b]) {
                ++b;
                continue;
            }
            size_t e = b;
            while (e < to && dirty[e] && e - b < 16) dirty[e++] = 0;
            dirty_count -= e - b;
            const size_t at = b * kBlock, len = std::min(e * kBlock, data.size()) - at;
            copy.assign(data.begin() + (ptrdiff_t)at, data.begin() + (ptrdiff_t)(at + len));
            lk.unlock();
            errno = 0;
            const bool good = std::fseek(file, (long)at, SEEK_SET) == 0 &&
                              std::fwrite(copy.data(), 1, len, file) == len && std::fflush(file) == 0;
            lk.lock();
            if (!good) {
                std::clearerr(file);
                for (size_t i = b; i < e; i++) mark(i);
                return false;
            }
            b = e;
        }
        return true;
    }

    // V37: write every save that differs from its file. mu is released during file access.
    bool write_saves(std::unique_lock<std::mutex>& lk, std::vector<uint8_t>& copy) {
        copy = data;
        std::fill(dirty.begin(), dirty.end(), 0);
        dirty_count = 0;
        lk.unlock();
        bool good = true;
        const uint8_t *dir = current_directory(copy), *map = current_map(copy);
        if (dir && map) {  // otherwise the card is being formatted: more writes follow
            std::vector<SaveFile> now;
            for (size_t i = 0; i < kEntries; i++) {
                const uint8_t* e = dir + i * kEntry;
                if (be16(e) == 0xFFFF && be16(e + 2) == 0xFFFF) continue;
                auto old = std::find_if(saves.begin(), saves.end(), [&](const SaveFile& s) {
                    return !s.gci.empty() && !std::memcmp(s.gci.data(), e, 6) &&
                           !std::memcmp(s.gci.data() + 8, e + 8, 32);
                });
                SaveFile s{old != saves.end() ? old->path : folder + "/" + gci_name(e), extract_save(copy, e, map)};
                if (s.gci.empty()) {  // not finished yet: leave the file as it is
                    if (old == saves.end()) continue;
                    s.gci = old->gci;
                } else if (old == saves.end() || !same_save(s.gci, old->gci)) {
                    if (replace_file(s.path, s.gci)) {
                        log_printf("card: saved %s\n", s.path.c_str());
                    } else {
                        good = false;
                        if (old == saves.end()) continue;
                        s.gci = old->gci;  // still differs, so the next try writes it
                    }
                }
                if (old != saves.end()) old->gci.clear();
                now.push_back(std::move(s));
            }
            for (const SaveFile& s : saves) {  // deleted in the game: keep the file under another name
                if (s.gci.empty()) continue;
                const std::string gone = s.path + ".deleted";
                std::remove(gone.c_str());
                std::rename(s.path.c_str(), gone.c_str());
                log_printf("card: deleted in the game, kept as %s\n", gone.c_str());
            }
            saves = std::move(now);
        }
        lk.lock();
        if (!good) mark(0);
        return good;
    }

    void mark(size_t block) {
        if (dirty[block]) return;
        dirty[block] = 1;
        ++dirty_count;
    }

    size_t mask() const { return data.size() - 1; }

    // Mark a changed range for the writer (mu held).
    void persist(size_t from, size_t len) {
        if ((!file && folder.empty()) || len == 0) return;
        last_change = std::chrono::steady_clock::now();
        const bool wake = dirty_count == 0;
        if (wake) first_change = last_change;
        for (size_t b = from / kBlock; b <= (from + len - 1) / kBlock; b++) mark(b);
        if (wake) cv.notify_all();
    }

    void read_at(size_t addr, uint8_t* out, size_t out_len) const {
        const size_t m = mask();
        for (size_t i = 0; i < out_len; i++) out[i] = data[(addr + i) & m];
    }

    void write_at(size_t addr, const uint8_t* bytes, size_t n) {
        const size_t total = data.size();
        size_t count = n < total ? n : total;
        const size_t m = mask();
        std::lock_guard<std::mutex> lk(mu);
        for (size_t i = 0; i < count; i++) {
            const size_t a = (addr + i) & m;
            data[a] &= bytes[i];
        }
        const size_t start = addr & m;
        const size_t len = count < total - start ? count : total - start;
        persist(start, len);
    }

    void clear_block(size_t addr) {
        const size_t start = addr & ~(kBlock - 1) & mask();
        std::lock_guard<std::mutex> lk(mu);
        std::memset(data.data() + start, 0xFF, kBlock);
        persist(start, kBlock);
    }

    void command_done() {
        status |= STATUS_READY;
        status &= (uint8_t)~STATUS_BUSY;
        interrupt_set = true;
    }

    uint32_t card_id() const { return (uint32_t)(data.size() / kMbit); }
};

std::array<uint8_t, 20> MemCard::header() const {
    std::array<uint8_t, 20> h{};
    if (impl_ && impl_->data.size() >= 20) std::memcpy(h.data(), impl_->data.data(), 20);
    return h;
}

MemCard::MemCard() = default;
MemCard::~MemCard() = default;
MemCard::MemCard(MemCard&&) noexcept = default;
MemCard& MemCard::operator=(MemCard&&) noexcept = default;

bool MemCard::open(const std::string& path, size_t default_mbit, std::string* err) {
    auto im = std::make_unique<Impl>();
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) f = std::fopen(path.c_str(), "w+b");
    if (!f) {
        if (err) *err = path + ": cannot open: " + std::strerror(errno);
        return false;
    }
    std::vector<uint8_t> data;
    uint8_t chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0) data.insert(data.end(), chunk, chunk + n);
    if (std::ferror(f)) {
        if (err) *err = path + ": read error";
        std::fclose(f);
        return false;
    }
    if (data.empty()) {
        if (default_mbit < 4 || default_mbit > 128) {
            if (err) *err = path + ": bad default card size " + std::to_string(default_mbit) + " Mbit";
            std::fclose(f);
            return false;
        }
        data.assign(default_mbit * kMbit, 0xFF);
        if (std::fseek(f, 0, SEEK_SET) != 0 || std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
            if (err) *err = path + ": cannot write blank card";
            std::fclose(f);
            return false;
        }
        std::fflush(f);
    } else if (data.size() % kMbit != 0 || data.size() / kMbit < 4 || data.size() / kMbit > 128) {
        if (err) {
            *err = path + ": not a raw memory card image (" + std::to_string(data.size()) + " bytes)";
        }
        std::fclose(f);
        return false;
    }
    im->file = f;
    im->data = std::move(data);
    im->start_writer();
    impl_ = std::move(im);
    return true;
}

bool MemCard::open_folder(const std::string& dir, const char* game, std::string* err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::vector<std::string> paths;
    std::vector<uint8_t> gci;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name.starts_with("._")) continue;  // macOS metadata
        // A replacement was cut short between the two renames: take the old file back.
        if (name.ends_with(".gci.bak")) {
            name.resize(name.size() - 4);
            const std::string path = dir + "/" + name;
            std::error_code none;
            if (fs::exists(path, none) || std::rename((path + ".bak").c_str(), path.c_str()) != 0) continue;
        }
        std::string ext = name.size() > 4 ? name.substr(name.size() - 4) : "";
        for (char& ch : ext) ch = (char)std::tolower((unsigned char)ch);
        if (ext == ".gci") paths.push_back(dir + "/" + name);
    }
    if (ec) {
        if (err) *err = dir + ": " + ec.message();
        return false;
    }
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());

    auto im = std::make_unique<Impl>();
    im->folder = dir;
    im->data = blank_card(16);  // 251 blocks
    for (const std::string& path : paths) {
        const char* why = nullptr;
        if (!read_file(path, gci)) why = "cannot be read";
        else if (gci.size() < kEntry + kBlock || gci.size() != kEntry + be16(gci.data() + kEntryBlocks) * kBlock)
            why = "is not a GCI file";
        else if (std::memcmp(gci.data(), game, 4) != 0) why = "belongs to another game or region";
        else if (!add_save(im->data, gci)) why = "does not fit, or is there twice";
        log_printf("card: %s %s\n", path.c_str(), why ? why : "loaded");
        if (!why) im->saves.push_back({path, gci});
    }
    im->start_writer();
    impl_ = std::move(im);
    return true;
}

bool MemCard::create_blank(size_t mbit, std::string* err) {
    if (mbit < 4 || mbit > 128) {
        if (err) *err = "bad card size " + std::to_string(mbit) + " Mbit";
        return false;
    }
    auto im = std::make_unique<Impl>();
    im->data.assign(mbit * kMbit, 0xFF);
    impl_ = std::move(im);
    return true;
}

void card_flush() {
    if (MemCard::Impl* im = MemCard::Impl::current.load()) im->flush();
}

bool MemCard::valid() const {
    return impl_ && !impl_->data.empty();
}

uint32_t MemCard::card_id() const {
    return impl_ ? impl_->card_id() : 0;
}

bool MemCard::interrupt_pending() const {
    return impl_ && impl_->interrupt_switch != 0 && impl_->interrupt_set;
}

void MemCard::set_cs(bool selected) {
    if (!impl_) return;
    Impl& im = *impl_;
    if (selected) {
        im.position = 0;
        return;
    }
    switch (im.command) {
        case cmd::SECTOR_ERASE:
            if (im.position > 2) {
                const size_t a = (size_t)im.address & im.mask();
                im.clear_block(a);
                im.command_done();
            }
            break;
        case cmd::CHIP_ERASE:
            if (im.position > 2) {
                std::lock_guard<std::mutex> lk(im.mu);
                std::memset(im.data.data(), 0xFF, im.data.size());
                im.persist(0, im.data.size());
                im.status &= (uint8_t)~STATUS_BUSY;
            }
            break;
        case cmd::PAGE_PROGRAM:
            if (im.position >= 5) {
                // Bytes clocked in one at a time (the SDK normally uses DMA, which writes directly).
                const size_t count = (size_t)im.position - 5;
                size_t addr = (size_t)im.address;
                for (size_t i = 0; i < count; i++) {
                    const uint8_t b = im.buffer[i & 127];
                    im.write_at(addr, &b, 1);
                    addr = (addr & ~(size_t)0x1FF) | ((addr + 1) & 0x1FF);
                }
                im.address = (uint32_t)addr;
                im.command_done();
            }
            break;
        default:
            break;
    }
}

uint8_t MemCard::transfer_byte(uint8_t byte) {
    if (!impl_) return 0xFF;
    Impl& im = *impl_;
    if (im.position == 0) {
        im.command = byte;
        byte = 0xFF;
        if (im.command == cmd::CLEAR_STATUS) {
            im.status &= (uint8_t)~(STATUS_PROGRAM_ERROR | STATUS_ERASE_ERROR);
            im.status |= STATUS_READY;
            im.interrupt_set = false;
            im.position = 0;
            return 0xFF;
        }
    } else {
        switch (im.command) {
            case cmd::NINTENDO_ID:
                byte = im.position == 1 ? 0x80
                                        : (uint8_t)(im.card_id() >> (24 - (((im.position - 2) & 3) * 8)));
                break;
            case cmd::READ_ARRAY: {
                switch (im.position) {
                    case 1:
                        im.address = (uint32_t)byte << 17;
                        byte = 0xFF;
                        break;
                    case 2:
                        im.address |= (uint32_t)byte << 9;
                        break;
                    case 3:
                        im.address |= ((uint32_t)(byte & 3)) << 7;
                        break;
                    case 4:
                        im.address |= (uint32_t)(byte & 0x7F);
                        break;
                    default:
                        break;
                }
                if (im.position > 1) {
                    uint8_t b = 0;
                    im.read_at(im.address, &b, 1);
                    byte = b;
                    if (im.position >= 9) {
                        im.address = (im.address & ~0x1FFu) | ((im.address + 1) & 0x1FFu);
                    }
                }
                break;
            }
            case cmd::READ_STATUS:
                byte = im.status;
                break;
            case cmd::READ_ID: {
                const uint16_t id = 0xC221u;
                if (im.position == 1) {
                    byte = (uint8_t)(id >> 8);
                } else if (im.position & 1) {
                    byte = (uint8_t)id;
                } else {
                    byte = (uint8_t)(id >> 8);
                }
                break;
            }
            case cmd::SECTOR_ERASE:
                if (im.position == 1) {
                    im.address = (uint32_t)byte << 17;
                } else if (im.position == 2) {
                    im.address |= (uint32_t)byte << 9;
                }
                byte = 0xFF;
                break;
            case cmd::SET_INTERRUPT:
                if (im.position == 1) im.interrupt_switch = byte;
                byte = 0xFF;
                break;
            case cmd::CHIP_ERASE:
                byte = 0xFF;
                break;
            case cmd::PAGE_PROGRAM:
                switch (im.position) {
                    case 1:
                        im.address = (uint32_t)byte << 17;
                        break;
                    case 2:
                        im.address |= (uint32_t)byte << 9;
                        break;
                    case 3:
                        im.address |= ((uint32_t)(byte & 3)) << 7;
                        break;
                    case 4:
                        im.address |= (uint32_t)(byte & 0x7F);
                        break;
                    default:
                        break;
                }
                if (im.position >= 5) im.buffer[(im.position - 5) & 0x7F] = byte;
                byte = 0xFF;
                break;
            default:
                byte = 0xFF;
                break;
        }
    }
    im.position += 1;
    return byte;
}

std::vector<uint8_t> MemCard::dma_read(size_t len) {
    std::vector<uint8_t> out(len, 0);
    if (impl_ && !impl_->data.empty()) impl_->read_at(impl_->address, out.data(), len);
    return out;
}

void MemCard::dma_write(const uint8_t* bytes, size_t len) {
    if (impl_ && !impl_->data.empty()) impl_->write_at(impl_->address, bytes, len);
}

}  // namespace fepor::rt
