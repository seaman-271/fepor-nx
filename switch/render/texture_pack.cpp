// SPDX-License-Identifier: GPL-2.0-or-later
#include "texture_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <new>
#include <strings.h>
#include <sys/stat.h>
#ifdef __SWITCH__
#include <malloc.h>
#endif

#include "fepor/rt.h"
#include "frame_queue.h"
#include "button_pictures.h"
#include "png_image.h"
#include "sprite_layout.h"

#ifdef __SWITCH__
extern "C" char *fake_heap_start, *fake_heap_end;
#endif

namespace fepor_nx {

using fepor::rt::log_printf;

namespace {

constexpr uint32_t kMaxSide = 8192;
constexpr size_t kMaxFile = 256u << 20;
constexpr size_t kKeepFree = 384u << 20;  // for the rest of the program

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

bool has_ending(const std::string& name, const char* ending) {
    return name.size() > 4 && !::strcasecmp(name.c_str() + name.size() - 4, ending);
}
bool is_png(const std::string& name) { return has_ending(name, ".png"); }

uint64_t rotate(uint64_t v, int bits) { return v << bits | v >> (64 - bits); }

template <class T>
T read(const uint8_t* p) {  // both the Switch and the PC are little-endian
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

// XXH64 with seed 0 (https://github.com/Cyan4973/xxHash, doc/xxhash_spec.md).
uint64_t xxh64(const uint8_t* p, size_t size) {
    constexpr uint64_t p1 = 0x9E3779B185EBCA87u, p2 = 0xC2B2AE3D27D4EB4Fu, p3 = 0x165667B19E3779F9u,
                       p4 = 0x85EBCA77C2B2AE63u, p5 = 0x27D4EB2F165667C5u;
    const auto round = [](uint64_t acc, uint64_t v) { return rotate(acc + v * p2, 31) * p1; };
    const uint8_t* const end = p + size;
    uint64_t h = p5;
    if (size >= 32) {
        uint64_t lane[4] = {p1 + p2, p2, 0, 0 - p1};
        for (; end - p >= 32; p += 32)
            for (int i = 0; i < 4; i++) lane[i] = round(lane[i], read<uint64_t>(p + 8 * i));
        h = rotate(lane[0], 1) + rotate(lane[1], 7) + rotate(lane[2], 12) + rotate(lane[3], 18);
        for (const uint64_t v : lane) h = (h ^ round(0, v)) * p1 + p4;
    }
    h += size;
    for (; end - p >= 8; p += 8) h = rotate(h ^ round(0, read<uint64_t>(p)), 27) * p1 + p4;
    if (end - p >= 4) {
        h = rotate(h ^ read<uint32_t>(p) * p1, 23) * p2 + p3;
        p += 4;
    }
    for (; p < end; p++) h = rotate(h ^ *p * p5, 11) * p1;
    h = (h ^ h >> 33) * p2;
    h = (h ^ h >> 29) * p3;
    return h ^ h >> 32;
}

// Dolphin hashes only the part of a palette that the texture uses.
bool palette_hash(uint8_t format, const uint8_t* data, size_t size, const uint8_t* palette, size_t paletteSize,
                  uint64_t& hash) {
    uint32_t low = 0xFFFF, high = 0;
    const auto use = [&](uint32_t v) {
        low = std::min(low, v);
        high = std::max(high, v);
    };
    if (format == kGxC4) {
        for (size_t i = 0; i < size; i++) use(data[i] & 15), use(data[i] >> 4);
    } else if (format == kGxC8) {
        for (size_t i = 0; i < size; i++) use(data[i]);
    } else {
        for (size_t i = 0; i + 1 < size; i += 2) use((data[i] << 8 | data[i + 1]) & 0x3FFF);
    }
    if (low > high || !palette || size_t(high) * 2 + 2 > paletteSize) return false;
    hash = xxh64(palette + size_t(low) * 2, size_t(high + 1 - low) * 2);
    return true;
}

}  // namespace

size_t free_memory() {
#ifdef __SWITCH__
    const struct mallinfo info = ::mallinfo();
    const size_t heap = size_t(fake_heap_end - fake_heap_start), used = size_t(info.uordblks);
    return heap > used ? heap - used : 0;
#else
    return size_t(2) << 30;
#endif
}

const char* PackImage::parse(std::unique_ptr<uint8_t[]> file, size_t size) {
    const uint8_t* p = file.get();
    if (size < 128 || std::memcmp(p, "DDS ", 4) || le32(p + 4) != 124) return "not a .dds file";
    const uint32_t height = le32(p + 12), width = le32(p + 16), flags = le32(p + 80);
    const uint32_t bits = le32(p + 88), red = le32(p + 92), blue = le32(p + 100), alpha = le32(p + 104);
    if (!width || !height || width > kMaxSide || height > kMaxSide) return "wider or higher than 8192";
    size_t at = 128;
    const auto is = [&](const char* name) { return !std::memcmp(p + 84, name, 4); };
    bool swap = false, opaque = false;  // blue first; no alpha
    uint32_t pixel = 4;
    if (flags & 4) {  // a four letter code
        if (is("DXT1")) format = Format::Bc1;
        else if (is("DXT2") || is("DXT3")) format = Format::Bc2;
        else if (is("DXT4") || is("DXT5")) format = Format::Bc3;
        else if (is("DX10") && size >= 148) {
            at = 148;
            const uint32_t dxgi = le32(p + 128);
            if (within(dxgi, 70, 72)) format = Format::Bc1;
            else if (within(dxgi, 73, 75)) format = Format::Bc2;
            else if (within(dxgi, 76, 78)) format = Format::Bc3;
            else if (within(dxgi, 97, 99)) format = Format::Bc7;
            else if (within(dxgi, 27, 29)) format = Format::Rgba8;
            else if (dxgi == 87 || dxgi == 90 || dxgi == 91) swap = true;
            else if (dxgi == 88 || dxgi == 92 || dxgi == 93) swap = opaque = true;
            else return "in a format that is not supported (use BC1, BC2, BC3, BC7 or RGBA8)";
        } else {
            return "in a format that is not supported (use BC1, BC2, BC3, BC7 or RGBA8)";
        }
    } else if ((flags & 0x40) && (bits == 32 || bits == 24)) {
        if (red == 0xFF0000u && blue == 0xFFu) swap = true;
        else if (red != 0xFFu || blue != 0xFF0000u) return "in a format that is not supported (use RGBA8)";
        opaque = bits == 24 || !(flags & 1) || !alpha;
        pixel = bits / 8;
    } else {
        return "in a format that is not supported (use BC1, BC2, BC3, BC7 or RGBA8)";
    }

    const uint32_t count = std::clamp(le32(p + 28), 1u, 14u), block = format == Format::Bc1 ? 8 : 16;
    levels.clear();
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t w = std::max(width >> i, 1u), h = std::max(height >> i, 1u);
        const size_t length = format == Format::Rgba8 ? size_t(w) * h * pixel
                                                      : size_t((w + 3) / 4) * ((h + 3) / 4) * block;
        if (length > size - at) break;
        levels.push_back(Level{w, h, at, length});
        at += length;
        if (w == 1 && h == 1) break;
    }
    if (levels.empty()) return "too short";
    data = std::move(file);
    bytes = size;
    if (format != Format::Rgba8 || (pixel == 4 && !swap && !opaque)) return nullptr;

