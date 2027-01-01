// Textures: from the formats of the GameCube into those the GPU of the Vita reads itself.
#include "platform.hpp"
#include "render.hpp"

#include "gfx/texture_convert.hpp"
#include "gx/texture.hpp"

#include <algorithm>
#include <cstring>

namespace vita {
using namespace aurora::gx;
using aurora::Module;
uint64_t textureMemory = 0;

namespace {
constexpr Module Log{"vita::texture"};
GLuint blank = 0;  // Drawing without a texture would stop the GPU

struct SamplerState {
    uint32_t value = ~0u;
};
std::vector<SamplerState> samplers;  // By name of the texture

inline uint32_t be16(const uint8_t* p) { return p[0] << 8 | p[1]; }

inline uint32_t morton(uint32_t v) {  // Spreads the bits
    v = (v | v << 8) & 0x00ff00ff;
    v = (v | v << 4) & 0x0f0f0f0f;
    v = (v | v << 2) & 0x33333333;
    return (v | v << 1) & 0x55555555;
}

// Position of a texel or block in one level of a swizzled texture with sizes that are powers of 2. Rows go into the even bits.
struct Order {
    std::vector<uint32_t> column, row;

    Order(uint32_t width, uint32_t height, bool swizzled, uint32_t stride) : column(width), row(height) {
        if (!swizzled) {
            for (uint32_t x = 0; x < width; x++) column[x] = x;
            for (uint32_t y = 0; y < height; y++) row[y] = y * stride;
            return;
        }
        const uint32_t square = std::min(width, height), mask = square - 1;
        for (uint32_t x = 0; x < width; x++) column[x] = morton(x & mask) << 1 | (x / square) * square * square;
        for (uint32_t y = 0; y < height; y++) row[y] = morton(y & mask) | (y / square) * square * square;
    }
};

struct Format {
    SceGxmTextureFormat gxm;
    wgpu::TextureFormat kind;  // For the size in the cache
    uint32_t bits;             // of a texel
};

template <typename T>
struct Sink {
    T* out;
    const Order& order;
    uint32_t width, height;
    void operator()(uint32_t x, uint32_t y, T value) const {
        if (x < width && y < height) out[order.row[y] + order.column[x]] = value;
    }
};

// Calls f(x, y, pointer) for every block of a level, returns the end of the data
template <typename F>
const uint8_t* blocks(const uint8_t* data, uint32_t width, uint32_t height, uint32_t blockWidth, uint32_t blockHeight, uint32_t bytes, F f) {
    for (uint32_t y = 0; y < height; y += blockHeight) {
        for (uint32_t x = 0; x < width; x += blockWidth, data += bytes) f(x, y, data);
    }
    return data;
}

uint32_t rgb5a3(uint32_t v) {  // as RGBA8 in memory
    if (v & 0x8000) {
        const uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | 0xff000000u;
    }
    const uint32_t a = (v >> 12) & 7;
    return ((v >> 8) & 15) * 17 | ((v >> 4) & 15) * 17 << 8 | (v & 15) * 17 << 16 | (a << 5 | a << 2 | a >> 1) << 24;
}

// Which of the 16 bit formats keeps everything: 1 = 1555 with alpha 1, 2 = 4444, 0 = none
int packRgb5a3(const uint8_t* data, size_t size) {
    bool opaque = false, alpha = false;
    for (size_t i = 0; i + 1 < size; i += 2) {
        (data[i] & 0x80 ? opaque : alpha) = true;
        if (opaque && alpha) return 0;
    }
    return opaque ? 1 : 2;
}

int packRgba8(const uint8_t* data, size_t size) {  // From a palette: the same question
    bool five = true, four = true, six = true;
    for (size_t i = 0; i + 3 < size && (five || four || six); i += 4) {
        const uint8_t r = data[i], g = data[i + 1], b = data[i + 2], a = data[i + 3];
        five = five && a == 255 && (r >> 5) == (r & 7) && (g >> 5) == (g & 7) && (b >> 5) == (b & 7);
        six = six && a == 255 && (r >> 5) == (r & 7) && (g >> 6) == (g & 3) && (b >> 5) == (b & 7);
        four = four && (r >> 4) == (r & 15) && (g >> 4) == (g & 15) && (b >> 4) == (b & 15) && (a >> 5) == ((a >> 2) & 7);
    }
    return five ? 1 : six ? 3 : four ? 2 : 0;
}

constexpr auto Gxm1555 = SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB;
constexpr auto Gxm4444 = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB;
constexpr auto Gxm8888 = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
constexpr auto Gxm565 = SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB;
using W = wgpu::TextureFormat;

Format chooseFormat(uint32_t format, const uint8_t* data, size_t size, int& pack) {
    static const Format packed[] = {
        {Gxm8888, W::RGBA8Unorm, 32}, {Gxm1555, W::RG8Unorm, 16}, {Gxm4444, W::RG8Unorm, 16}, {Gxm565, W::RG8Unorm, 16}};
    pack = 0;
    switch (format) {
    case GX_TF_I4: case GX_TF_I8: case GX_TF_R8_PC: return {SCE_GXM_TEXTURE_FORMAT_U8_RRRR, W::R8Unorm, 8};
    case GX_TF_IA4: case GX_TF_IA8: case GX_TF_RG8_PC: return {SCE_GXM_TEXTURE_FORMAT_U8U8_GRRR, W::RG8Unorm, 16};
    case GX_TF_RGB565: return packed[3];
    case GX_TF_RGB5A3: pack = packRgb5a3(data, size); return packed[pack];
    case GX_TF_RGBA8_PC: pack = packRgba8(data, size); return packed[pack];
    case GX_TF_CMPR: case GX_TF_BC1_PC: return {SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR, W::BC1RGBAUnorm, 4};
    default: return packed[0];
    }
}

// Converts one level and returns where the next one starts
const uint8_t* convertLevel(uint32_t format, int pack, const uint8_t* data, uint32_t width, uint32_t height, const Order& order, void* out) {
    const Sink<uint8_t> s8{static_cast<uint8_t*>(out), order, width, height};
    const Sink<uint16_t> s16{static_cast<uint16_t*>(out), order, width, height};
    const Sink<uint32_t> s32{static_cast<uint32_t*>(out), order, width, height};
    switch (format) {
    case GX_TF_I4:
        return blocks(data, width, height, 8, 8, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 32; i++) {
                const uint32_t x = bx + (i & 3) * 2, y = by + (i >> 2);
                s8(x, y, (p[i] >> 4) * 17);
                s8(x + 1, y, (p[i] & 15) * 17);
            }
        });
    case GX_TF_I8:
        return blocks(data, width, height, 8, 4, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 32; i++) s8(bx + (i & 7), by + (i >> 3), p[i]);
        });
    case GX_TF_IA4:
        return blocks(data, width, height, 8, 4, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 32; i++) s16(bx + (i & 7), by + (i >> 3), (p[i] & 15) * 17 | (p[i] >> 4) * 17 << 8);
        });
    case GX_TF_IA8:
        return blocks(data, width, height, 4, 4, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 16; i++) s16(bx + (i & 3), by + (i >> 2), be16(p + i * 2));  // Alpha first: the high byte
        });
    case GX_TF_RGB565:
        return blocks(data, width, height, 4, 4, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 16; i++) s16(bx + (i & 3), by + (i >> 2), be16(p + i * 2));
        });
    case GX_TF_RGB5A3:
        return blocks(data, width, height, 4, 4, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 16; i++) {
                const uint32_t v = be16(p + i * 2), x = bx + (i & 3), y = by + (i >> 2);
                if (pack == 1) s16(x, y, v);
                else if (pack == 2) s16(x, y, (v & 0xfff) | ((v >> 12 & 7) << 1 | (v >> 14 & 1)) << 12);
                else s32(x, y, rgb5a3(v));
            }
        });
    case GX_TF_RGBA8:
        return blocks(data, width, height, 4, 4, 64, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
            for (uint32_t i = 0; i < 16; i++) {
                s32(bx + (i & 3), by + (i >> 2), p[i * 2 + 1] | p[i * 2 + 32] << 8 | p[i * 2 + 33] << 16 | uint32_t(p[i * 2]) << 24);
            }
        });
    case GX_TF_R8_PC:
        for (uint32_t y = 0; y < height; y++) for (uint32_t x = 0; x < width; x++) s8(x, y, *data++);
        return data;
    case GX_TF_RG8_PC:
        for (uint32_t y = 0; y < height; y++) for (uint32_t x = 0; x < width; x++, data += 2) s16(x, y, data[0] | data[1] << 8);
        return data;
    default:
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++, data += 4) {
                const uint32_t r = data[0], g = data[1], b = data[2], a = data[3];
                if (pack == 1) s16(x, y, 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3);
                else if (pack == 2) s16(x, y, (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4);
                else if (pack == 3) s16(x, y, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
                else s32(x, y, r | g << 8 | b << 16 | a << 24);
            }
        }
        return data;
    }
}

