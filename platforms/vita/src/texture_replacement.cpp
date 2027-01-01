// Pictures of mods in place of textures of the game. They are read when the game first draws with the texture.
#include "platform.hpp"
#include "render.hpp"

#include "gfx/dds_io.hpp"
#include "gfx/png_io.hpp"
#include "gfx/texture_replacement.hpp"
#include "gx/gx.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <deque>
#include <map>
#include <mutex>
#include <strings.h>
#include <tuple>

#include <psp2/kernel/threadmgr.h>

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include "bcdec.h"

namespace aurora::gfx {
using namespace aurora::texture;
using W = wgpu::TextureFormat;

namespace {
constexpr Module Log{"vita::replacement"};
constexpr uint32_t LARGEST = 1024;  // The screen has 960x544 and the GPU 128 MB

struct Entry {
    uint64_t id;
    int32_t priority;
    std::string path;  // Of a file, otherwise there are bytes
    VirtualFileSource source;
    RawTextureReplacement raw;
    std::weak_ptr<TextureRef> texture;  // The cache of the GX layer keeps it while it is needed
    bool failed = false;
};

struct Less {
    static auto parts(const TextureSourceKey& k) { return std::tie(k.textureHash, k.tlutHash, k.width, k.height, k.format, k.hasTlut); }
    bool operator()(const ReplacementKey& a, const ReplacementKey& b) const {
        if (a.index() != b.index()) return a.index() < b.index();
        if (const auto* p = std::get_if<TexturePointerKey>(&a)) return p->data < std::get<TexturePointerKey>(b).data;
        return parts(std::get<TextureSourceKey>(a)) < parts(std::get<TextureSourceKey>(b));
    }
};
std::map<ReplacementKey, std::vector<Entry>, Less> entries;
std::mutex lock;
uint64_t nextId = 1;
std::atomic<int> sourceEntries, pointerEntries;

// The last ones used stay in memory: the game loads Link anew in each area, and a large picture takes more than a second
constexpr size_t KEPT = 32 * 1024 * 1024;
std::deque<TextureHandle> kept;

void keep(const TextureHandle& handle) {
    std::erase(kept, handle);
    kept.push_back(handle);
    size_t size = 0;
    for (size_t i = kept.size(); i-- > 0;) {
        size += size_t(kept[i]->size.width) * kept[i]->size.height * 16 / 3;  // With the smaller levels, if it is not compressed
        if (size > KEPT) {
            kept.erase(kept.begin(), kept.begin() + i + 1);
            break;
        }
    }
}

// Runs work(from, to) for all rows, divided between the three cores. Everything waits for these pictures.
template <typename Work>
void forRows(uint32_t rows, const Work& work) {
    struct Part {
        const Work* work;
        uint32_t from, to;
    };
    constexpr uint32_t CORES = 3;
    SceUID threads[CORES - 1];
    for (uint32_t i = 1; i < CORES; i++) {
        Part part{&work, rows * i / CORES, rows * (i + 1) / CORES};
        threads[i - 1] = rows < 64 ? -1 : sceKernelCreateThread("pictures", [](SceSize, void* data) {
            const Part part = *static_cast<Part*>(data);
            (*part.work)(part.from, part.to);
            return 0;
        }, sceKernelGetThreadCurrentPriority(), 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_ALL, nullptr);
        if (threads[i - 1] < 0) {
            work(part.from, part.to);
        } else {
            sceKernelStartThread(threads[i - 1], sizeof(part), &part);
        }
    }
    work(0, rows / CORES);
    for (SceUID thread : threads) {
        if (thread >= 0) {
            sceKernelWaitThreadEnd(thread, nullptr, nullptr);
            sceKernelDeleteThread(thread);
        }
    }
}

// Half as wide and high, as RGBA8
std::vector<uint8_t> half(const std::vector<uint8_t>& in, uint32_t width, uint32_t height) {
    const uint32_t w = std::max(width / 2, 1u), h = std::max(height / 2, 1u);
    std::vector<uint8_t> out(size_t(w) * h * 4);
    // The CPU cannot divide. Rounded up, a product with these gives the same for all sums that are possible here.
    static const auto inverse = [] {
        std::array<uint32_t, 4 * 256 + 1> table{};
        for (uint32_t i = 4; i < table.size(); i++) table[i] = uint32_t(((1ull << 32) + i - 1) / i);
        return table;
    }();
    forRows(h, [&](uint32_t from, uint32_t to) {
        for (uint32_t y = from; y < to; y++) {
            const uint8_t* a = &in[size_t(std::min(y * 2, height - 1)) * width * 4];
            const uint8_t* b = &in[size_t(std::min(y * 2 + 1, height - 1)) * width * 4];
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t l = std::min(x * 2, width - 1) * 4, r = std::min(x * 2 + 1, width - 1) * 4;
                // Colors count as much as they can be seen, or transparent ones would shine through at the edges
                const uint32_t weight[4] = {a[l + 3] + 1u, a[r + 3] + 1u, b[l + 3] + 1u, b[r + 3] + 1u};
                const uint32_t sum = weight[0] + weight[1] + weight[2] + weight[3];
                uint8_t* o = &out[(size_t(y) * w + x) * 4];
                for (int i = 0; i < 3; i++) {
                    const uint32_t color = a[l + i] * weight[0] + a[r + i] * weight[1] + b[l + i] * weight[2] + b[r + i] * weight[3] + sum / 2;
                    o[i] = uint64_t(color) * inverse[sum] >> 32;
                }
                o[3] = (a[l + 3] + a[r + 3] + b[l + 3] + b[r + 3] + 2) / 4;
            }
        }
    });
    return out;
}

TextureHandle uploadRgba(std::vector<uint8_t> pixels, uint32_t width, uint32_t height) {
    while (std::max(width, height) > LARGEST) {
        pixels = half(pixels, width, height);
        width = std::max(width / 2, 1u);
        height = std::max(height / 2, 1u);
    }
    std::vector<uint8_t> all = pixels;
    uint32_t mips = 1;
    for (uint32_t w = width, h = height; w > 8 && h > 8 && !(width & (width - 1)) && !(height & (height - 1)); mips++) {
        pixels = half(pixels, w, h);
        w /= 2;
        h /= 2;
        all.insert(all.end(), pixels.begin(), pixels.end());
    }
    return new_static_texture_2d(width, height, mips, GX_TF_RGBA8_PC, {all.data(), all.size()}, false, nullptr);
}

// The GPU of the Vita does not know BC7
std::vector<uint8_t> fromBc7(const uint8_t* data, uint32_t width, uint32_t height) {
    std::vector<uint8_t> out(size_t(width) * height * 4);
    const uint32_t blocks = (width + 3) / 4;
    forRows((height + 3) / 4, [&](uint32_t from, uint32_t to) {
        for (uint32_t y = from * 4; y < std::min(to * 4, height); y += 4) {
            const uint8_t* in = data + size_t(y / 4) * blocks * 16;
            for (uint32_t x = 0; x < width; x += 4, in += 16) {
                uint8_t block[4 * 4 * 4];
                bcdec_bc7(in, block, 16);
                for (uint32_t row = 0; row < std::min(4u, height - y); row++) {
                    memcpy(&out[(size_t(y + row) * width + x) * 4], block + row * 16, std::min(4u, width - x) * 4);
                }
            }
        }
    });
    return out;
}

TextureHandle uploadDds(const ConvertedTexture& dds) {
    const uint8_t* data = dds.data.data();
    size_t size = dds.data.size();
    uint32_t width = dds.width, height = dds.height, mips = dds.mips;
    while (std::max(width, height) > LARGEST && mips > 1) {
        const size_t level = calc_texture_size(dds.format, width, height, 1);
        data += level;
        size -= level;
        width = std::max(width / 2, 1u);
        height = std::max(height / 2, 1u);
        mips--;
    }
    if (dds.format == W::RGBA8Unorm || dds.format == W::BGRA8Unorm) {
        std::vector<uint8_t> pixels(data, data + size_t(width) * height * 4);
        for (size_t i = 0; dds.format == W::BGRA8Unorm && i < pixels.size(); i += 4) {
            std::swap(pixels[i], pixels[i + 2]);
        }
        return uploadRgba(std::move(pixels), width, height);
    }
    if (dds.format == W::BC1RGBAUnorm) {
        return new_static_texture_2d(width, height, mips, GX_TF_BC1_PC, {data, size}, false, nullptr);
    }
    if (dds.format == W::BC3RGBAUnorm) {
        return vita::newBc3Texture(width, height, mips, data);
    }
    if (dds.format == W::BC7RGBAUnorm) {
        return uploadRgba(fromBc7(data, width, height), width, height);
    }
    return {};
}

TextureHandle load(const Entry& entry) {
    if (!entry.source.read) {
        return new_static_texture_2d(entry.raw.width, entry.raw.height, entry.raw.mipCount, entry.raw.gxFormat,
                                     {entry.raw.bytes.data(), entry.raw.bytes.size()}, false, nullptr);
    }
    const uint64_t start = vita::micros();
    std::vector<uint8_t> bytes;
    if (!entry.source.read(entry.source.userData, entry.path.c_str(), bytes)) {
        Log.error("{} cannot be read", entry.path);
        return {};
    }
    const uint64_t read = vita::micros();
    const bool png = strcasecmp(entry.path.c_str() + entry.path.size() - 4, ".png") == 0;
    const auto picture = png ? png::parse_png_bytes({bytes.data(), bytes.size()}) : dds::parse_dds_bytes({bytes.data(), bytes.size()});
    const uint64_t unpacked = vita::micros();
    TextureHandle handle;
    if (picture) {
        handle = png ? uploadRgba({picture->data.data(), picture->data.data() + picture->data.size()}, picture->width, picture->height)
                     : uploadDds(*picture);
    }
    if (handle) {
        Log.debug("{}: {}x{} in {} ms, {} ms for reading and {} ms for unpacking", entry.path, picture->width, picture->height,
                  (vita::micros() - start) / 1000, (read - start) / 1000, (unpacked - read) / 1000);
    } else {
        Log.error("{}: the Vita cannot show this picture", entry.path);
    }
    return handle;
}

// With the lock
std::optional<texture_replacement::ReplacementResult> find(const ReplacementKey& key) {
    const auto it = entries.find(key);
    if (it == entries.end() || it->second.empty()) {
        return std::nullopt;
    }
    Entry* best = &it->second.front();
    for (Entry& e : it->second) {
        if (e.priority >= best->priority) best = &e;  // Of two alike, the later one
    }
    if (best->failed) {
        return std::nullopt;
    }
    TextureHandle handle = best->texture.lock();
    if (!handle) {
        handle = load(*best);
        best->texture = handle;
        best->failed = !handle;
    }
    if (!handle) {
        return std::nullopt;
    }
    keep(handle);
    return texture_replacement::ReplacementResult{std::move(handle), best->id};
}

ReplacementRegistration add(const ReplacementKey& key, Entry entry) {
    std::lock_guard guard(lock);
    entry.id = nextId++;
    (std::holds_alternative<TextureSourceKey>(key) ? sourceEntries : pointerEntries)++;
    const ReplacementRegistration registration{entry.id, key};
    entries[key].push_back(std::move(entry));
    gx::clear_static_texture_cache();
    return registration;
}

bool number(std::string_view text, uint64_t& out, int base) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, base);
    return !text.empty() && error == std::errc() && end == text.data() + text.size();
}
}  // namespace

