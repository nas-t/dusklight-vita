// Draws what the command stream of GX asks for: vertices, state of OpenGL, uniforms, frame buffers and their copies.
#include "platform.hpp"
#include "render.hpp"
#include "helpers/batch.hpp"

#include "gfx/depth_peek.hpp"
#include "gfx/recording.hpp"
#include "gfx/resources.hpp"
#include "gfx/tex_copy_conv.hpp"
#include "gfx/tex_palette_conv.hpp"
#include "gfx/texture.hpp"
#include "gx/gx_fmt.hpp"
#include "gx/pipeline.hpp"
#include "gx/texture.hpp"
#include <chrono>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <fmt/format.h>

#include <arm_neon.h>
#include <absl/container/flat_hash_map.h>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>


namespace aurora::gfx {
void convertLater();
}

namespace vita {
using namespace aurora::gx;
int frameBuffers = 0;
int mostFrameBuffers = 38;  // The deleted ones take a few pictures to go
using aurora::Module;
using aurora::Vec4;
namespace gfx = aurora::gfx;

FrameStats frameStats;

int traceDraws = 0, traceLimit = 10, traceFrom = 10, traceTo = 340, traceStep = 10;  // With trace=3 a picture has only the first draws, one time more than the other
namespace {
constexpr Module Log{"vita::draw"};

// --- Memory for one frame ------------------------------------------------------------------------------------------

struct Chunk {
    uint8_t* at = nullptr;
    uint8_t* end = nullptr;
};
constexpr uint32_t ChunkSize = 128 * 1024;
Chunk vertexChunk, indexChunk;

uint8_t* chunkAlloc(Chunk& chunk, uint32_t size) {
    chunk.at = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(chunk.at) + 15) & ~15);
    if (!chunk.at || chunk.at + size > chunk.end) {
        const uint32_t want = std::max(size, ChunkSize);
        chunk.at = static_cast<uint8_t*>(vglAllocFromScratch(want));
        chunk.end = chunk.at + want;
    }
    uint8_t* result = chunk.at;
    chunk.at += size;
    return result;
}

// --- Decoding of vertices ------------------------------------------------------------------------------------------

struct Attribute {
    enum Kind : uint8_t { Index, Position, Normal, Color, Coord } kind;
    uint8_t indexSize;  // 0: the data is in the vertex itself
    uint8_t source;     // Offset in the vertex
    uint8_t target;     // Offset in the new vertex
    uint8_t type, count, frac;
    bool le;
    uint32_t stride;
    const uint8_t* array;
    uint32_t size;
};

struct VertexFormat {
    uint32_t layout = 0, sourceStride = 0, stride = 0;
    int count = 0;
    Attribute attributes[24];
};

template <typename T, bool LE>
inline T load(const uint8_t* p) {
    if constexpr (sizeof(T) == 1) {
        return static_cast<T>(*p);
    } else if constexpr (sizeof(T) == 2) {
        uint16_t v;
        memcpy(&v, p, 2);
        return static_cast<T>(LE ? v : __builtin_bswap16(v));
    } else {
        uint32_t v;
        memcpy(&v, p, 4);
        return std::bit_cast<T>(LE ? v : __builtin_bswap32(v));
    }
}

const uint8_t zeros[64] = {};

// Calls f(source, target) for every vertex
template <typename F>
inline void each(const Attribute& a, const uint8_t* source, uint32_t sourceStride, uint8_t* target, uint32_t stride, int count, F f) {
    source += a.source;
    target += a.target;
    if (a.indexSize == 0) {
        for (int i = 0; i < count; i++, source += sourceStride, target += stride) f(source, target);
        return;
    }
    const uint8_t* array = a.array;
    const uint32_t arrayStride = a.stride, limit = a.size;
    for (int i = 0; i < count; i++, source += sourceStride, target += stride) {
        const uint32_t index = a.indexSize == 1 ? source[0] : source[0] << 8 | source[1];
        const uint32_t offset = index * arrayStride;
        f(offset < limit ? array + offset : zeros, target);
    }
}

template <typename T, bool LE, int N>
void decodeFloats(const Attribute& a, const uint8_t* source, uint32_t sourceStride, uint8_t* target, uint32_t stride, int count) {
    const float scale = std::is_same_v<T, float> ? 1.f : 1.f / static_cast<float>(1u << a.frac);
    const int total = a.kind == Attribute::Position ? 3 : 2;
    each(a, source, sourceStride, target, stride, count, [scale, total](const uint8_t* s, uint8_t* t) {
        float* out = reinterpret_cast<float*>(t);
        for (int i = 0; i < N; i++) {
            if constexpr (std::is_same_v<T, float>) {
                out[i] = load<float, LE>(s + i * 4);
            } else {
                out[i] = static_cast<float>(load<T, LE>(s + i * sizeof(T))) * scale;
            }
        }
        for (int i = N; i < total; i++) out[i] = 0.f;
    });
}

template <typename T, bool LE>
void decodeNormal(const Attribute& a, const uint8_t* source, uint32_t sourceStride, uint8_t* target, uint32_t stride, int count) {
    each(a, source, sourceStride, target, stride, count, [&a](const uint8_t* s, uint8_t* t) {
        int16_t* out = reinterpret_cast<int16_t*>(t);
        for (int i = 0; i < 3; i++) {
            float v;
            if constexpr (std::is_same_v<T, float>) {
                v = load<float, LE>(s + i * 4);
            } else {
                v = static_cast<float>(load<T, LE>(s + i * sizeof(T))) / static_cast<float>(1u << a.frac);
            }
            out[i] = static_cast<int16_t>(std::clamp(v, -1.f, 1.f) * 32767.f);
        }
        out[3] = 0;
    });
}

template <typename Decode>
void dispatch(const Attribute& a, Decode decode) {
    const auto endian = [&]<typename T>(T) {
        a.le ? decode.template operator()<T, true>() : decode.template operator()<T, false>();
    };
    switch (a.type) {
    case GX_U8: endian(uint8_t{}); break;
    case GX_S8: endian(int8_t{}); break;
    case GX_U16: endian(uint16_t{}); break;
    case GX_S16: endian(int16_t{}); break;
    default: endian(float{}); break;
    }
}

void decodeColor(const Attribute& a, const uint8_t* source, uint32_t sourceStride, uint8_t* target, uint32_t stride, int count) {
    const auto word = [le = a.le](const uint8_t* s) { return static_cast<uint32_t>(le ? load<uint16_t, true>(s) : load<uint16_t, false>(s)); };
    const auto run = [&](auto f) { each(a, source, sourceStride, target, stride, count, f); };
    switch (a.type) {
    case GX_RGBA8:
        run([](const uint8_t* s, uint8_t* t) { memcpy(t, s, 4); });
        break;
    case GX_RGB8:
    case GX_RGBX8:
        run([](const uint8_t* s, uint8_t* t) { t[0] = s[0]; t[1] = s[1]; t[2] = s[2]; t[3] = 255; });
        break;
    case GX_RGB565:
        run([word](const uint8_t* s, uint8_t* t) {
            const uint32_t v = word(s);
            t[0] = (v >> 11) * 255 / 31; t[1] = ((v >> 5) & 63) * 255 / 63; t[2] = (v & 31) * 255 / 31; t[3] = 255;
        });
        break;
    case GX_RGBA4:
        run([word](const uint8_t* s, uint8_t* t) {
            const uint32_t v = word(s);
            t[0] = (v >> 12) * 17; t[1] = ((v >> 8) & 15) * 17; t[2] = ((v >> 4) & 15) * 17; t[3] = (v & 15) * 17;
        });
        break;
    default:  // GX_RGBA6
        run([](const uint8_t* s, uint8_t* t) {
            const uint32_t v = s[0] << 16 | s[1] << 8 | s[2];
            for (int i = 0; i < 4; i++) t[i] = ((v >> (18 - 6 * i)) & 63) * 255 / 63;
        });
        break;
    }
}

void decodeAttribute(const Attribute& a, const uint8_t* source, uint32_t sourceStride, uint8_t* target, uint32_t stride, int count) {
    if (a.kind == Attribute::Position && a.indexSize == 0 && a.type == GX_F32 && a.count == 3 && !a.le) {
        source += a.source;
        target += a.target;
        for (int i = 0; i < count; i++, source += sourceStride, target += stride) {
            vst1_u8(target, vrev32_u8(vld1_u8(source)));
            const uint32_t z = load<uint32_t, false>(source + 8);
            memcpy(target + 8, &z, 4);
        }
        return;
    }
    switch (a.kind) {
    case Attribute::Index:
        each(a, source, sourceStride, target, stride, count, [](const uint8_t* s, uint8_t* t) { *t = *s; });
        break;
    case Attribute::Position:
    case Attribute::Coord:
        dispatch(a, [&]<typename T, bool LE>() {
            if (a.count == 3) decodeFloats<T, LE, 3>(a, source, sourceStride, target, stride, count);
            else if (a.count == 2) decodeFloats<T, LE, 2>(a, source, sourceStride, target, stride, count);
            else decodeFloats<T, LE, 1>(a, source, sourceStride, target, stride, count);
        });
        break;
    case Attribute::Normal:
        dispatch(a, [&]<typename T, bool LE>() { decodeNormal<T, LE>(a, source, sourceStride, target, stride, count); });
        break;
    case Attribute::Color:
        decodeColor(a, source, sourceStride, target, stride, count);
        break;
    }
}