    // Bring the pixels into the order of the others.
    size_t total = 0;
    for (const Level& level : levels) total += size_t(level.width) * level.height * 4;
    std::unique_ptr<uint8_t[]> pixels(new (std::nothrow) uint8_t[total]);
    if (!pixels) return "too large for the free memory";
    uint8_t* to = pixels.get();
    for (Level& level : levels) {
        const uint8_t* from = data.get() + level.offset;
        const size_t n = size_t(level.width) * level.height;
        level.offset = size_t(to - pixels.get());
        level.bytes = n * 4;
        for (size_t i = 0; i < n; i++, from += pixel, to += 4) {
            to[0] = from[swap ? 2 : 0];
            to[1] = from[1];
            to[2] = from[swap ? 0 : 2];
            to[3] = opaque ? 255 : from[3];
        }
    }
    data = std::move(pixels);
    bytes = total;
    return nullptr;
}

const char* PackImage::parse_png(const uint8_t* file, size_t size) {
    PngImage png;
    uint32_t width, height;
    if (!png_size(file, size, width, height)) return "not a .png file";
    if (width > kMaxSide || height > kMaxSide) return "wider or higher than 8192";
    if (free_memory() < size_t(width) * height * 8 + kKeepFree / 2) return "too large for the free memory";
    if (const char* problem = png_read(file, size, kMaxSide, smaller_bytes(width, height), png)) return problem;
    make_levels(std::move(png.rgba), width, height);
    return nullptr;
}

size_t PackImage::smaller_bytes(uint32_t width, uint32_t height) {
    size_t bytes = 0;
    while (width > 1 || height > 1) {
        width = std::max(width / 2, 1u), height = std::max(height / 2, 1u);
        bytes += size_t(width) * height * 4;
    }
    return bytes;
}

// Clear pixels often hide a colour nobody was meant to see, such as white. Between texels the
// filter mixes it in and shows a line, so those beside visible ones take over their colour.
static void hide_clear_pixels(uint8_t* rgba, uint32_t width, uint32_t height) {
    const size_t row = size_t(width) * 4;
    for (uint32_t y = 0; y < height; y++) {
        uint8_t* p = rgba + y * row;
        for (uint32_t x = 0; x < width; x++, p += 4) {
            if (p[3]) continue;
            uint32_t sum[3] = {}, alpha = 0;
            for (int dy = y ? -1 : 0; dy <= (y + 1 < height ? 1 : 0); dy++)
                for (int dx = x ? -1 : 0; dx <= (x + 1 < width ? 1 : 0); dx++) {
                    const uint8_t* q = p + ptrdiff_t(dy) * ptrdiff_t(row) + dx * 4;
                    alpha += q[3];
                    for (int k = 0; k < 3; k++) sum[k] += uint32_t(q[k]) * q[3];
                }
            if (!alpha) continue;
            for (int k = 0; k < 3; k++) p[k] = uint8_t((sum[k] + alpha / 2) / alpha);
        }
    }
}

void PackImage::make_levels(std::unique_ptr<uint8_t[]> rgba, uint32_t width, uint32_t height) {
    data = std::move(rgba);
    format = Format::Rgba8;
    levels.clear();
    bytes = 0;
    for (uint32_t w = width, h = height;; w = std::max(w / 2, 1u), h = std::max(h / 2, 1u)) {
        levels.push_back(Level{w, h, bytes, size_t(w) * h * 4});
        bytes += levels.back().bytes;
        if (w == 1 && h == 1) break;
    }
    hide_clear_pixels(data.get(), width, height);
    for (size_t i = 1; i < levels.size(); i++) {
        const Level &from = levels[i - 1], &to = levels[i];
        uint8_t* p = data.get() + to.offset;
        for (uint32_t y = 0; y < to.height; y++) {
            const uint8_t* row = data.get() + from.offset + size_t(y) * 2 * from.width * 4;
            const size_t down = from.height > 1 ? size_t(from.width) * 4 : 0, right = from.width > 1 ? 4 : 0;
            for (uint32_t x = 0; x < to.width; x++, p += 4, row += 8) {
                // Weighed by alpha, or the hidden colour of clear pixels would show at the edges.
                const uint8_t* four[4] = {row, row + right, row + down, row + down + right};
                uint32_t sum[3] = {}, alpha = 0;
                for (const uint8_t* q : four) {
                    alpha += q[3];
                    for (int k = 0; k < 3; k++) sum[k] += uint32_t(q[k]) * q[3];
                }
                for (int k = 0; k < 3; k++)
                    p[k] = alpha ? uint8_t((sum[k] + alpha / 2) / alpha) : uint8_t((four[0][k] + four[3][k]) / 2);
                p[3] = uint8_t((alpha + 2) / 4);
            }
        }
        hide_clear_pixels(data.get() + to.offset, to.width, to.height);
    }
}

uint64_t texture_hash(const uint8_t* data, size_t size) { return xxh64(data, size); }

TexturePack& texture_pack() {
    static TexturePack pack;
    return pack;
}

bool TexturePack::add_file(const std::string& folder, const std::string& file) {
    // tex1_ 64x64 [m] hash [palette hash] format [arb]
    std::string stem = file.substr(0, file.size() - 4);
    std::vector<std::string> parts;
    for (size_t at = 0; at <= stem.size();) {
        const size_t end = std::min(stem.find('_', at), stem.size());
        parts.push_back(stem.substr(at, end - at));
        at = end + 1;
    }
    if (parts.size() > 2 && parts.back() == "arb") parts.pop_back();
    if (parts.size() > 2 && parts[2] == "m") parts.erase(parts.begin() + 2);
    if (parts[0] != "tex1" || parts.size() < 4 || parts.size() > 5) return false;
    unsigned width = 0, height = 0, format = 0;
    char more;
    if (std::sscanf(parts[1].c_str(), "%ux%u%c", &width, &height, &more) != 2 || !width || !height || width > 1024 ||
        height > 1024 || std::sscanf(parts.back().c_str(), "%u%c", &format, &more) != 1 || format > 14)
        return false;
    const auto hash = [](const std::string& text, uint64_t& v, bool& any) {
        any = text == "$";
        if (any) return true;
        char* end = nullptr;
        v = std::strtoull(text.c_str(), &end, 16);
        return !text.empty() && text.size() <= 16 && !*end;
    };
    Name name;
    name.hasPalette = parts.size() == 5;
    if (!hash(parts[2], name.texture, name.anyTexture)) return false;
    if (name.hasPalette && !hash(parts[3], name.palette, name.anyPalette)) return false;
    if (name.anyTexture && (!name.hasPalette || name.anyPalette)) return false;  // would fit everything
    name.entry = int(entries_.size());
    names_[shape(format, width, height)].push_back(name);
    entries_.push_back(Entry{folder + "/" + file, nullptr});
    return true;
}

void TexturePack::add_folder(const std::string& folder, int depth) {
    DIR* dir = ::opendir(folder.c_str());
    if (!dir) return;
    std::vector<std::string> folders, files;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name[0] == '.') continue;
        bool isFolder = entry->d_type == DT_DIR;
        if (entry->d_type == DT_UNKNOWN) {
            struct stat st{};
            isFolder = ::stat((folder + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        }
        if (isFolder) folders.push_back(name);
        else if (is_png(name) || has_ending(name, ".dds")) files.push_back(name);
    }
    ::closedir(dir);
    // In a fixed order: of two files for one texture, the first counts.
    std::sort(files.begin(), files.end());
    std::sort(folders.begin(), folders.end());
    for (const std::string& name : files) {
        static unsigned reports = 0;
        if (!add_file(folder, name) && reports++ < 8)
            log_printf("textures: %s: the name is not one of Dolphin's\n", name.c_str());
    }
    if (depth < 16)
        for (const std::string& name : folders) add_folder(folder + "/" + name, depth + 1);
}

void TexturePack::open(const char* folder) {
    const uint64_t start = fepor::rt::profile_ns();
    add_folder(folder, 0);
    if (entries_.empty()) return;
    log_printf("textures: %u files found in %u ms\n", files(),
               unsigned((fepor::rt::profile_ns() - start) / 1'000'000));
    thread_ = std::thread([this] {
        fepor::rt::pin_thread("textures", 2, 0x3b);
        run();
    });
}

void TexturePack::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (!thread_.joinable()) return;
    thread_.join();
    report("at the end");
}