// CMPR has the blocks of DXT1 in groups of four, with everything the other way round
const uint8_t* convertBlocks(uint32_t format, const uint8_t* data, uint32_t width, uint32_t height, const Order& order, uint64_t* out) {
    const uint32_t bw = std::max(width / 4, 1u), bh = std::max(height / 4, 1u);
    const auto store = [&](uint32_t x, uint32_t y, uint64_t value) {
        if (x < bw && y < bh) out[order.row[y] + order.column[x]] = value;
    };
    if (format == GX_TF_BC1_PC) {
        for (uint32_t y = 0; y < (height + 3) / 4; y++) {
            for (uint32_t x = 0; x < (width + 3) / 4; x++, data += 8) {
                uint64_t v;
                memcpy(&v, data, 8);
                store(x, y, v);
            }
        }
        return data;
    }
    return blocks(data, width, height, 8, 8, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
        for (uint32_t i = 0; i < 4; i++, p += 8) {
            uint8_t t[8] = {p[1], p[0], p[3], p[2]};
            for (int k = 4; k < 8; k++) {  // First texel in the high bits
                const uint8_t v = p[k];
                t[k] = v >> 6 | (v >> 2 & 0x0c) | (v << 2 & 0x30) | v << 6;
            }
            uint64_t v;
            memcpy(&v, t, 8);
            store(bx / 4 + (i & 1), by / 4 + (i >> 1), v);
        }
    });
}