// The target lies in memory without a cache, so vertices are put together somewhere else
void decodeVertices(const VertexFormat& format, const uint8_t* source, uint8_t* target, uint32_t count) {
    alignas(16) uint8_t buffer[8192];
    const uint32_t block = sizeof(buffer) / format.stride;
    // Many vertices that take their normals and coordinates from a small array: convert the array instead
    static uint64_t tables[4][256];
    const uint64_t* tableOf[24] = {};
    int used = 0;
    if (count > 256) {
        for (int i = 0; i < format.count && used < 4; i++) {
            const auto& a = format.attributes[i];
            if ((a.kind != Attribute::Normal && a.kind != Attribute::Coord) || a.indexSize != 1 || !a.stride) continue;
            uint8_t indices[256];
            for (int k = 0; k < 256; k++) indices[k] = k;
            Attribute whole = a;
            whole.source = whole.target = 0;
            const uint32_t n = std::min(256u, a.size / a.stride + 1);
            decodeAttribute(whole, indices, 1, reinterpret_cast<uint8_t*>(tables[used]), 8, n);
            if (n < 256) memset(tables[used] + n, 0, (256 - n) * 8);
            tableOf[i] = tables[used++];
        }
    }
    // Grass and flowers: position and color in the vertex, normal and coordinate from tables. In one go, since there is
    // so much of it.
    const auto& f = format.attributes;
    if (count > 256 && format.count == 4 && format.stride == 32 && f[0].kind == Attribute::Position && !f[0].indexSize &&
        f[0].type == GX_F32 && f[0].count == 3 && !f[0].le && tableOf[1] && f[1].kind == Attribute::Normal &&
        f[2].kind == Attribute::Color && !f[2].indexSize && f[2].type == GX_RGBA8 && tableOf[3] && f[1].target == 12 &&
        f[2].target == 20 && f[3].target == 24) {
        const uint32_t normal = f[1].source, color = f[2].source, coord = f[3].source, step = format.sourceStride;
        const uint64_t *normals = tableOf[1], *coords = tableOf[3];
        const uint8_t* p = source + f[0].source;
        for (uint32_t i = 0; i < count; i++, p += step, source += step, target += 32) {
            __builtin_prefetch(p + 160);
            uint32_t out[8];
            vst1_u8(reinterpret_cast<uint8_t*>(out), vrev32_u8(vld1_u8(p)));
            uint32_t z, rgba;
            memcpy(&z, p + 8, 4);
            memcpy(&rgba, source + color, 4);
            const uint64_t n = normals[source[normal]];
            out[2] = __builtin_bswap32(z);
            out[3] = static_cast<uint32_t>(n);
            out[4] = static_cast<uint32_t>(n >> 32);
            out[5] = rgba;
            const uint32x2_t c = vld1_u32(reinterpret_cast<const uint32_t*>(&coords[source[coord]]));
            vst1q_u32(reinterpret_cast<uint32_t*>(target), vld1q_u32(out));
            vst1q_u32(reinterpret_cast<uint32_t*>(target + 16), vcombine_u32(vld1_u32(out + 4), c));
        }
        return;
    }
    // Flowers: the same with a color from an array and one in the vertex
    if (count > 256 && format.count == 5 && format.stride == 36 && f[0].kind == Attribute::Position && !f[0].indexSize &&
        f[0].type == GX_F32 && f[0].count == 3 && !f[0].le && tableOf[1] && f[1].kind == Attribute::Normal &&
        f[2].kind == Attribute::Color && f[2].indexSize == 1 && f[2].stride && f[3].kind == Attribute::Color && !f[3].indexSize &&
        f[3].type == GX_RGBA8 && tableOf[4] && f[1].target == 12 && f[2].target == 20 && f[3].target == 24 && f[4].target == 28) {
        static uint32_t colors[256];
        uint8_t indices[256];
        for (int k = 0; k < 256; k++) indices[k] = k;
        Attribute whole = f[2];
        whole.source = whole.target = 0;
        const uint32_t known = std::min(256u, whole.size / whole.stride + 1);
        memset(colors, 0, sizeof(colors));
        decodeAttribute(whole, indices, 1, reinterpret_cast<uint8_t*>(colors), 4, known);
        const uint32_t normal = f[1].source, color0 = f[2].source, color1 = f[3].source, coord = f[4].source;
        const uint32_t step = format.sourceStride;
        const uint64_t *normals = tableOf[1], *coords = tableOf[4];
        const uint8_t* p = source + f[0].source;
        for (uint32_t i = 0; i < count; i++, p += step, source += step, target += 36) {
            __builtin_prefetch(p + 160);
            uint32_t out[9];
            vst1_u8(reinterpret_cast<uint8_t*>(out), vrev32_u8(vld1_u8(p)));
            uint32_t z;
            memcpy(&z, p + 8, 4);
            out[2] = __builtin_bswap32(z);
            memcpy(out + 3, &normals[source[normal]], 8);
            out[5] = colors[source[color0]];
            memcpy(out + 6, source + color1, 4);
            memcpy(out + 7, &coords[source[coord]], 8);
            memcpy(target, out, 36);
        }
        return;
    }
    while (count) {
        const uint32_t n = std::min(count, block);
        if (format.layout & LayoutIndex0) {  // Not every byte gets a value
            memset(buffer, 0, n * format.stride);
        }
        for (int i = 0; i < format.count; i++) {
            const auto& a = format.attributes[i];
            if (const uint64_t* table = tableOf[i]) {
                const uint8_t* s = source + a.source;
                uint8_t* t = buffer + a.target;
                for (uint32_t k = 0; k < n; k++, s += format.sourceStride, t += format.stride) memcpy(t, &table[*s], 8);
                continue;
            }
            decodeAttribute(a, source, format.sourceStride, buffer, format.stride, n);
        }
        memcpy(target, buffer, n * format.stride);
        source += n * format.sourceStride;
        target += n * format.stride;
        count -= n;
    }
}

void readFormat(VertexFormat& out, GXVtxFmt fmt) {
    const auto& state = g_gxState;
    const auto& formats = state.vtxFmts[fmt].attrs;
    uint32_t layout = 0;
    const auto has = [&](int attr) { return state.vtxDesc[attr] != GX_NONE; };
    for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX2MTXIDX; i++) {
        if (has(i)) layout |= LayoutIndex0;
    }
    for (int i = GX_VA_TEX3MTXIDX; i <= GX_VA_TEX6MTXIDX; i++) {
        if (has(i)) layout |= LayoutIndex1;
    }
    if (has(GX_VA_NRM)) {
        layout |= LayoutNormal | (comp_cnt_count(GX_VA_NRM, formats[GX_VA_NRM].cnt) == 9 ? LayoutNbt : 0);
    }
    for (int i = 0; i < 2; i++) {
        if (has(GX_VA_CLR0 + i)) layout |= LayoutColor0 << i;
    }
    for (int i = 0; i < 8; i++) {
        if (has(GX_VA_TEX0 + i)) layout |= LayoutTex0 << i;
    }
    out.layout = layout;
    out.stride = layoutStride(layout);
    out.count = 0;

    uint32_t source = 0, target = 12;
    const uint32_t index0 = target;
    if (layout & LayoutIndex0) target += 4;
    const uint32_t index1 = target;
    if (layout & LayoutIndex1) target += 4;
    for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; i++) {
        const auto attr = static_cast<GXAttr>(i);
        const auto type = state.vtxDesc[i];
        if (type == GX_NONE) {
            continue;
        }
        Attribute a{};
        a.source = source;
        a.type = formats[i].type;
        a.frac = formats[i].frac;
        a.indexSize = type == GX_INDEX8 ? 1 : type == GX_INDEX16 ? 2 : 0;
        const uint32_t componentSize = comp_type_size(attr, formats[i].type);
        a.count = comp_cnt_count(attr, formats[i].cnt);
        if (a.indexSize) {
            a.array = static_cast<const uint8_t*>(state.arrays[i].data);
            a.size = a.array ? state.arrays[i].size : 0;
            a.stride = state.arrays[i].stride;
            a.le = state.arrays[i].le;
            source += a.indexSize;
        } else {
            source += componentSize * a.count;
        }
        if (i <= GX_VA_TEX7MTXIDX) {
            a.kind = Attribute::Index;
            const int n = i - GX_VA_PNMTXIDX;  // 0: position, then the texture matrices
            if (n > 7) continue;
            a.target = n < 4 ? index0 + n : index1 + n - 4;
        } else if (i == GX_VA_POS) {
            a.kind = Attribute::Position;
            a.target = 0;
        } else if (i == GX_VA_NRM) {
            a.kind = Attribute::Normal;
            a.target = target;
            target += 8;
            if (a.count == 9) {
                // Three normals: behind each other, or with an index for each
                const bool three = formats[i].cnt == GX_NRM_NBT3 && a.indexSize;
                a.count = 3;
                for (int k = 1; k < 3; k++) {
                    Attribute b = a;
                    b.target = target;
                    target += 8;
                    if (three) b.source += k * a.indexSize;
                    if (a.indexSize) {
                        b.array += k * 3 * componentSize;
                        b.size = b.size > k * 3 * componentSize ? b.size - k * 3 * componentSize : 0;
                    } else {
                        b.source += k * 3 * componentSize;
                    }
                    out.attributes[out.count++] = b;
                }
                if (three) source += 2 * a.indexSize;
            }
        } else if (i <= GX_VA_CLR1) {
            a.kind = Attribute::Color;
            a.target = target;
            target += 4;
        } else {
            a.kind = Attribute::Coord;
            a.target = target;
            target += 8;
        }
        out.attributes[out.count++] = a;
    }
    out.sourceStride = source;
}

// --- Indices -------------------------------------------------------------------------------------------------------

uint32_t indexCount(GXPrimitive prim, uint32_t n) {
    switch (prim) {
    case GX_QUADS: return n / 4 * 6;
    case GX_TRIANGLES: return n / 3 * 3;
    case GX_TRIANGLEFAN:
    case GX_TRIANGLESTRIP: return n < 3 ? 0 : (n - 2) * 3;
    default: return 0;
    }
}

void makeIndices(uint16_t* out, GXPrimitive prim, uint32_t base, uint32_t n) {
    const auto triangle = [&](uint32_t a, uint32_t b, uint32_t c) {
        *out++ = base + a;
        *out++ = base + b;
        *out++ = base + c;
    };
    switch (prim) {
    case GX_QUADS:
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            triangle(i, i + 1, i + 2);
            triangle(i + 2, i + 3, i);
        }
        break;
    case GX_TRIANGLES:
        for (uint32_t i = 0; i + 2 < n; i += 3) triangle(i, i + 1, i + 2);
        break;
    case GX_TRIANGLEFAN:
        for (uint32_t i = 2; i < n; i++) triangle(0, i - 1, i);
        break;
    case GX_TRIANGLESTRIP:
        for (uint32_t i = 2; i < n; i++) i & 1 ? triangle(i - 1, i - 2, i) : triangle(i - 2, i - 1, i);
        break;
    default:
        break;
    }
}

// --- Models that stay in memory ------------------------------------------------------------------------------------

struct Mesh {
    uint8_t* memory = nullptr;  // Indices, then vertices
    uint32_t vertexOffset = 0, indices = 0, bytes = 0;
    uint64_t check = 0;
    uint32_t lastFrame = 0;
    uint8_t changes = 0;  // In a row
};
absl::flat_hash_map<uint64_t, Mesh> meshes;
uint32_t meshMemory = 0;
uint32_t frame = 1;

struct Checked {
    uint32_t frame = 0, same = 0;
    uint64_t sample = 0, value = 0;
};
absl::flat_hash_map<uint64_t, Checked> checks;  // Of arrays, once in a frame

// Every sample is a cache miss, so not too many
uint64_t sampleHash(const uint8_t* data, uint32_t size, uint32_t samples = 16) {
    if (size <= 256) {
        return XXH3_64bits(data, size);
    }
    uint32_t words[16];
    const uint32_t step = (size - 4) / (samples - 1);
    for (uint32_t i = 0; i < samples; i++) {
        __builtin_prefetch(data + (i + 2) * step);
        memcpy(&words[i], data + i * step, 4);
    }
    return XXH3_64bits_withSeed(words, samples * 4, size);
}

// The game moves the vertices of some models itself. Arrays that have not changed for a while get
// a complete check only now and then.
uint64_t checkArray(const uint8_t* data, uint32_t size) {
    auto& entry = checks[static_cast<uint64_t>(size) << 32 | reinterpret_cast<uintptr_t>(data)];
    if (entry.frame != frame) {
        const uint64_t sample = sampleHash(data, size);
        const bool first = entry.frame == 0;
        entry.frame = frame;
        if (first || sample != entry.sample || entry.same < 30 || (frame + (reinterpret_cast<uintptr_t>(data) >> 5)) % 16 == 0) {
            const uint64_t value = XXH3_64bits(data, size);
            entry.same = !first && value == entry.value ? entry.same + 1 : 0;
            entry.value = value;
            entry.sample = sample;
        }
    }
    return entry.value;
}