namespace texture_replacement {
void shutdown() noexcept {}
StreamingStats process_streaming() noexcept { return {}; }

std::optional<ReplacementResult> find_pointer_replacement(const GXTexObj_& obj) noexcept {
    if (pointerEntries == 0 || !obj.data) {
        return std::nullopt;
    }
    std::lock_guard guard(lock);
    return find(TexturePointerKey{obj.data});
}

std::optional<ReplacementResult> find_source_replacement(const GXTexObj_&, const TextureSourceKey& key) noexcept {
    std::lock_guard guard(lock);
    // First exactly this texture, then with any palette, then any texture with this size, format and palette
    TextureSourceKey tried = key;
    auto result = find(tried);
    if (!result && key.hasTlut) {
        tried.tlutHash = kWildcardTlutHash;
        result = find(tried);
    }
    if (!result) {
        tried = key;
        tried.textureHash = kWildcardTextureHash;
        result = find(tried);
    }
    return result;
}

bool should_build_source_key() noexcept { return sourceEntries != 0; }
std::string build_texture_replacement_name(const GXTexObj_&) noexcept { return {}; }
std::string build_texture_replacement_name(const TextureSourceKey&) noexcept { return {}; }
}  // namespace texture_replacement
}  // namespace aurora::gfx

namespace aurora::texture {
using namespace aurora::gfx;

// tex1_{width}x{height}[_m]_{hash}[_{hash of the palette}]_{format}[_arb], as the files of Dolphin
std::optional<TextureSourceKey> parse_replacement_filename(std::string_view name) noexcept {
    const size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || name.size() - dot != 4 ||
        (strncasecmp(name.data() + dot, ".png", 4) != 0 && strncasecmp(name.data() + dot, ".dds", 4) != 0)) {
        return std::nullopt;
    }
    std::vector<std::string_view> parts;
    for (std::string_view rest = name.substr(0, dot);;) {
        const size_t end = rest.find('_');
        parts.push_back(rest.substr(0, end));
        if (end == std::string_view::npos) break;
        rest.remove_prefix(end + 1);
    }
    if (parts.back() == "arb") parts.pop_back();
    if (parts.size() > 2 && parts[2] == "m") parts.erase(parts.begin() + 2);
    if (parts.size() < 4 || parts.size() > 5 || parts[0] != "tex1") {
        return std::nullopt;
    }
    TextureSourceKey key;
    key.hasTlut = parts.size() == 5;
    uint64_t width, height, format;
    const size_t x = parts[1].find('x');
    if (x == std::string_view::npos || !number(parts[1].substr(0, x), width, 10) || !number(parts[1].substr(x + 1), height, 10) ||
        !number(parts.back(), format, 10)) {
        return std::nullopt;
    }
    key.width = width;
    key.height = height;
    key.format = format;
    if (parts[2] == "$") {
        key.textureHash = kWildcardTextureHash;
    } else if (!number(parts[2], key.textureHash, 16)) {
        return std::nullopt;
    }
    if (key.hasTlut) {
        if (parts[3] == "$") {
            key.tlutHash = kWildcardTlutHash;
        } else if (!number(parts[3], key.tlutHash, 16)) {
            return std::nullopt;
        }
    }
    return key;
}