int TexturePack::find(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size,
                      const uint8_t* palette, size_t paletteSize) const {
    const auto it = names_.find(shape(format, width, height));
    if (it == names_.end()) return -1;
    const bool indexed = format == kGxC4 || format == kGxC8 || format == kGxC14;
    uint64_t colours = 0;
    if (indexed && !palette_hash(format, data, size, palette, paletteSize, colours)) return -1;
    const uint64_t texture = xxh64(data, size);
    int wildcard = -1;
    for (const Name& name : it->second) {
        if (name.hasPalette != indexed) continue;
        if (!name.anyTexture && name.texture != texture) continue;
        if (indexed && !name.anyPalette && name.palette != colours) continue;
        if (!name.anyTexture && !name.anyPalette) return name.entry;
        if (wildcard < 0) wildcard = name.entry;
    }
    return wildcard;
}

std::shared_ptr<const PackImage> TexturePack::image(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[index];
    entry.used = ++clock_;
    if (!entry.image && !entry.wanted && !entry.failed) {
        entry.wanted = true;
        queue_.push_back(index);
        wake_.notify_one();
    }
    return entry.image;
}

bool TexturePack::failed(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_[index].failed;
}

void TexturePack::precache(bool on) {
    if (entries_.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (on && !precache_) order_.clear(), precached_ = 0, reported_ = false;
    precache_ = on;
    wake_.notify_one();
}

int TexturePack::next() {
    if (!queue_.empty()) {
        const int index = queue_.front();
        queue_.erase(queue_.begin());
        return index;
    }
    if (!precache_) return -1;
    while (precached_ < order_.size()) {
        const Entry& entry = entries_[order_[precached_]];
        if (!entry.image && !entry.failed && held_ + entry.room > limit_) break;  // the rest is larger
        ++precached_;
        if (!entry.image && !entry.failed) return order_[precached_ - 1];
    }
    if (!reported_ && !order_.empty()) {
        reported_ = true;
        report("precached");
    }
    return -1;
}

void TexturePack::report(const char* when) {
    size_t ready = 0, failed = 0;
    for (const Entry& entry : entries_) ready += entry.image != nullptr, failed += entry.failed;
    log_printf("textures: %s: %u of %u files in memory (%u MB), %u shown so far, %u cannot be used\n", when, unsigned(ready),
               files(), unsigned(held_ >> 20), shown_, unsigned(failed));
}

void TexturePack::shown(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_[index].shown) return;
    entries_[index].shown = true;
    if (++shown_ < nextReport_) return;
    nextReport_ *= 2;
    report("playing");
}