const Mesh* findMesh(const VertexFormat& format, GXPrimitive prim, uint32_t vertexCount, const uint8_t* vertices,
                     const uint16_t* indices, uint32_t indicesCount) {
    uint32_t key[16 + 24 * 5], n = 0;
    key[n++] = reinterpret_cast<uintptr_t>(vertices);
    key[n++] = vertexCount;
    key[n++] = indicesCount;
    key[n++] = prim;
    key[n++] = format.layout;
    for (int i = 0; i < format.count; i++) {
        const auto& a = format.attributes[i];
        key[n++] = a.kind | a.indexSize << 8 | a.source << 16 | a.target << 24;
        key[n++] = a.type | a.count << 8 | a.frac << 16 | a.le << 24;
        if (a.indexSize) {
            key[n++] = reinterpret_cast<uintptr_t>(a.array);
            key[n++] = a.stride;
        }
    }
    auto& mesh = meshes[XXH3_64bits(key, n * 4)];
    if (mesh.lastFrame == frame) {
        return mesh.memory ? &mesh : nullptr;
    }
    uint64_t check = sampleHash(vertices, vertexCount * format.sourceStride, 8);
    for (int i = 0; i < format.count; i++) {
        const auto& a = format.attributes[i];
        if (a.indexSize && a.size) {
            check = check * 31 + checkArray(a.array, a.size);
        }
    }
    mesh.lastFrame = frame;
    if (mesh.check == check) {
        mesh.changes = 0;
        if (mesh.memory) {
            return &mesh;
        }
    } else if (mesh.check != 0 && mesh.changes < 4) {
        mesh.changes++;
    }
    mesh.check = check;
    if (mesh.changes >= 4) {  // Changes all the time
        if (mesh.memory) {
            vglLazyFree(mesh.memory);
            meshMemory -= mesh.bytes;
            mesh.memory = nullptr;
        }
        return nullptr;
    }
    Timed time(Part::Geometry);
    frameStats.meshBuilds++;
    if (mesh.memory) {
        vglLazyFree(mesh.memory);
        meshMemory -= mesh.bytes;
    }
    mesh.indices = indices ? indicesCount : indexCount(prim, vertexCount);
    mesh.vertexOffset = (mesh.indices * 2 + 15) & ~15;
    mesh.bytes = mesh.vertexOffset + vertexCount * format.stride;
    mesh.memory = static_cast<uint8_t*>(vglForceAllocAligned(16, mesh.bytes, GL_TRUE));
    if (!mesh.memory) {
        Log.error("no memory for a model of {} bytes", mesh.bytes);
        mesh.bytes = 0;
        return nullptr;
    }
    meshMemory += mesh.bytes;
    if (indices) {
        memcpy(mesh.memory, indices, mesh.indices * 2);
    } else {
        makeIndices(reinterpret_cast<uint16_t*>(mesh.memory), prim, 0, vertexCount);
    }
    decodeVertices(format, vertices, mesh.memory + mesh.vertexOffset, vertexCount);
    return &mesh;
}

void cleanMeshes() {
    const uint32_t idle = meshMemory > 24 * 1024 * 1024 ? 30 : 300;
    for (auto it = meshes.begin(); it != meshes.end();) {
        if (frame - it->second.lastFrame > idle) {
            if (it->second.memory) {
                vglLazyFree(it->second.memory);
                meshMemory -= it->second.bytes;
            }
            meshes.erase(it++);
        } else {
            ++it;
        }
    }
    absl::erase_if(checks, [](const auto& item) { return frame - item.second.frame > 60; });
}

// --- State ---------------------------------------------------------------------------------------------------------

struct Target {
    GLuint framebuffer = 0;
    GLuint color = 0, depth = 0;  // Textures
    uint32_t width = 0, height = 0;
    uint32_t frame = 0;  // Last used, for those of offscreens
};
Target efb;
bool efbIsDisplay = false;
Target* target = &efb;
int noDepths = 0;           // 1: from the next scene on the picture probably needs its depths no more, 2: that scene has begun
uint32_t depthsWanted = 0;  // When that was wrong
bool clearWaits = false;  // The picture gets cleared when something is drawn, since that may first happen elsewhere
std::list<Target> offscreens;  // Their addresses stay
Target peeks[3];

struct Applied {  // What OpenGL knows
    GLuint program = ~0u;
    uint32_t blend = ~0u, depth = ~0u, mask = ~0u, cull = ~0u;
    float offset = 0, offsetScale = 0;
    int scissor[4] = {-1, -1, -1, -1};
} applied;

gfx::Viewport viewport{0.f, 0.f, 640.f, 448.f, 0.f, 1.f};
gfx::ClipRect scissor{0, 0, 640, 448};

struct Draw {  // The state of the last draw
    PipelineConfig config{};
    const Program* program = nullptr;
    const Program* base = nullptr;  // The program, or the one it is a kind of for what lies behind water
    unsigned sameLights = 0;
    GLuint id = 0;  // Of the program, or of its variant for the constants
    GXVtxFmt fmt = GX_MAX_VTXFMT;
    uint8_t lineMode = 0;
    uint64_t bindGeneration = 0;
    uint32_t vertexGeneration = 0;
    uint32_t attributeHash[2] = {};
    VertexFormat format;
    bool replaceAlpha = false;
    bool copies = false;
} current;

alignas(16) float vertexUniforms[256][4];
alignas(16) float fragmentUniforms[64][4];
uint32_t vertexUniformSize = 0, fragmentUniformSize = 0;

struct Batch {  // Draws that wait, because more of the same may follow
    uint8_t* vertices = nullptr;
    uint16_t* indices = nullptr;
    uint32_t vertexCount = 0, indexCount = 0;
} batch;

void useProgram(GLuint id) {
    if (applied.program != id) {
        applied.program = id;
        glUseProgram(id);
    }
}

bool sky = false;

void applyViewport() {
    if (sky) {
        vglDirectViewport(viewport.left + viewport.width * 0.5f, viewport.width * 0.5f, viewport.top + viewport.height * 0.5f,
                          viewport.height * -0.5f, 1.f, 0.f);
        return;
    }
    vglDirectViewport(viewport.left + viewport.width * 0.5f, viewport.width * 0.5f, viewport.top + viewport.height * 0.5f,
                      viewport.height * -0.5f, (viewport.znear + viewport.zfar) * 0.5f, (viewport.zfar - viewport.znear) * 0.5f);
}

void setScissor(int x, int y, int w, int h) {  // y from the top
    const int right = std::clamp(x + w, 0, static_cast<int>(target->width)), bottom = std::clamp(y + h, 0, static_cast<int>(target->height));
    x = std::clamp(x, 0, right);
    y = std::clamp(y, 0, bottom);
    w = right - x;
    h = bottom - y;
    if (applied.scissor[0] == x && applied.scissor[1] == y && applied.scissor[2] == w && applied.scissor[3] == h) {
        return;
    }
    const int values[] = {x, y, w, h};
    memcpy(applied.scissor, values, sizeof(values));
    if (x <= 0 && y <= 0 && x + w >= static_cast<int>(target->width) && y + h >= static_cast<int>(target->height)) {
        glDisable(GL_SCISSOR_TEST);
    } else {
        glScissor(x, target->height - y - h, w, h);
        glEnable(GL_SCISSOR_TEST);
    }
}