ReplacementRegistration register_virtual_replacement(std::string_view path, VirtualFileSource source, ReplacementOptions options) {
    const auto key = parse_replacement_filename(path.substr(path.rfind('/') + 1));
    if (!key || !source.read) {
        return {};
    }
    return add(*key, {.priority = options.priority, .path = std::string(path), .source = source});
}

ReplacementRegistration register_replacement(ReplacementKey key, RawTextureReplacement replacement, ReplacementOptions options) {
    return add(key, {.priority = options.priority, .raw = replacement});
}

void unregister_replacement(const ReplacementRegistration& registration) {
    std::lock_guard guard(lock);
    const auto it = entries.find(registration.key);
    if (it == entries.end() || std::erase_if(it->second, [&](const Entry& e) { return e.id == registration.id; }) == 0) {
        return;
    }
    (std::holds_alternative<TextureSourceKey>(registration.key) ? sourceEntries : pointerEntries)--;
    if (it->second.empty()) {
        entries.erase(it);
    }
    kept.clear();
    gx::clear_static_texture_cache();
}

void unregister_replacements(std::span<const ReplacementRegistration> registrations) {
    for (const auto& registration : registrations) {
        unregister_replacement(registration);
    }
}

void unregister_replacements(const ReplacementGroup& group) { unregister_replacements(std::span(group.registrations)); }
}  // namespace aurora::texture