// The GameCube keeps a colour in the transparent texels of CMPR, DXT1 makes them black. Filtered, that gives dark
// edges around everything cut out. DXT5 has no such texels, but the alpha separately.
bool hasTransparentTexels(const uint8_t* data, size_t size) {
    for (size_t i = 0; i + 8 <= size; i += 8) {
        const uint8_t* p = data + i;
        if (be16(p) <= be16(p + 2)) {
            for (int k = 4; k < 8; k++) {
                if (p[k] & p[k] >> 1 & 0x55) return true;
            }
        }
    }
    return false;
}

const uint8_t* convertCutOutBlocks(const uint8_t* data, uint32_t width, uint32_t height, const Order& order, uint64_t* out) {
    const uint32_t bw = std::max(width / 4, 1u), bh = std::max(height / 4, 1u);
    return blocks(data, width, height, 8, 8, 32, [&](uint32_t bx, uint32_t by, const uint8_t* p) {
        for (uint32_t i = 0; i < 4; i++, p += 8) {
            const uint32_t x = bx / 4 + (i & 1), y = by / 4 + (i >> 1);
            if (x >= bw || y >= bh) continue;
            uint32_t c0 = be16(p), c1 = be16(p + 2), texels = 0;
            uint64_t alpha = 0x00ff;  // Value 0 is opaque, value 1 transparent
            const bool three = c0 <= c1;
            for (uint32_t t = 0; t < 16; t++) {
                uint32_t v = p[4 + t / 4] >> (6 - t % 4 * 2) & 3;
                if (three) {
                    if (v == 3) alpha |= uint64_t(1) << (16 + t * 3);
                    if (v >= 2) v = c0 == c1 ? 0 : 2;  // Nearly the middle
                    else if (c0 != c1) v ^= 1;         // The colours change places, so that the first is the greater one
                }
                texels |= v << t * 2;
            }
            if (three) std::swap(c0, c1);
            uint64_t* block = out + (order.row[y] + order.column[x]) * 2;
            block[0] = alpha;
            block[1] = c0 | c1 << 16 | uint64_t(texels) << 32;
        }
    });
}