void TexturePack::make_room() {
    while (held_ > limit_) {
        Entry* oldest = nullptr;
        for (Entry& entry : entries_)
            if (entry.image && (!oldest || entry.used < oldest->used)) oldest = &entry;
        if (!oldest || oldest->used == clock_) return;
        held_ -= oldest->image->bytes;
        oldest->image.reset();
    }
}

void TexturePack::load(int index) {
    const std::string path = entries_[index].path;  // does not change
    const char* problem = "cannot be read";
    auto image = std::make_shared<PackImage>();
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::setvbuf(f, nullptr, _IONBF, 0);
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::unique_ptr<uint8_t[]> file;
        if (size > 0 && size_t(size) <= kMaxFile && free_memory() > size_t(size) + kKeepFree / 2)
            file.reset(new (std::nothrow) uint8_t[size_t(size)]);
        if (size > 0 && !file) problem = "too large for the free memory";
        if (file) {
            // In pieces, so that the game's own reads get their turn.
            size_t got = 0;
            while (got < size_t(size)) {
                const size_t n = std::fread(file.get() + got, 1, std::min<size_t>(size_t(size) - got, 256u << 10), f);
                if (!n) break;
                got += n;
            }
            if (got == size_t(size))
                problem = is_png(path) ? image->parse_png(file.get(), got) : image->parse(std::move(file), got);
        }
        std::fclose(f);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[index];
    entry.wanted = false;
    if (problem) {
        entry.failed = true;
        log_printf("textures: %s is %s\n", path.c_str(), problem);
    } else if (!entry.image) {
        held_ += image->bytes;
        entry.image = std::move(image);
        make_room();
    }
    changes_.fetch_add(1, std::memory_order_release);
}