GLenum blendFactor(GXBlendFactor factor, bool isTarget) {
    switch (factor) {
    case GX_BL_ZERO: return GL_ZERO;
    case GX_BL_ONE: return GL_ONE;
    case GX_BL_SRCCLR: return isTarget ? GL_SRC_COLOR : GL_DST_COLOR;
    case GX_BL_INVSRCCLR: return isTarget ? GL_ONE_MINUS_SRC_COLOR : GL_ONE_MINUS_DST_COLOR;
    case GX_BL_SRCALPHA: return GL_SRC_ALPHA;
    case GX_BL_INVSRCALPHA: return GL_ONE_MINUS_SRC_ALPHA;
    case GX_BL_DSTALPHA: return GL_DST_ALPHA;
    default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

bool blendUsesAlpha(const PipelineConfig& c) {
    const auto uses = [](GXBlendFactor f) { return f == GX_BL_SRCALPHA || f == GX_BL_INVSRCALPHA; };
    return c.blendMode == GX_BM_BLEND && (uses(c.blendFacSrc) || uses(c.blendFacDst));
}

// The GPU keeps the depths of a scene in its own memory. To load and to store those of the whole picture costs time that a
// scene without any depth test can do without.
bool depthNotLoaded = false;  // The open scene of the picture has no depths

void needDepths() {
    if (depthNotLoaded && target == &efb) {
        depthNotLoaded = false;
        noDepths = 0;
        depthsWanted = frame;
        vglSetFramebufferStoreLoadMode(efb.framebuffer, GL_TRUE, GL_TRUE);  // Ends the scene
        frameStats.copies++;
    }
}

bool isOpaque(const PipelineConfig& c) {
    return c.blendMode == GX_BM_NONE || (c.blendMode == GX_BM_BLEND && c.blendFacSrc == GX_BL_ONE && c.blendFacDst == GX_BL_ZERO);
}

void applyState(const PipelineConfig& c) {
    // GX can write a fixed alpha and still blend with the alpha of the source. The Vita can't, except for 0.
    const bool fixedAlpha = c.dstAlpha != UINT32_MAX;
    const bool conflict = fixedAlpha && !current.replaceAlpha;
    const bool alphaMask = c.alphaUpdate && !(conflict && c.dstAlpha != 0);
    const uint32_t mask = (c.colorUpdate ? 1 : 0) | (alphaMask ? 2 : 0);
    if (applied.mask != mask) {
        applied.mask = mask;
        glColorMask(c.colorUpdate, c.colorUpdate, c.colorUpdate, alphaMask);
    }
    const uint32_t blend = c.blendMode | c.blendFacSrc << 4 | c.blendFacDst << 8 | c.blendOp << 12 | fixedAlpha << 16 | conflict << 17;
    if (applied.blend != blend) {
        applied.blend = blend;
        GLenum source = GL_ONE, destination = GL_ZERO, equation = GL_FUNC_ADD;
        if (c.blendMode == GX_BM_BLEND) {
            source = blendFactor(c.blendFacSrc, false);
            destination = blendFactor(c.blendFacDst, true);
        } else if (c.blendMode == GX_BM_SUBTRACT) {
            destination = GL_ONE;
            equation = GL_FUNC_REVERSE_SUBTRACT;
        } else if (c.blendMode == GX_BM_LOGIC) {
            if (c.blendOp == GX_LO_CLEAR) source = GL_ZERO;
            if (c.blendOp == GX_LO_NOOP) source = GL_ZERO, destination = GL_ONE;
        }
        if (source == GL_ONE && destination == GL_ZERO && !conflict) {
            glDisable(GL_BLEND);
        } else {
            glEnable(GL_BLEND);
            glBlendEquationSeparate(equation, fixedAlpha ? GL_FUNC_ADD : equation);
            glBlendFuncSeparate(source, destination, conflict ? GL_ZERO : fixedAlpha ? GL_ONE : source, fixedAlpha ? GL_ZERO : destination);
        }
    }
    const uint32_t depth = sky ? 1 | GX_LEQUAL << 1 : c.depthCompare ? 1 | c.depthFunc << 1 | c.depthUpdate << 8 : 0;
    if (depth && (depth >> 8 || (depth >> 1 & 7) != GX_ALWAYS)) {
        needDepths();
    }
    if (applied.depth != depth) {
        applied.depth = depth;
        if (sky) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL);
            glDepthMask(GL_FALSE);
        } else if (c.depthCompare) {
            static const GLenum functions[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(functions[c.depthFunc & 7]);
            glDepthMask(c.depthUpdate);
        } else {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
        }
    }
    if (applied.cull != static_cast<uint32_t>(c.cullMode)) {
        applied.cull = c.cullMode;
        if (c.cullMode == GX_CULL_NONE) {
            glDisable(GL_CULL_FACE);
        } else {
            glFrontFace(GL_CW);
            glCullFace(c.cullMode == GX_CULL_FRONT ? GL_FRONT : GL_BACK);
            glEnable(GL_CULL_FACE);
        }
    }
    const float offset = std::bit_cast<float>(c.polygonOffsetBits), scale = std::bit_cast<float>(c.polygonOffsetScaleBits);
    if (applied.offset != offset || applied.offsetScale != scale) {
        applied.offset = offset;
        applied.offsetScale = scale;
        if (offset == 0.f && scale == 0.f) {
            glDisable(GL_POLYGON_OFFSET_FILL);
        } else {
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(scale, offset);
        }
    }
}

// --- Uniforms ------------------------------------------------------------------------------------------------------

inline void copyRows(float (*out)[4], const void* data, unsigned rows) { memcpy(out, data, rows * 16); }

void put(float* out, float x, float y, float z, float w) {
    out[0] = x;
    out[1] = y;
    out[2] = z;
    out[3] = w;
}

float texOffset(GXTexOffset offset) {
    static const float values[] = {0.f, 1.f / 16, 1.f / 8, 1.f / 4, 1.f / 2, 1.f};
    return values[std::min<unsigned>(offset, 5)];
}

void fillLight(float (*out)[4], const Light& light) { memcpy(out, &light, sizeof(Light)); }

void fillUniforms(const Program& program) {
    const auto& s = g_gxState;
    vertexUniformSize = program.vertexSize;
    for (const auto& item : program.vertex) {
        float(*out)[4] = &vertexUniforms[item.reg];
        switch (item.kind) {
        case Uni::Projection:
            copyRows(out, &s.proj, 4);
            break;
        case Uni::CurrentPos:
            copyRows(out, &s.pnMtx[s.currentPnMtx].pos, 3);
            break;
        case Uni::AllPosTex:
            for (unsigned i = 0; i < MaxPnMtx; i++) copyRows(out + i * 3, &s.pnMtx[i].pos, 3);
            copyRows(out + 30, &s.texMtxs[0], 30);
            break;
        case Uni::CurrentNrm:
            copyRows(out, &s.pnMtx[s.currentPnMtx].nrm, 3);
            break;
        case Uni::AllNrm:
            for (unsigned i = 0; i < MaxPnMtx; i++) copyRows(out + i * 3, &s.pnMtx[i].nrm, 3);
            break;
        case Uni::TexMtx:
            if (item.index < 10) copyRows(out, &s.pnMtx[item.index].pos, 3);
            else if (item.index < 20) copyRows(out, &s.texMtxs[item.index - 10], 3);
            break;
        case Uni::PostMtx:
            if (item.index < MaxPTTexMtx) copyRows(out, &s.ptTexMtxs[item.index], 3);
            break;
        case Uni::MatColor:
            copyRows(out, &s.colorChannelState[item.index].matColor, 1);
            break;
        case Uni::AmbColor:
            copyRows(out, &s.colorChannelState[item.index].ambColor, 1);
            break;
        case Uni::Line: {
            const float width = std::max(viewport.width, 1.f), height = std::max(viewport.height, 1.f);
            const float scale = std::min(width / std::max(s.logicalViewport.width, 1.f), height / std::max(s.logicalViewport.height, 1.f));
            const bool points = current.lineMode == 3;
            const float size = std::max<float>(points ? s.pointSize : s.lineWidth, 1.f) / 6.f * scale;
            put(out[0], size / width, size / height, texOffset(points ? s.pointTexOffset : s.lineTexOffset), 0.f);
            break;
        }
        case Uni::LineMask:
            for (unsigned i = 0; i < 8; i++) {
                out[i / 4][i % 4] = (current.lineMode == 3 ? s.texCoordScales[i].pointOffset : s.texCoordScales[i].lineOffset) ? 1.f : 0.f;
            }
            break;
        case Uni::Fog: {
            const float range = viewport.zfar - viewport.znear;
            put(out[0], s.fog.a, (s.fog.type & 8) ? viewport.zfar : s.fog.b - viewport.zfar, range, s.fog.c);
            break;
        }
        case Uni::LightPos:
            copyRows(out, &s.lights[item.index].pos, 1);
            break;
        case Uni::Lights: {
            const auto mask = s.colorChannelState[item.index].lightMask;
            unsigned count = 0;
            // Black lights often have an alpha, which matters only where alpha is lit
            const bool colorLit = item.index < 2, alphaLit = !colorLit || s.colorChannelConfig[item.index + 2].lightingEnabled;
            for (unsigned i = 0; i < GX::MaxLights; i++) {
                const auto& color = s.lights[i].color;
                if (mask.test(i) && ((colorLit && (color[0] != 0.f || color[1] != 0.f || color[2] != 0.f)) || (alphaLit && color[3] != 0.f))) {
                    fillLight(out + 1 + count * 5, s.lights[i]);
                    count++;
                }
            }
            put(out[0], count, 0.f, 0.f, 0.f);
            if (&item == &program.vertex.back()) {
                vertexUniformSize = item.reg + 1 + count * 5;
            }
            break;
        }
        default:
            break;
        }
    }
    fragmentUniformSize = program.fragmentSize;
    for (const auto& item : program.fragment) {
        float* out = fragmentUniforms[item.reg];
        switch (item.kind) {
        case Uni::TevReg:
            memcpy(out, &s.colorRegs[item.index], 16);
            break;
        case Uni::TevRegWrapped:
            for (int i = 0; i < 4; i++) {
                out[i] = static_cast<float>(static_cast<int>(std::floor(s.colorRegs[item.index][i] * 255.f + 0.5f)) & 255) / 255.f;
            }
            break;
        case Uni::KColor:
            memcpy(out, &s.kcolors[item.index], 16);
            break;
        case Uni::FogColor:
            put(out, s.fog.color[0], s.fog.color[1], s.fog.color[2], 0.f);
            break;
        case Uni::TexScale:
            put(out, s.texCoordScales[item.index].scaleS + 1.f, s.texCoordScales[item.index].scaleT + 1.f, 0.f, 0.f);
            break;
        case Uni::TexSize: {
            const auto& texture = s.textures[item.index].texObj;
            const float width = std::max(texture.width(), 1u), height = std::max(texture.height(), 1u);
            put(out, width, height, 1.f / width, 1.f / height);
            break;
        }
        case Uni::IndMtx: {
            const auto& m = s.indTexMtxs[item.index];
            put(out, m.mtx.m0.x, m.mtx.m0.y, m.mtx.m1.x, m.mtx.m1.y);
            put(out + 4, m.mtx.m2.x, m.mtx.m2.y, std::exp2f(m.scaleExp), 0.f);
            break;
        }
        case Uni::DstAlpha:
            put(out, static_cast<float>(current.config.dstAlpha & 255) / 255.f, 0.f, 0.f, 0.f);
            break;
        default:
            break;
        }
    }
}

void noteUniforms(uint32_t count) {
    static uint32_t noted = 0;
    const SceUID file = sceIoOpen(DATA_DIR "/uniforms.txt", SCE_O_WRONLY | SCE_O_CREAT | (noted == frame ? SCE_O_APPEND : SCE_O_TRUNC), 0777);
    noted = frame;
    std::string text = fmt::format("program {} {}x{} indices {} blend {:x} depth {:x}\n", current.program->number, target->width, target->height, count,
                                   applied.blend, applied.depth);
    for (const auto& item : current.program->fragment) {
        const float* v = &fragmentUniforms[0][0] + item.reg * 4;
        text += fmt::format("  f{} kind {} {}: {} {} {} {}\n", item.reg, int(item.kind) - int(Uni::TevReg), item.index, v[0], v[1], v[2], v[3]);
    }
    sceIoWrite(file, text.data(), text.size());
    sceIoClose(file);
}

void drawNow(const void* vertices, const uint16_t* indices, uint32_t count, const void* copies = nullptr, uint32_t copyCount = 1) {
    frameStats.draws++;
    applyViewport();
    if (options.trace) {
        if (options.trace == 2 || traceSplit) glFlush();  // A scene for each draw
        if (options.trace == 3) {
            if (frame % 300 == 0) noteUniforms(count);
            if (target == &efb && ++traceDraws > traceLimit) return;
        }
        const uint32_t tag = (current.id == current.program->id ? 0 : 1 << 19) | current.program->number << 20 | count;
        const uint32_t state = applied.mask << 28 | (applied.blend & 0xfffff) | (applied.depth & 1) << 24 | (applied.depth >> 8 & 1) << 25;
        vglTagScene(uint64_t(state) << 32 | tag);
    }
    vglDrawProgramDirectInstanced(current.id, vertices, indices, count, copies, copyCount, vertexUniforms,
                                  vertexUniformSize * 16, fragmentUniforms, fragmentUniformSize * 16);
}

void copyLater(bool now, bool distances = false);
struct {  // The last copy of the picture that was made when something needed it
    std::weak_ptr<wgpu::GlTexture> gl;
    bool distances = false;  // Its alpha is how far away things are
} sceneCopy;
struct {
    gfx::TextureHandle texture;  // None if no copy waits
    gfx::ClipRect rect;
    int kind;
} waitingCopy;

// Which texture map of the program is the copy of the picture and gets moved by waves, or -1
int movedCopy(const Program& program) {
    if (!program.movedMaps || waterTakesAll || target != &efb || depthNotLoaded || g_gxState.projType != GX_PERSPECTIVE) {
        return -1;
    }
    const auto known = sceneCopy.distances ? sceneCopy.gl.lock() : nullptr;
    for (unsigned i = 0; i < MaxTextures; i++) {
        const auto& ref = g_gxState.textures[i].ref;
        if ((program.movedMaps >> i & 1) && ref) {
            if (waitingCopy.texture ? ref == waitingCopy.texture && (waitingCopy.kind & 0xff) == GX_TF_RGBA8 : known && ref->texture.gl == known) return i;
        }
    }
    return -1;
}

// Brings OpenGL into the state of GX. Returns false if nothing can be drawn.
bool prepare(GXPrimitive prim, GXVtxFmt fmt, bool copies = false) {
    auto& state = g_gxState;
    const uint8_t lineMode = prim == GX_LINES ? 1 : prim == GX_LINESTRIP ? 2 : prim == GX_POINTS ? 3 : 0;
    const bool samePipeline = current.program && !(state.dirty & (DirtyPipeline | DirtyImmediates)) && current.fmt == fmt &&
                              current.lineMode == lineMode && current.copies == copies;
    if (samePipeline && state.dirty == 0 && current.bindGeneration == texture::current_bind_generation()) {
        return current.program->usable;
    }
    flushDraws();
    if (!samePipeline) {
        const bool sameVertices = current.fmt == fmt && current.vertexGeneration == state.vertexGeneration;
        populate_pipeline_config(current.config, prim, fmt, sameVertices);
        current.fmt = fmt;
        current.lineMode = lineMode;
        current.copies = copies;
        if (!sameVertices) {
            readFormat(current.format, fmt);
            current.vertexGeneration = state.vertexGeneration;
            current.attributeHash[0] = current.attributeHash[1] = 0;
        }
        auto& c = current.config;
        if (target == &efb && !c.alphaUpdate && c.colorUpdate && isOpaque(c)) {
            // Keeping the old alpha would make the surface see-through for the GPU, which then also draws everything behind it.
            // The game leaves the alpha of the picture as it was cleared, so this writes the same value again.
            c.alphaUpdate = true;
            c.dstAlpha = static_cast<uint32_t>(state.clearColor[3] * 255.f + 0.5f);
        }
        current.replaceAlpha = c.dstAlpha != UINT32_MAX && !blendUsesAlpha(c);
        unsigned sameLights = copies ? 4 : 0;
        for (int i = 0; i < 2; i++) {
            if (state.colorChannelState[i].lightMask == state.colorChannelState[i + 2].lightMask) sameLights |= 1 << i;
        }
        current.sameLights = sameLights;
        current.base = &findProgram(c.shaderConfig, current.attributeHash, current.replaceAlpha, sameLights, target != &efb);
    }
    current.program = current.base;
    if (!current.program->usable) {
        state.dirty = 0;
        return false;
    }
    resolve_sampled_textures(current.program->info);
    bool behind = false;
    if (const int map = movedCopy(*current.base); map >= 0) {
        const auto& program = findProgram(current.config.shaderConfig, current.attributeHash, current.replaceAlpha, current.sameLights | 8 | map << 4, false);
        if (program.usable) {
            current.program = &program;
            behind = true;
        }
    }
    useProgram(current.program->id);
    if (waitingCopy.texture) {
        for (unsigned i = 0; i < MaxTextures; i++) {
            if (waitingCopy.texture && current.program->info.sampledTextures.test(i) && state.textures[i].ref == waitingCopy.texture) {
                copyLater(true, behind);
                useProgram(current.program->id);
            }
        }
    }
    current.bindGeneration = texture::current_bind_generation();
    const auto& info = current.program->info;
    for (unsigned i = 0; i < MaxTextures; i++) {
        if (info.sampledTextures.test(i)) {
            bindTexture(i, state.textures[i]);
        }
    }
    applyState(current.config);
    fillUniforms(*current.program);
    current.id = current.program->id;
    if (fastMode && !current.program->constants.empty()) {
        if (const uint64_t known = knownConstants(*current.program, fragmentUniforms)) {
            current.id = findVariant(*current.program, known).id;
            useProgram(current.id);
        }
    }
    state.dirty = 0;
    return true;
}

// Lines and points become quads. The vertex shader moves the corners.
void drawLines(GXPrimitive prim, uint32_t count, const uint8_t* vertices) {
    const uint32_t quads = prim == GX_LINES ? count / 2 : prim == GX_LINESTRIP ? std::max(count, 1u) - 1 : count;
    if (quads == 0 || quads * 4 > 65535) {
        return;
    }
    const auto& format = current.format;
    const uint32_t stride = layoutStride(format.layout | LayoutLine);
    std::vector<uint8_t> decoded(count * format.stride);
    decodeVertices(format, vertices, decoded.data(), count);
    uint8_t* out = chunkAlloc(vertexChunk, quads * 4 * stride);
    auto* indices = reinterpret_cast<uint16_t*>(chunkAlloc(indexChunk, quads * 12));
    for (uint32_t i = 0; i < quads; i++) {
        const uint32_t a = prim == GX_LINES ? i * 2 : i, b = prim == GX_POINTS ? a : a + 1;
        for (int k = 0; k < 4; k++, out += stride) {
            const uint8_t* own = &decoded[(k < 2 ? a : b) * format.stride];
            const uint8_t* other = &decoded[(k < 2 ? b : a) * format.stride];
            const float corner[] = {k & 1 ? 1.f : -1.f, k < 2 ? 0.f : 1.f};
            memcpy(out, own, format.stride);
            memcpy(out + format.stride, other, 12);
            memcpy(out + format.stride + 12, corner, 8);
        }
        static const uint8_t order[] = {0, 1, 3, 3, 2, 0};
        for (int k = 0; k < 6; k++) *indices++ = i * 4 + order[k];
    }
    drawNow(out - quads * 4 * stride, indices - quads * 6, quads * 6);
}

// --- Frame buffers -------------------------------------------------------------------------------------------------

void bindTarget() {
    if (target == &efb && noDepths == 1 && !clearWaits) {
        noDepths = 2;
        depthNotLoaded = true;
        vglSetNextStoreLoadMode(efb.framebuffer, GL_FALSE, GL_FALSE);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    applied.scissor[2] = -2;
}

void clearTarget(bool color, bool alpha, bool depth, const Vec4<float>& value, float depthValue);

// A clear after a copy out of another frame buffer. Most often nothing gets drawn there afterwards
struct {
    bool waits = false, color, alpha, depth;
    gfx::ClipRect rect;
    Vec4<float> value;
    float depthValue;
} offscreenClear;

void clearNow() {
    if (offscreenClear.waits && target != &efb) {
        const auto& c = offscreenClear;
        offscreenClear.waits = false;
        setScissor(c.rect.x, c.rect.y, c.rect.width, c.rect.height);
        clearTarget(c.color, c.alpha, c.depth, c.value, c.depthValue);
        g_gxState.dirty |= DirtyPipeline;
    }
    if (clearWaits && target == &efb) {
        clearWaits = false;
        vglSetNextStoreLoadMode(efb.framebuffer, GL_TRUE, GL_FALSE);
        bindTarget();
        glDisable(GL_SCISSOR_TEST);
        clearTarget(true, true, true, g_gxState.clearColor, 1.f);
        vglSetNextStoreLoadMode(efb.framebuffer, GL_TRUE, GL_TRUE);  // The next scene goes on with this one
        g_gxState.dirty |= DirtyPipeline;
    }
}

// The Vita has room for 48 frame buffers in all, and the game copies pictures to more and more places the longer it runs.
// The textures stay, but those that were not drawn to for the longest time lose their frame buffer.
struct Copy {
    std::weak_ptr<wgpu::GlTexture> gl;
    uint32_t frame;
};
static std::vector<Copy> copies;

static void makeRoom() {
    while (frameBuffers >= mostFrameBuffers) {
        if (dropSpare()) continue;
        const auto older = [](const auto& a, const auto& b) { return a.frame < b.frame; };
        const auto copy = std::min_element(copies.begin(), copies.end(), older);
        const auto off = std::min_element(offscreens.begin(), offscreens.end(), older);
        const uint32_t copyAge = copy == copies.end() ? 0 : frame - copy->frame, offAge = off == offscreens.end() ? 0 : frame - off->frame;
        if (std::max(copyAge, offAge) < 3) {
            Log.warn("{} frame buffers in use", frameBuffers);
            break;
        }
        if (copyAge >= offAge) {
            if (const auto gl = copy->gl.lock(); gl && gl->framebuffer) {
                glDeleteFramebuffers(1, &gl->framebuffer);
                gl->framebuffer = 0;
                frameBuffers--;
            }
            copies.erase(copy);
        } else {
            glDeleteFramebuffers(1, &off->framebuffer);
            frameBuffers--;
            glDeleteTextures(1, &off->color);
            if (off->depth) glDeleteTextures(1, &off->depth);
            offscreens.erase(off);
        }
    }
}

void makeTarget(Target& t, uint32_t width, uint32_t height, GLuint color) {
    t.width = width;
    t.height = height;
    t.color = color;
    if (!color) {
        glGenTextures(1, &t.color);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t.color);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    makeRoom();
    glGenFramebuffers(1, &t.framebuffer);
    frameBuffers++;
    Log.debug("frame buffer of {}x{}, there are {}", width, height, frameBuffers);
    glBindFramebuffer(GL_FRAMEBUFFER, t.framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        Log.error("frame buffer {}x{} is not complete", width, height);
    }
    // Small ones are drawn in fewer passes, and each pass that is allowed for costs memory
    if (width < 600) vglSetFramebufferScenesNum(t.framebuffer, 4);
    // Only the picture itself goes on after an interruption and needs its old depths
    if (&t != &efb) {
        vglSetFramebufferStoreLoadMode(t.framebuffer, GL_FALSE, GL_FALSE);
    }
}

// The depth buffer of a frame buffer as a texture
GLuint depthTexture(Target& t) {
    glActiveTexture(GL_TEXTURE0);
    if (!t.depth) {
        glGenTextures(1, &t.depth);
        glBindTexture(GL_TEXTURE_2D, t.depth);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, t.depth);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, t.framebuffer);
    vglTexImageDepthBuffer(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t.depth;
}

const Program& blitProgram(int kind) {
    static absl::flat_hash_map<int, Program> programs;
    auto& program = programs[kind];
    if (program.id || kind < 0) {
        return program;
    }
    std::string fragment;
    const int format = kind & 0xff;
    const bool opaque = kind & 0x100;
    const bool depth = is_depth_format(format);
    if (depth) {
        fragment +=
            "  float z = floor(saturate(depth(uv)) * 16777215.0);\n"
            "  float hi = floor(z / 65536.0), mid = floor((z - hi * 65536.0) / 256.0), lo = z - hi * 65536.0 - mid * 256.0;\n"
            "  float4 c = float4(hi, mid, lo, 255.0) / 255.0;\n";
    } else {
        fragment += "  float4 c = tex2D(t0, uv);\n";
        if (opaque) fragment += "  c.a = 1.0;\n";
    }
    const std::string intensity = "  float i = dot(c.rgb, float3(0.257, 0.504, 0.098)) + 16.0 / 255.0;\n";
    const std::string four = "  c = min(floor(c * 16.0), 15.0) / 15.0;\n";
    switch (format) {
    case GX_TF_I4: fragment += intensity + "  i = min(floor(i * 16.0), 15.0) / 15.0;\n  result = float4(i, i, i, i);\n"; break;
    case GX_TF_I8: fragment += intensity + "  result = float4(i, i, i, i);\n"; break;
    case GX_TF_IA4: fragment += intensity + "  c = float4(i, i, i, c.a);\n" + four + "  result = c;\n"; break;
    case GX_TF_IA8: fragment += intensity + "  result = float4(i, i, i, c.a);\n"; break;
    case GX_TF_RGB565: fragment += "  result = float4(c.rgb, 1.0);\n"; break;
    case GX_CTF_R4: fragment += four + "  result = c.rrrr;\n"; break;
    case GX_CTF_RA4: fragment += four + "  result = c.rrra;\n"; break;
    case GX_CTF_RA8: fragment += "  result = c.rrra;\n"; break;
    case GX_CTF_A8: fragment += "  result = c.aaaa;\n"; break;
    case GX_CTF_R8: fragment += "  result = c.rrrr;\n"; break;
    case GX_CTF_G8: fragment += "  result = c.gggg;\n"; break;
    case GX_CTF_B8: fragment += "  result = c.bbbb;\n"; break;
    case GX_CTF_RG8: fragment += "  result = c.rrrg;\n"; break;
    case GX_CTF_GB8: fragment += "  result = c.gggb;\n"; break;
    case GX_TF_Z8: fragment += "  result = c.rrrr;\n"; break;
    case GX_CTF_Z4: fragment += four + "  result = c.rrrr;\n"; break;
    case GX_CTF_Z8M: fragment += "  result = c.gggg;\n"; break;
    case GX_CTF_Z8L: fragment += "  result = c.bbbb;\n"; break;
    case GX_TF_Z16: fragment += "  result = c.rrrg;\n"; break;
    case GX_CTF_Z16L: fragment += "  result = c.gggb;\n"; break;
    // A copy of the picture as indices into a palette with 256 or 16 colors
    case 0xfe: fragment += "  result = tex2D(t1, float2((floor(c.r * 255.0 + 0.5) + 0.5) / 256.0, 0.5));\n"; break;
    case 0xfd: fragment += "  result = tex2D(t1, float2((floor(c.r * 15.0 + 0.5) + 0.5) / 16.0, 0.5));\n"; break;
    default: fragment += "  result = c;\n"; break;
    }
    program.id = screenProgram("", fragment.c_str(), 0, format == 0xfe || format == 0xfd ? 2 : 1, depth, "copy");
    applied.program = ~0u;
    return program;
}

void fillScreen(GLuint program, uint32_t width, uint32_t height, float left, float top, float right, float bottom, bool multiply = false,
                const void* uniforms = nullptr, int uniformSize = 0, float x = 0.f, GLenum source = GL_ONE, GLenum destination = GL_ZERO, bool clip = false) {
    useProgram(program);
    applied.scissor[2] = -2;
    if (clip) {
        setScissor(scissor.x, scissor.y, scissor.width, scissor.height);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    if (multiply) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ZERO, GL_SRC_COLOR);
    } else if (destination != GL_ZERO) {
        glEnable(GL_BLEND);
        glBlendFunc(source, destination);
    } else {
        glDisable(GL_BLEND);
    }
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    applied.blend = applied.depth = applied.mask = applied.cull = ~0u;
    applied.offset = applied.offsetScale = 0.f;
    applied.scissor[2] = -2;
    g_gxState.dirty |= DirtyAll;  // Textures of the units have changed
    const float corners[4][5] = {{-1, 1, 0, left, top}, {1, 1, 0, right, top}, {-1, -1, 0, left, bottom}, {1, -1, 0, right, bottom}};
    auto* vertices = chunkAlloc(vertexChunk, sizeof(corners));
    memcpy(vertices, corners, sizeof(corners));
    auto* indices = reinterpret_cast<uint16_t*>(chunkAlloc(indexChunk, 12));
    static const uint16_t order[] = {0, 1, 2, 2, 1, 3};
    memcpy(indices, order, sizeof(order));
    vglDirectViewport(width * 0.5f + x, width * 0.5f, height * 0.5f, height * -0.5f, 0.5f, 0.5f);
    vglDrawProgramDirect(program, vertices, indices, 6, nullptr, 0, uniforms, uniformSize);
}

// Fills the bound frame buffer (width x height) with a part of the texture at unit 0, in coordinates from 0 to 1
void blit(int kind, uint32_t width, uint32_t height, float left, float top, float right, float bottom) {
    if (const GLuint program = blitProgram(kind).id) {
        fillScreen(program, width, height, left, top, right, bottom);
    }
}

void clearTarget(bool color, bool alpha, bool depth, const Vec4<float>& value, float depthValue) {
    if (!color && !alpha && !depth) {
        return;
    }
    if (depth) {
        needDepths();
    }
    glColorMask(color, color, color, alpha);
    applied.mask = ~0u;
    glDepthMask(depth);
    applied.depth = ~0u;
    glClearColor(value[0], value[1], value[2], value[3]);
    glClearDepthf(depthValue);
    glClear((color || alpha ? GL_COLOR_BUFFER_BIT : 0) | (depth ? GL_DEPTH_BUFFER_BIT : 0));
}

// --- Depth for the CPU ---------------------------------------------------------------------------------------------

constexpr uint32_t PeekWidth = 80, PeekHeight = 56;
std::atomic<bool> peekRequested{false};
int peekAt = 0;
uint32_t peekFrame[3]{};
uint32_t peekData[PeekWidth * PeekHeight];
bool peekValid = false;

void peekEndFrame() {
    // What was drawn two frames ago is finished
    const int old = (peekAt + 1) % 3;
    if (peekFrame[old] && peeks[old].framebuffer && frame - peekFrame[old] >= 2) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, peeks[old].color);
        if (const void* data = vglGetTexDataPointer(GL_TEXTURE_2D)) {
            memcpy(peekData, data, sizeof(peekData));
            peekValid = true;
        }
        peekFrame[old] = 0;
        g_gxState.dirty |= DirtyTextures;
    }
    if (!peekRequested.exchange(false)) {
        return;
    }
    peekAt = old;
    Target& t = peeks[peekAt];
    if (!t.framebuffer) {
        makeTarget(t, PeekWidth, PeekHeight, 0);
    }
    const GLuint depth = depthTexture(efb);
    glBindFramebuffer(GL_FRAMEBUFFER, t.framebuffer);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, depth);
    blit(GX_TF_Z24X8, PeekWidth, PeekHeight, 0.f, 0.f, 1.f, 1.f);
    peekFrame[peekAt] = frame;
}
}  // namespace