bool powerOf2(uint32_t v) { return (v & (v - 1)) == 0; }

GLuint makeTexture() {
    GLuint id;
    glGenTextures(1, &id);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, id);
    g_gxState.dirty |= DirtyTextures;
    if (samplers.size() <= id) samplers.resize(id + 64);
    samplers[id].value = ~0u;
    return id;
}

aurora::gfx::TextureHandle makeHandle(GLuint id, uint32_t width, uint32_t height, uint32_t mips, uint32_t gxFormat, W kind) {
    auto gl = std::make_shared<wgpu::GlTexture>();
    gl->id = id;
    wgpu::Texture texture{gl};
    wgpu::TextureView view{gl};
    return std::make_shared<aurora::gfx::TextureRef>(texture, view, view, wgpu::Extent3D{width, height, 1}, kind, mips, gxFormat);
}

void applySampler(GLuint id, uint32_t value) {
    if (samplers.size() <= id) samplers.resize(id + 64);
    if (samplers[id].value == value) {
        return;
    }
    samplers[id].value = value;
    static const GLenum wraps[] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT};
    static const GLenum minimum[] = {GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR,
                                     GL_LINEAR_MIPMAP_LINEAR};
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wraps[value & 3]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wraps[value >> 2 & 3]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minimum[std::min(value >> 4 & 7, 5u)]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, value >> 7 & 1 ? GL_LINEAR : GL_NEAREST);
    if (value & 0x100) {
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, static_cast<float>(static_cast<int8_t>(value >> 16)) / 32.f);
    }
}

void bindBlank(unsigned unit) {
    if (!blank) {
        blank = makeTexture();
        const uint32_t nothing[64] = {};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nothing);
    }
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, blank);
}
}  // namespace

void bindRaw(unsigned unit, GLuint texture, GLenum filter) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    if (samplers.size() <= texture) samplers.resize(texture + 64);
    samplers[texture].value = ~0u;
}

void bindTexture(unsigned unit, const aurora::gfx::TextureBind& bind) {
    if (!bind || !bind.ref->texture.gl || !bind.ref->texture.gl->id) {
        bindBlank(unit);
        return;
    }
    const GLuint id = bind.ref->texture.gl->id;
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, id);
    const auto& obj = bind.texObj;
    uint32_t filter = 0;
    switch (obj.min_filter()) {
    case GX_NEAR: filter = 0; break;
    case GX_LINEAR: filter = 1; break;
    case GX_NEAR_MIP_NEAR: filter = 2; break;
    case GX_LIN_MIP_NEAR: filter = 3; break;
    case GX_NEAR_MIP_LIN: filter = 4; break;
    case GX_LIN_MIP_LIN: filter = 5; break;
    }
    const bool mips = bind.ref->mipCount > 1;
    if (!mips) filter &= 1;
    applySampler(id, (obj.wrap_s() & 3) | (obj.wrap_t() & 3) << 2 | filter << 4 | (obj.mag_filter() == GX_LINEAR ? 0x80 : 0) |
                         (mips ? 0x100 | (static_cast<uint8_t>(static_cast<int8_t>(obj.lod_bias() * 32.f)) << 16) : 0));
}