void TexturePack::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    // What the renderer took has been allocated by the time it asks for the first file.
    while (!stop_) {
        const size_t free = free_memory();
        // Give memory back when the game has taken more since.
        limit_ = free >= kKeepFree ? held_ + (free - kKeepFree) : held_ - std::min(held_, kKeepFree - free);
        limit_ = std::min(limit_, size_t(1536) << 20);
        make_room();
        if (precache_ && order_.empty() && queue_.empty()) {
            // Their sizes. This takes a while on an SD card, so the renderer may ask for files meanwhile.
            while (sized_ < entries_.size() && queue_.empty() && !stop_) {
                Entry& entry = entries_[sized_++];
                lock.unlock();
                struct stat st{};
                const size_t size = ::stat(entry.path.c_str(), &st) == 0 ? size_t(st.st_size) : 0;
                const size_t room = is_png(entry.path) ? size * 8 : size;
                lock.lock();
                entry.room = room;
            }
            if (sized_ < entries_.size()) continue;
            order_.resize(entries_.size());
            for (size_t i = 0; i < order_.size(); i++) order_[i] = int(i);
            std::stable_sort(order_.begin(), order_.end(), [&](int a, int b) { return entries_[a].room < entries_[b].room; });
        }
        const int index = next();
        if (index < 0) {
            wake_.wait(lock);
            continue;
        }
        lock.unlock();
        load(index);
        lock.lock();
    }
}

}  // namespace fepor_nx

int fepor::rt::find_button_picture(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) noexcept {
    return fepor_nx::button_pictures().find(format, width, height, data, size);
}

int fepor::rt::find_replacement(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size,
                                const std::vector<uint8_t>* palette) noexcept {
    const fepor_nx::TexturePack& pack = fepor_nx::texture_pack();
    if (!pack.files()) return -1;
    return pack.find(format, width, height, data, size, palette ? palette->data() : nullptr,
                     palette ? palette->size() : 0);
}