void* streamAlloc(uint32_t size) { return chunkAlloc(vertexChunk, size); }

uint32_t vertexSize(GXVtxFmt fmt) {
    auto& s = g_gxState;
    if (s.lastVtxFmt == fmt) {
        return s.lastVtxSize;
    }
    uint32_t size = 0;
    for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
        const auto attr = static_cast<GXAttr>(i);
        const auto& format = s.vtxFmts[fmt].attrs[i];
        const bool three = i == GX_VA_NRM && format.cnt == GX_NRM_NBT3;
        switch (s.vtxDesc[i]) {
        case GX_NONE: break;
        case GX_DIRECT: size += comp_type_size(attr, format.type) * comp_cnt_count(attr, format.cnt); break;
        case GX_INDEX8: size += three ? 3 : 1; break;
        case GX_INDEX16: size += three ? 6 : 2; break;
        }
    }
    s.lastVtxFmt = fmt;
    s.lastVtxSize = size;
    return size;
}

void flushDraws() {
    if (batch.indexCount) {
        drawNow(batch.vertices, batch.indices, batch.indexCount);
        batch = {};
    }
}

// --- Ambient occlusion ---------------------------------------------------------------------------------------------
// In half the size: pairs of points on opposite sides of a pixel. 1 / distance is even across a flat surface, however it
// lies. So a pair whose average is nearer than the pixel means a hollow there, and no normals are needed. Every pixel of
// a square of 4 x 4 looks into other directions, and the second pass takes the average of such a square.