// Of a DDS file: blocks from left to right
aurora::gfx::TextureHandle newBc3Texture(uint32_t width, uint32_t height, uint32_t mips, const uint8_t* data) {
    if (!powerOf2(width) || !powerOf2(height) || width < 4 || height < 4) {
        return {};
    }
    uint32_t levels = 0, offsets[12], total = 0;
    for (; levels < std::min(mips, 11u) && (levels == 0 || (width >> levels >= 8 && height >> levels >= 8)); levels++) {
        offsets[levels] = total;
        total += (width >> levels) * (height >> levels);
    }
    auto* memory = static_cast<uint8_t*>(vglForceAllocAligned(16, total, GL_TRUE));
    if (!memory) {
        Log.error("no memory for a texture of {} bytes", total);
        return {};
    }
    for (uint32_t i = 0; i < levels; i++) {
        const uint32_t w = (width >> i) / 4, h = (height >> i) / 4;
        const Order order(w, h, true, 0);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++, data += 16) {
                memcpy(memory + offsets[i] + (order.row[y] + order.column[x]) * 16, data, 16);
            }
        }
    }
    const GLuint id = makeTexture();
    vglSetupTexture(GL_TEXTURE_2D, memory, SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR, SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY, width, height, levels);
    return makeHandle(id, width, height, levels, GX_TF_RGBA8, W::BC3RGBAUnorm);
}

// The game changes the palette of the map in every frame, which throws away the converted texture and wants another
// one. New frame buffers are expensive.
struct Spare {
    uint32_t size, id, framebuffer;
};
std::vector<Spare> spares;

bool dropSpare() {
    if (spares.empty()) {
        return false;
    }
    glDeleteFramebuffers(1, &spares.front().framebuffer);
    glDeleteTextures(1, &spares.front().id);
    frameBuffers--;
    spares.erase(spares.begin());
    return true;
}
}  // namespace vita

namespace wgpu {
GlTexture::~GlTexture() {
    vita::flushDraws();
    if (reuse && framebuffer && vita::spares.size() < 8) {
        vita::spares.push_back({reuse, id, framebuffer});
        return;
    }
    if (framebuffer) {
        glDeleteFramebuffers(1, &framebuffer);
        vita::frameBuffers--;
    }
    if (id) glDeleteTextures(1, &id);
}
}  // namespace wgpu