static GLuint occlusion, blur, show, noise;
static Target occlusionTargets[2];

void initOcclusion() {
    if (!occlusion) {
        static const float points[][2] = {{0.24f, 0.08f}, {-0.22f, 0.55f}, {0.82f, -0.40f}};
        std::string body =
            "  float d = depth(uv);\n"
            "  float w = f[0].x + f[0].y * d;\n"
            "  float z = 1.0 / w;\n"
            "  float radius = min(f[0].z * w, 0.07);\n"
            "  float4 turn = tex2D(t1, uv * f[1].xy) * 2.0 - 1.0;\n"
            "  float2 a = turn.xy * radius * float2(f[1].z, 1.0);\n"
            "  float2 b = float2(-turn.y, turn.x) * radius * float2(f[1].z, 1.0);\n"
            "  float scale = z * z * f[0].w;\n"  // To the height above the surface, in radii
            "  float2 o;\n  float h;\n  float2 e;\n  float slope = 0.0;\n  float3 high;\n";
        for (int i = 0; i < 3; i++) {
            const auto& p = points[i];
            const float length = std::hypot(p[0], p[1]);
            body += fmt::format("  o = a * {:.2f} + b * {:.2f};\n"
                                "  e = float2(depth(uv + o), depth(uv - o));\n"
                                "  high.{} = ((e.x + e.y) * 0.5 - d) * f[0].y * scale;\n"
                                "  h = (e.x - e.y) * f[0].y * scale * {:.2f};\n  slope += h * h;\n", p[0], p[1], "xyz"[i], 0.5f / length);
        }
        // Ground that is seen at a flat angle: there a small hollow is a long way towards the eye, and would be a dark stripe
        body += "  float3 near = saturate(2.0 - high);\n  high *= 1.0 / sqrt(1.0 + slope * 0.67);\n  float sum = 0.0;\n";
        for (int i = 0; i < 3; i++) {
            body += fmt::format("  sum += saturate(high.{0} * {1:.2f} - 0.06) * near.{0};\n", "xyz"[i], 1.6f / std::hypot(points[i][0], points[i][1]));
        }
        body += "  float fade = saturate(z * f[2].x + f[2].y);\n"
                "  result = float4(1.0 - saturate(sum * f[1].w) * fade * f[2].z, saturate(log2(z) * 0.0625), 0.0, 1.0);\n";
        occlusion = screenProgram("", body.c_str(), 3, 2, true, "occlusion");
        blur = screenProgram("",
            "  float key = tex2D(t0, uv).y;\n"
            "  float2 s0 = tex2D(t0, uv + f[0].xy).xy;\n  float2 s1 = tex2D(t0, uv + f[0].zy).xy;\n"
            "  float2 s2 = tex2D(t0, uv + f[0].xw).xy;\n  float2 s3 = tex2D(t0, uv + f[0].zw).xy;\n"
            "  float4 same = saturate(1.5 - abs(float4(s0.y, s1.y, s2.y, s3.y) - key) * 100.0) + 0.001;\n"
            "  float value = dot(same, float4(s0.x, s1.x, s2.x, s3.x)) / dot(same, float4(1.0, 1.0, 1.0, 1.0));\n"
            "  result = float4(value, value, value, 1.0);\n", 1, 1, false, "occlusion blur");
        show = screenProgram("", "  float value = tex2D(t0, uv + f[0].xy).x;\n  result = float4(value, value, value, 1.0);\n", 1, 1, false, "occlusion show");
        applied.program = ~0u;
        uint8_t turns[16][4];
        static const uint8_t order[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
        for (int i = 0; i < 16; i++) {
            const float angle = order[i] * (3.14159265f / 16.f), length = 0.7f + 0.3f * ((order[i] * 7) % 16) / 15.f;
            turns[i][0] = static_cast<uint8_t>(std::lround((std::cos(angle) * length * 0.5f + 0.5f) * 255.f));
            turns[i][1] = static_cast<uint8_t>(std::lround((std::sin(angle) * length * 0.5f + 0.5f) * 255.f));
            turns[i][2] = turns[i][3] = 255;
        }
        glGenTextures(1, &noise);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, noise);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, turns);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        for (auto& t : occlusionTargets) makeTarget(t, efb.width / 2, efb.height / 2, 0);
        bindTarget();
    }
}

void drawOcclusion(bool only, float strength, float nearZ, float farZ, float scaleY) {
    flushDraws();
    if (target != &efb || !(nearZ > 0.f) || !(farZ > nearZ)) {
        return;
    }
    initOcclusion();
    if (!occlusion || !blur || !show) {
        return;
    }
    auto& targets = occlusionTargets;
    const uint32_t width = targets[0].width, height = targets[0].height;
    constexpr float Radius = 70.f, Points = 3.f;  // Of the game's units, a grown-up is about 170 tall
    const GLuint depth = depthTexture(efb);
    glBindFramebuffer(GL_FRAMEBUFFER, targets[0].framebuffer);
    bindRaw(0, depth, GL_NEAREST);
    bindRaw(1, noise, GL_NEAREST);
    const float first[3][4] = {{1.f / nearZ, 1.f / farZ - 1.f / nearZ, Radius * scaleY * 0.5f, 1.f / Radius},
                               {width / 4.f, height / 4.f, static_cast<float>(height) / width, 1.4f / Points},
                               {-1.f / 3000.f, 5000.f / 3000.f, strength * 0.6f, 0.f}};
    fillScreen(occlusion, width, height, 0.f, 0.f, 1.f, 1.f, false, first, sizeof(first));
    glBindFramebuffer(GL_FRAMEBUFFER, targets[1].framebuffer);
    bindRaw(0, targets[0].color, GL_LINEAR);
    // Four points between four pixels each make a square of 4 x 4, half a pixel away from the middle
    const float x = 1.f / width, y = 1.f / height;
    const float second[4] = {-1.5f * x, -1.5f * y, 0.5f * x, 0.5f * y};
    fillScreen(blur, width, height, 0.f, 0.f, 1.f, 1.f, false, second, sizeof(second));
    bindTarget();
    bindRaw(0, targets[1].color, GL_LINEAR);
    const float third[4] = {0.5f * x, 0.5f * y, 0.f, 0.f};
    fillScreen(show, efb.width, efb.height, 0.f, 0.f, 1.f, 1.f, !only, third, sizeof(third));
    frameStats.copies += 2;
}

// --- Glow of bright places -----------------------------------------------------------------------------------------
// The same as mDoGph_gInf_c::bloom_c::draw2. That one keeps all sizes in one frame buffer and copies them out one by one,
// 21 passes. Here each size is a frame buffer of its own that the next pass reads, 11 small ones.

// The game's copy of the picture, as texture 0. As long as nothing else needs it, the picture itself will do
static GLuint pictureCopy() {
    static ShaderInfo first;
    first.sampledTextures.set(0);
    resolve_sampled_textures(first);
    const auto& texture = g_gxState.textures[0].ref;
    if (!texture || !texture->texture.gl) {
        return 0;
    }
    return texture == waitingCopy.texture ? efb.color : texture->texture.gl->id;
}

static std::string circleOf8() {
    std::string body = "  float3 sum = tex2D(t0, uv + f[0].xy).rgb;\n";
    for (int i = 1; i < 8; i++) body += fmt::format("  sum += tex2D(t0, uv + f[{}].{}).rgb;\n", i / 2, i % 2 ? "zw" : "xy");
    return body + "  result = float4(sum * f[4].x, 1.0);\n";
}

static void circleOf8(float (&circle)[5][4], float x, float y, float brightness) {
    for (int i = 0; i < 8; i++) {
        circle[i / 2][i % 2 * 2] = x * std::cos(i * 0.785398163f);
        circle[i / 2][i % 2 * 2 + 1] = y * std::sin(i * 0.785398163f);
    }
    circle[4][0] = brightness;
}

// What lies far behind the target of a fight, or away from what a scene shows, is out of focus. As in drawDepth2 of
// m_Do_graphic.cpp, but with 3 small passes instead of 10, and it looks at the depth of every pixel instead of every fourth.
void drawFocus(float blurX, float blurY, float start, bool inverse) {
    static GLuint soften, show;
    static Target levels[3];  // 1/4 to 1/16
    flushDraws();
    if (target != &efb) {
        return;
    }
    if (!levels[0].framebuffer) {
        soften = screenProgram("", circleOf8().c_str(), 5, 1, false, "focus blur");
        show = screenProgram("",
            "  float z = floor(saturate(depth(uv)) * 65535.99);\n"
            "  float alpha = saturate((max(z - 65280.0, 0.0) / 255.0 + f[0].x) * 4.0);\n"
            "  result = float4(tex2D(t1, uv).rgb, abs(f[0].y - alpha));\n", 1, 2, true, "focus");
        applied.program = ~0u;
        for (int i = 0; i < 3; i++) makeTarget(levels[i], efb.width >> (i + 2), efb.height >> (i + 2), 0);
    }
    const GLuint picture = pictureCopy();
    if (!soften || !show || !picture) {
        return;
    }
    float circle[5][4] = {};
    circleOf8(circle, blurX, blurY, 1.f / 8);
    for (int i = 0; i < 3; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, levels[i].framebuffer);
        bindRaw(0, i ? levels[i - 1].color : picture, GL_LINEAR);
        fillScreen(soften, levels[i].width, levels[i].height, 0.f, 0.f, 1.f, 1.f, false, circle, sizeof(circle));
    }
    const GLuint depth = depthTexture(efb);
    bindTarget();
    bindRaw(0, depth, GL_NEAREST);
    bindRaw(1, levels[2].color, GL_LINEAR);
    const float values[4] = {start, inverse ? 1.f : 0.f};
    fillScreen(show, efb.width, efb.height, 0.f, 0.f, 1.f, 1.f, false, values, sizeof(values), 0.f, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, true);
    frameStats.copies += 3;
}

void drawBloom(const BloomValues& v) {
    static GLuint bright, soften, add;
    static Target half, copy, levels[5];  // 1/2, and 1/4 to 1/64
    flushDraws();
    if (target != &efb) {
        return;
    }
    if (!half.framebuffer) {
        bright = screenProgram("",
            "  float4 c = tex2D(t0, uv);\n"
            "  float level = saturate(c.r * 0.25 + c.g * 0.25 + c.b * 0.5 - f[0].x);\n"
            "  result = float4(c.rgb * level, 1.0);\n", 1, 1, false, "bloom bright");
        soften = screenProgram("", circleOf8().c_str(), 5, 1, false, "bloom blur");
        add = screenProgram("", "  result = float4(tex2D(t0, uv).rgb * f[0].rgb, f[0].a);\n", 1, 1, false, "bloom add");
        applied.program = ~0u;
        makeTarget(half, efb.width / 2, efb.height / 2, 0);
        makeTarget(copy, efb.width / 4, efb.height / 4, 0);
        for (int i = 0; i < 5; i++) makeTarget(levels[i], std::max(efb.width >> (i + 2), 1u), std::max(efb.height >> (i + 2), 1u), 0);
    }
    if (!bright || !soften || !add) {
        return;
    }
    const GLuint picture = pictureCopy();
    if (!picture) {
        return;
    }
    const auto pass = [&](const Target& to, GLuint from, GLuint program, const void* uniforms, int size) {
        glBindFramebuffer(GL_FRAMEBUFFER, to.framebuffer);
        bindRaw(0, from, GL_LINEAR);
        fillScreen(program, to.width, to.height, 0.f, 0.f, 1.f, 1.f, false, uniforms, size);
    };
    const float point[4] = {v.point};
    pass(half, picture, bright, point, sizeof(point));
    glBindFramebuffer(GL_FRAMEBUFFER, copy.framebuffer);
    bindRaw(0, half.color, GL_LINEAR);
    blit(GX_TF_RGBA8, copy.width, copy.height, 0.f, 0.f, 1.f, 1.f);
    float circle[5][4] = {};
    circleOf8(circle, v.blurX, v.blurY, v.brightness);
    for (int i = 0; i < 5; i++) pass(levels[i], i ? levels[i - 1].color : copy.color, soften, circle, sizeof(circle));
    for (int i = 4; i > 0; i--) {
        const float part[4] = {1.f, 1.f, 1.f, v.parts[i - 1]};
        glBindFramebuffer(GL_FRAMEBUFFER, levels[i - 1].framebuffer);
        bindRaw(0, levels[i].color, GL_LINEAR);
        fillScreen(add, levels[i - 1].width, levels[i - 1].height, 0.f, 0.f, 1.f, 1.f, false, part, sizeof(part), 0.f, GL_SRC_ALPHA, GL_ONE);
    }
    bindTarget();
    bindRaw(0, levels[0].color, GL_LINEAR);
    fillScreen(add, efb.width, efb.height, 0.f, 0.f, 1.f, 1.f, false, v.color, sizeof(v.color), 0.f, v.screen ? GL_ONE_MINUS_DST_COLOR : GL_ONE, GL_SRC_ALPHA, true);
    frameStats.copies += 11;
}

void noMoreDepths() {
    if (frame - depthsWanted > 60 || !depthsWanted) {  // Not if the last pictures had something like the item that turns
        noDepths = 1;
    }
}

void mapPicture(bool keep) {
    static std::vector<Target> kept;  // One for each size
    flushDraws();
    if (target == &efb) {
        return;
    }
    Target* picture = nullptr;
    for (auto& t : kept) {
        if (t.width == target->width && t.height == target->height) picture = &t;
    }
    if (!picture) {
        picture = &kept.emplace_back();
        makeTarget(*picture, target->width, target->height, 0);
        if (!keep) Log.error("no kept picture of the map");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, keep ? picture->framebuffer : target->framebuffer);
    bindRaw(0, keep ? target->color : picture->color, GL_NEAREST);
    blit(GX_TF_RGBA8, target->width, target->height, 0.f, 0.f, 1.f, 1.f);
    bindTarget();
}

void setSky(bool on) {
    flushDraws();
    sky = on;
    g_gxState.dirty |= DirtyPipeline;
}

void drawVertices(GXPrimitive prim, GXVtxFmt fmt, uint32_t vertexCount, const uint8_t* vertices, const uint16_t* indices,
                  uint32_t indicesCount, bool isStatic) {
    DetailTimed time(Part::Draw);
    clearNow();
    if (vertexCount == 0 || !prepare(prim, fmt) || scissor.width <= 0 || scissor.height <= 0) {
        return;
    }
    if (!batch.indexCount) {  // A change of it has drawn everything that waited
        setScissor(scissor.x, scissor.y, scissor.width, scissor.height);
    }
    frameStats.vertices += vertexCount;
    const auto& format = current.format;
    if (current.lineMode != 0) {
        flushDraws();
        drawLines(prim, vertexCount, vertices);
        return;
    }
    if (isStatic) {
        if (const Mesh* mesh = findMesh(format, prim, vertexCount, vertices, indices, indicesCount)) {
            flushDraws();
            frameStats.meshes++;
            drawNow(mesh->memory + mesh->vertexOffset, reinterpret_cast<uint16_t*>(mesh->memory), mesh->indices);
            return;
        }
    }
    const uint32_t count = indices ? indicesCount : indexCount(prim, vertexCount);
    if (count == 0) {
        return;
    }
    frameStats.streamed += vertexCount;
    const uint32_t bytes = vertexCount * format.stride;
    // Right behind the waiting draw?
    if (batch.indexCount) {
        uint8_t* const vertexEnd = batch.vertices + batch.vertexCount * format.stride;
        uint8_t* const indexEnd = reinterpret_cast<uint8_t*>(batch.indices + batch.indexCount);
        if (vertexEnd != vertexChunk.at || indexEnd != indexChunk.at || vertexEnd + bytes > vertexChunk.end ||
            indexEnd + count * 2 > indexChunk.end || batch.vertexCount + vertexCount > 65535) {
            flushDraws();
        } else {
            vertexChunk.at += bytes;
            indexChunk.at += count * 2;
            frameStats.merged++;
        }
    }
    if (!batch.indexCount) {
        batch.vertices = chunkAlloc(vertexChunk, bytes);
        batch.indices = reinterpret_cast<uint16_t*>(chunkAlloc(indexChunk, count * 2));
    }
    DetailTimed geometry(Part::Geometry);
    decodeVertices(format, vertices, batch.vertices + batch.vertexCount * format.stride, vertexCount);
    uint16_t* out = batch.indices + batch.indexCount;
    if (indices) {
        for (uint32_t i = 0; i < count; i++) {
            uint16_t index;
            memcpy(&index, indices + i, 2);
            out[i] = index + batch.vertexCount;
        }
    } else {
        makeIndices(out, prim, batch.vertexCount, vertexCount);
    }
    batch.vertexCount += vertexCount;
    batch.indexCount += count;
}

void drawCopies(GXVtxFmt fmt, uint32_t vertexCount, const uint8_t* vertices, const uint8_t* indices, uint32_t indicesCount,
                const uint8_t* copies, uint32_t copyCount) {
    DetailTimed time(Part::Draw);
    clearNow();
    if (!prepare(GX_TRIANGLES, fmt, true) || scissor.width <= 0 || scissor.height <= 0) {
        return;
    }
    flushDraws();
    setScissor(scissor.x, scissor.y, scissor.width, scissor.height);
    frameStats.vertices += vertexCount * copyCount;
    uint8_t* const ownVertices = chunkAlloc(vertexChunk, vertexCount * current.format.stride);
    decodeVertices(current.format, vertices, ownVertices, vertexCount);
    uint8_t* const ownCopies = chunkAlloc(vertexChunk, copyCount * sizeof(LeafCopy));
    memcpy(ownCopies, copies, copyCount * sizeof(LeafCopy));
    uint8_t* const ownIndices = chunkAlloc(indexChunk, indicesCount * 2);
    memcpy(ownIndices, indices, indicesCount * 2);
    drawNow(ownVertices, reinterpret_cast<uint16_t*>(ownIndices), indicesCount, ownCopies, copyCount);
}

// --- Pages of a menu that push each other aside --------------------------------------------------------------------

std::atomic<bool> pagesMove{false};
static struct {
    Target old;
    bool keep = false, ready = false;
    float side = 0.f;  // Where the new page comes from
    float time = 0.f;  // From 0 to 1
    uint32_t since = 0;
    uint64_t last = 0;
} pages;

void slide(int what) {
    if (what == 2) {
        pages.ready = true;
        return;
    }
    pages.keep = pagesMove = true;
    pages.ready = false;
    pages.side = what ? 1.f : -1.f;
    pages.time = 0.f;
    pages.since = frame;
}