namespace aurora::gfx {
using namespace vita;

uint64_t calc_texture_size(wgpu::TextureFormat format, uint32_t width, uint32_t height, uint32_t mips) noexcept {
    const bool large = format == W::BC3RGBAUnorm || format == W::BC7RGBAUnorm, blocks = large || format == W::BC1RGBAUnorm;
    const uint32_t bits = format == W::R8Unorm || large ? 8 : format == W::RG8Unorm ? 16 : blocks ? 4 : 32;
    if (format > W::BC3RGBAUnorm && !large) {
        return 0;  // Of a file with something the Vita does not know
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < std::max(mips, 1u); i++) {
        const uint32_t w = std::max(width >> i, 1u), h = std::max(height >> i, 1u);
        total += static_cast<uint64_t>(blocks ? (w + 3) & ~3 : w) * (blocks ? (h + 3) & ~3 : h) * bits / 8;
    }
    return total;
}

TextureHandle new_static_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 gxFormat, ArrayRef<uint8_t> data, bool tlut,
                                    const char*) noexcept {
    Timed time(Part::Textures);
    if (tlut) {  // Colors of a palette in one row, only for copies of the picture
        const auto converted = convert_tlut(gxFormat, width, data);
        std::vector<uint8_t> row(256 * 4);
        const uint32_t size = width <= 16 ? 16 : 256;
        memcpy(row.data(), converted.data.data(), std::min<size_t>({converted.data.size(), size * 4}));
        const GLuint id = makeTexture();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
        return makeHandle(id, size, 1, 1, GX_TF_RGBA8, W::RGBA8Unorm);
    }
    int pack = 0;
    Format format = chooseFormat(gxFormat, data.data(), data.size(), pack);
    const bool compressed = format.bits == 4;
    const bool swizzled = powerOf2(width) && powerOf2(height);
    if (!swizzled || (compressed && (width < 4 || height < 4))) {
        if (compressed) {  // Rare: as RGBA8
            const auto rgba = convert_texture(gxFormat, width, height, 1, data);
            if (rgba.data.size() >= width * height * 4) {
                return new_static_texture_2d(width, height, 1, GX_TF_RGBA8_PC, {rgba.data.data(), rgba.data.size()}, false, nullptr);
            }
            Log.warn("texture {}x{} of format {} not converted", width, height, gxFormat);
            return {};
        }
        mips = 1;
    }
    const bool cutOut = compressed && gxFormat == GX_TF_CMPR && hasTransparentTexels(data.data(), data.size());
    if (cutOut) {
        format = {SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR, W::BC1RGBAUnorm, 8};
    }
    // Small levels of compressed textures have a block of their own
    uint32_t levels = 0, total = 0, offsets[12];
    for (; levels < std::min(mips, 11u); levels++) {
        const uint32_t w = std::max(width >> levels, 1u), h = std::max(height >> levels, 1u);
        if (levels && (w < 8 || h < 8) && !compressed) break;
        if (levels && compressed && (w < 8 || h < 8)) break;
        offsets[levels] = total;
        total += (swizzled ? w : (w + 7) & ~7) * h * format.bits / 8;
    }
    auto* memory = static_cast<uint8_t*>(vglForceAllocAligned(16, total, GL_TRUE));
    if (!memory) {
        Log.error("no memory for a texture of {} bytes", total);
        return {};
    }
    static std::vector<uint8_t> buffer;  // Writing here and there is slow in the memory of the GPU
    buffer.assign(total, 0);
    const uint8_t* source = data.data();
    for (uint32_t i = 0; i < levels; i++) {
        const uint32_t w = std::max(width >> i, 1u), h = std::max(height >> i, 1u);
        if (cutOut) {
            source = convertCutOutBlocks(source, w, h, Order(w / 4, h / 4, true, 0), reinterpret_cast<uint64_t*>(buffer.data() + offsets[i]));
        } else if (compressed) {
            source = convertBlocks(gxFormat, source, w, h, Order(w / 4, h / 4, true, 0), reinterpret_cast<uint64_t*>(buffer.data() + offsets[i]));
        } else {
            source = convertLevel(gxFormat, pack, source, w, h, Order(w, h, swizzled, (w + 7) & ~7), buffer.data() + offsets[i]);
        }
    }
    memcpy(memory, buffer.data(), total);
    if (buffer.capacity() > 2 * 1024 * 1024) {
        std::vector<uint8_t>().swap(buffer);
    }
    const GLuint id = makeTexture();
    vglSetupTexture(GL_TEXTURE_2D, memory, format.gxm, swizzled ? SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY : SCE_GXM_TEXTURE_LINEAR, width, height,
                    levels);
    return makeHandle(id, width, height, levels, gxFormat, format.kind);
}

TextureHandle new_render_texture(uint32_t width, uint32_t height, u32 gxFormat, const char*) noexcept {
    const GLuint id = makeTexture();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    return makeHandle(id, width, height, 1, gxFormat, W::RGBA8Unorm);
}

TextureHandle new_conv_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label) noexcept {
    const uint32_t size = width << 16 | height;
    for (size_t i = 0; i < spares.size(); i++) {
        if (spares[i].size == size) {
            const auto handle = makeHandle(spares[i].id, width, height, 1, gxFormat, W::RGBA8Unorm);
            handle->texture.gl->framebuffer = spares[i].framebuffer;
            handle->texture.gl->reuse = size;
            spares.erase(spares.begin() + i);
            return handle;
        }
    }
    const auto handle = new_render_texture(width, height, gxFormat, label);
    handle->texture.gl->reuse = size;
    return handle;
}
}  // namespace aurora::gfx