static void keepPage() {
    if (!pages.old.framebuffer) {
        makeTarget(pages.old, efb.width, efb.height, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, pages.old.framebuffer);
    bindRaw(0, efb.color, GL_NEAREST);
    blit(GX_TF_RGBA8, efb.width, efb.height, 0.f, 0.f, 1.f, 1.f);
    pages.keep = false;
}

// Into the picture for the display
static void drawPages() {
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (pages.ready) {
        constexpr float Seconds = 0.27f;
        // A picture that took long must not make the pages jump
        pages.time += pages.time > 0.f ? std::min((now - pages.last) / 1000000.f, 0.04f) / Seconds : 0.06f;
    } else if (frame - pages.since > 120) {
        pages.time = 1.f;  // Something else has happened
    }
    pages.last = now;
    const float rest = 1.f - std::min(pages.time, 1.f);
    const float x = std::round(960.f * (1.f - rest * rest * rest));
    const GLuint program = blitProgram(GX_TF_RGBA8).id;
    if (x < 960.f && pages.old.framebuffer) {
        bindRaw(0, pages.old.color, GL_LINEAR);
        fillScreen(program, 960, 544, 0.f, 0.f, 1.f, 1.f, false, nullptr, 0, -x * pages.side);
    }
    if (x > 0.f) {
        bindRaw(0, efb.color, GL_LINEAR);
        fillScreen(program, 960, 544, 0.f, 0.f, 1.f, 1.f, false, nullptr, 0, (960.f - x) * pages.side);
    }
    if (rest <= 0.f) {
        pagesMove = false;
    }
}

void initRenderer() {
    initShaders();
    makeTarget(efb, options.width, options.height, 0);
    glStencilMask(0);
    if (options.effects) {
        initOcclusion();  // Not later, since it takes a moment
    }
    beginFrame();
}

// Of the picture only. What gets drawn elsewhere and the copies have one sample for each pixel
static void setSamples() {
    static int samples = 0;
    if (samples != options.samples) {
        samples = options.samples;
        glBindFramebuffer(GL_FRAMEBUFFER, efb.framebuffer);
        glFramebufferTexture2DMultisample(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, efb.color, 0, samples);
    }
}

void beginFrame() {
    target = &efb;
    setSamples();
    efbIsDisplay = !pagesMove && vglUseDisplayBuffer(efb.framebuffer);  // Saves a pass
    if (finishShaders()) {
        applied.program = ~0u;
        current.program = nullptr;
        g_gxState.dirty |= DirtyAll;
    }
    clearWaits = true;
    noDepths = 0;
    depthNotLoaded = false;
    aurora::gfx::convertLater();
}

void endFrame() {
    flushDraws();
    copyLater(false);
    clearNow();
    {
        Timed time(Part::EndPeek);
        peekEndFrame();
    }
    {
        Timed time(Part::EndBlit);
        const bool first = pages.keep;  // This one is still the old page
        if (first) {
            keepPage();
        }
        if (!efbIsDisplay && pagesMove && !first) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            drawPages();
        } else if (!efbIsDisplay) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, efb.color);
        blit(GX_TF_RGBA8, 960, 544, 0.f, 0.f, 1.f, 1.f);
        }
    }
    {
        Timed time(Part::Swap);
        pictureSent();
        vglSwapBuffers(GL_FALSE);
    }
    vertexChunk = indexChunk = {};
    frame++;
    if (frame % 64 == 0) {
        cleanMeshes();
    }
    beginFrame();
}
}  // namespace vita

// --- The part of Aurora's interface that its other files need --------------------------------------------------------

namespace aurora::gfx {
using namespace vita;

Vec2<uint32_t> get_render_target_size() noexcept { return {target->width, target->height}; }
bool is_offscreen() noexcept { return target != &efb; }

void set_viewport(const Viewport& value) noexcept {
    if (vita::viewport != value) {
        flushDraws();
        vita::viewport = value;
        gx::g_gxState.dirty |= gx::DirtyUniform;  // Fog and lines depend on it
    }
}

void set_scissor(const ClipRect& value) noexcept {
    if (vita::scissor != value) {
        flushDraws();
        vita::scissor = value;
    }
}

static Viewport efbViewport;
static ClipRect efbScissor;

void begin_offscreen(uint32_t width, uint32_t height) {
    flushDraws();
    copyLater(true);  // What gets drawn there is mostly made from it, and now it needs no pass in between
    offscreenClear.waits = false;
    if (target == &efb) {
        efbViewport = vita::viewport;
        efbScissor = vita::scissor;
    }
    target = nullptr;
    for (auto& t : offscreens) {
        if (t.width == width && t.height == height) target = &t;
    }
    if (!target) {
        Target t;
        makeTarget(t, width, height, 0);  // May take away another one
        target = &offscreens.emplace_back(t);
    }
    target->frame = frame;
    bindTarget();
    glDisable(GL_SCISSOR_TEST);
    clearTarget(true, true, true, {0.f, 0.f, 0.f, 0.f}, 1.f);
    set_viewport({0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f});
    set_scissor({0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)});
}

void end_offscreen() {
    flushDraws();
    offscreenClear.waits = false;
    target = &efb;
    set_viewport(efbViewport);
    set_scissor(efbScissor);
    bindTarget();
}

static void bindCopyTarget(const std::shared_ptr<wgpu::GlTexture>& gl, uint32_t width, uint32_t height) {
    if (!gl->framebuffer) {
        std::erase_if(copies, [](const Copy& c) { return c.gl.expired(); });
        Target t;
        makeTarget(t, width, height, gl->id);
        gl->framebuffer = t.framebuffer;
    }
    const auto it = std::find_if(copies.begin(), copies.end(), [&](const Copy& c) { return !c.gl.owner_before(gl) && !gl.owner_before(c.gl); });
    if (it == copies.end()) copies.push_back({gl, frame});
    else it->frame = frame;
    glBindFramebuffer(GL_FRAMEBUFFER, gl->framebuffer);
}

static void copyInto(const TextureHandle& texture, const Target& from, GLuint source, ClipRect rect, int kind, bool depth) {
    const auto& gl = texture->texture.gl;
    bindCopyTarget(gl, texture->size.width, texture->size.height);
    // The filter is not exact enough between two texels to leave a copy of the same size alone: indices into a palette get off by one
    const bool sameSize = rect.width == int(texture->size.width) && rect.height == int(texture->size.height);
    bindRaw(0, source, depth || sameSize ? GL_NEAREST : GL_LINEAR);
    const float w = from.width, h = from.height;
    blit(kind, texture->size.width, texture->size.height, rect.x / w, rect.y / h, (rect.x + rect.width) / w, (rect.y + rect.height) / h);
    bindTarget();
}

// The picture with distances as alpha, for water: 32 is 0, 32768 is 1, and each doubling of the distance a tenth
static bool copyWithDistances(const TextureHandle& texture, ClipRect rect) {
    // The first copy in a picture is half as large, and each of its texels is made of 2 x 2 pixels
    const bool half = rect.width >= int(texture->size.width) * 3 / 2;
    static GLuint programs[2];
    if (!programs[0]) {
        for (const bool h : {false, true}) {
            // The nearest of the pixels around, so that no filtered sample has some of a figure's color but not its distance
            std::string body = h ? "  float z = 1.0;\n" : "  float z = depth(uv);\n";
            for (const char* offset : {"f[1].xy", "f[1].zw", "f[2].xy", "f[2].zw"}) {
                if (h || offset[2] == '1') body += fmt::format("  z = min(z, min(depth(uv + {0}), depth(uv - {0})));\n", offset);
            }
            body += "  float near = max(z * f[0].x + f[0].y, 0.00002);\n"
                    "  result = float4(tex2D(t1, uv).rgb, saturate(log2(near) * -0.1 - 0.5));\n";
            programs[h] = screenProgram("", body.c_str(), h ? 3 : 2, 2, true, "copy with distances");
        }
        applied.program = ~0u;
    }
    const GLuint program = programs[half];
    float proj[4][4];
    copyRows(&proj[0], &g_gxState.proj, 4);
    if (!program || proj[2][3] == 0.f) {
        return false;
    }
    const float w = efb.width, h = efb.height;
    const GLuint depths = depthTexture(efb);
    bindCopyTarget(texture->texture.gl, texture->size.width, texture->size.height);
    bindRaw(0, depths, GL_NEAREST);
    const bool sameSize = rect.width == int(texture->size.width) && rect.height == int(texture->size.height);
    bindRaw(1, efb.color, sameSize ? GL_NEAREST : GL_LINEAR);
    // The depth is 1 - a + b / distance, with a and b of the projection
    const float x = 0.5f / w, y = 0.5f / h;
    const float values[3][4] = {{1.f / proj[2][3], (proj[2][2] - 1.f) / proj[2][3]}, {half ? x : 2 * x, half ? y : 0.f, half ? x : 0.f, half ? -y : 2 * y},
                                {3 * x, 3 * y, 3 * x, -3 * y}};
    fillScreen(program, texture->size.width, texture->size.height, rect.x / w, rect.y / h, (rect.x + rect.width) / w, (rect.y + rect.height) / h,
               false, values, half ? sizeof(values) : 2 * sizeof(values[0]));
    bindTarget();
    return true;
}
}  // namespace aurora::gfx

namespace vita {
bool copyWhenUsed = false;
bool waterTakesAll = false;
bool manyPasses = false;
bool traceSplit = false;
namespace {
void copyLater(bool now, bool distances) {
    if (now && waitingCopy.texture) {
        const auto copy = std::exchange(waitingCopy, {});
        sceneCopy = {copy.texture->texture.gl, distances && aurora::gfx::copyWithDistances(copy.texture, copy.rect)};
        if (!sceneCopy.distances) aurora::gfx::copyInto(copy.texture, efb, efb.color, copy.rect, copy.kind, false);
        frameStats.copies++;
    }
    waitingCopy = {};
}
}  // namespace
}  // namespace vita

namespace aurora::gfx {
bool uses_reversed_z() noexcept { return gx::UseReversedZ; }  // For what mods learn about the camera
void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt format, GXPixelFmt pixelFormat) {
    flushDraws();
    clearNow();
    const bool depth = gx::is_depth_format(format);
    const int kind = format | (gx::efb_has_alpha(pixelFormat) ? 0 : 0x100);
    if (waitingCopy.texture == texture) copyLater(false);
    if (rect.width > 0 && rect.height > 0 && texture->texture.gl) {
        if (copyWhenUsed && target == &efb && !depth && !clearColor && !clearAlpha && !clearDepth) {
            copyLater(true);
            waitingCopy = {texture, rect, kind};
            return;
        }
        frameStats.copies++;
        copyInto(texture, *target, depth ? depthTexture(*target) : target->color, rect, kind, depth);
    }
    if (target != &efb) {
        if (clearColor || clearAlpha || clearDepth) {
            offscreenClear = {true, clearColor, clearAlpha, clearDepth, rect, clearColorValue, 1.f - clearDepthValue};
        }
    } else if (clearColor || clearAlpha || clearDepth) {
        setScissor(rect.x, rect.y, rect.width, rect.height);
        clearTarget(clearColor, clearAlpha, clearDepth, clearColorValue, 1.f - clearDepthValue);
    }
}

static std::vector<tex_palette_conv::ConvRequest> laterConversions;

void convertLater() {
    for (auto& request : laterConversions) queue_palette_conv(std::move(request));
    laterConversions.clear();
}

void queue_palette_conv(tex_palette_conv::ConvRequest req) {
    // Between two draws of the picture this costs 3 ms. If there is something in it already, that will do for this picture
    if (req.known && target == &efb && !clearWaits) {
        std::erase_if(laterConversions, [&](const auto& other) { return other.dst == req.dst; });
        laterConversions.push_back(std::move(req));
        return;
    }
    flushDraws();
    const auto& gl = req.dst->texture.gl;
    bindCopyTarget(gl, req.dst->size.width, req.dst->size.height);
    bindRaw(0, req.src->texture.gl->id, GL_NEAREST);
    bindRaw(1, req.tlut->texture.gl->id, GL_NEAREST);
    blit(req.variant == tex_palette_conv::Variant::FromFloat4 ? 0xfd : 0xfe, req.dst->size.width, req.dst->size.height, 0.f, 0.f, 1.f, 1.f);
    bindTarget();
}

namespace tex_copy_conv {
bool needs_conversion(GXTexFmt) { return true; }
}  // namespace tex_copy_conv

uint32_t align_uniform(uint32_t value) { return value; }
Range push_uniform(const uint8_t*, size_t) { return {}; }

namespace detail {
Resources& resources() noexcept {
    static Resources value;
    return value;
}
}  // namespace detail

namespace depth_peek {
void request_snapshot() noexcept { peekRequested.store(true); }

bool read_latest(uint16_t x, uint16_t y, uint32_t& z) noexcept {
    if (!peekValid) {
        return false;
    }
    const uint32_t px = std::min<uint32_t>(x * PeekWidth / 608, PeekWidth - 1), py = std::min<uint32_t>(y * PeekHeight / 448, PeekHeight - 1);
    const uint32_t value = peekData[py * PeekWidth + px];  // Bytes: high, middle, low
    z = (value & 0xff) << 16 | (value & 0xff00) | ((value >> 16) & 0xff);
    return true;
}
}  // namespace depth_peek
}  // namespace aurora::gfx
