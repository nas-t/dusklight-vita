// The GX renderer of the Vita. Everything here runs on the thread of fifo.cpp, which owns OpenGL.
#pragma once

#include "gx/gx.hpp"
#include "gx/shader_info.hpp"

#include <vitaGL.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <list>
#include <memory>
#include <vector>

namespace vita {
// fifo.cpp: runs a function on the graphics thread after everything sent so far
using Task = void (*)();
void onGl(Task task, bool wait);
void endStream(Task task);  // The frame is written. The task runs after it. The next one can be written at once.
void waitForLastFrame();    // Game thread: until the frame before is drawn
extern unsigned frameWaits;

// --- shader_cg.cpp -------------------------------------------------------------------------------------------------

// What a draw writes into the uniforms of a stage. Every uniform is a number of float4 registers.
enum class Uni : uint8_t {
    // Vertex stage
    Projection,     // 4
    CurrentPos,     // 3: position matrix of the draw
    AllPosTex,      // 60: matrices 0..59 as in the matrix memory of GX
    CurrentNrm,     // 3
    AllNrm,         // 30
    TexMtx,         // 3: index = first row / 3 (10..19)
    PostMtx,        // 3
    MatColor,       // 1: index = channel
    AmbColor,       // 1
    Line,           // 1: half width and height in clip space, texture offset, aspect
    LineMask,       // 2
    Fog,            // 1: a, b - far, far - near, c
    LightPos,       // 1: index = light
    Lights,         // 1 + 8 * 5: number, then only the lights that are on. index = channel. Always last
    // Fragment stage
    TevReg,         // 1: index = register
    TevRegWrapped,  // 1: as the inputs a, b and c see it (8 bits)
    KColor,         // 1
    FogColor,       // 1
    TexScale,       // 1: index = texture coordinate
    TexSize,        // 1: index = texture map
    IndMtx,         // 2
    DstAlpha,       // 1
};

struct UniformItem {
    Uni kind;
    uint8_t index;
    uint16_t reg;
};

// Which attributes the vertices in memory have. The order is fixed, see vertexLayout().
enum LayoutBit : uint32_t {
    LayoutIndex0 = 1 << 0,  // position matrix, texture matrices 0 to 2
    LayoutIndex1 = 1 << 1,  // texture matrices 3 to 6
    LayoutNormal = 1 << 2,
    LayoutNbt = 1 << 3,
    LayoutColor0 = 1 << 4,
    LayoutColor1 = 1 << 5,
    LayoutTex0 = 1 << 6,    // up to bit 13
    LayoutLine = 1 << 14,   // other end and corner of a line or point
    LayoutCopies = 1 << 15,  // a second stream with a LeafCopy for each copy
};
uint32_t layoutStride(uint32_t layout);
uint32_t layoutOf(const aurora::gx::ShaderConfig& config);

// A constant of the fragment stage that makes the shader shorter when it is 0 or 1
struct ConstantUse {
    Uni kind;
    uint8_t index, parts;  // 1: color, 2: alpha
    uint16_t reg;
};

struct Program {
    GLuint id = 0;
    bool usable = false;
    uint32_t number = 0;
    uint32_t layout = 0;
    uint16_t vertexSize = 0, fragmentSize = 0;  // float4 registers
    std::vector<UniformItem> vertex, fragment;
    aurora::gx::ShaderInfo info;
    // The same program for certain values of these constants, with the same registers. None: there is no such program
    std::vector<ConstantUse> constants;
    std::vector<std::pair<uint64_t, const Program*>> variants;
    std::unique_ptr<aurora::gx::ShaderConfig> config;
    uint64_t vertexHash = 0;
    bool replaceAlpha = false;
    uint8_t movedMaps = 0;  // Textures that are read at places another texture moves
    unsigned options = 0;   // What findProgram got as sameLights
};
// What of the constants is 0 or 1, two bits for each color and each alpha, and the program for that
uint64_t knownConstants(const Program& program, const float (*registers)[4]);
const Program& findVariant(const Program& program, uint64_t known);

// The program for the state of GX, not usable while its shaders are compiled, unless `wait`. `sameLights`: per channel, whether alpha has the same lights as the color
// Bit 2: many copies. Bit 3: the texture map in bits 4 to 6 is a copy of the picture with distances as alpha, see copyLater
// Fills hash if it is 0: what the attributes of the config are
const Program& findProgram(const aurora::gx::ShaderConfig& config, uint32_t (&attributeHash)[2], bool replaceAlpha, unsigned sameLights,
                           bool wait);
bool finishShaders();  // Once in a frame. True if programs have become usable.
// A program of a fragment shader with uniforms f[size] and samplers t0, t1 .., that sets `result` for `uv`. With depths, depth(uv) reads t0
GLuint screenProgram(const char* functions, const char* body, int size, int samplers, bool depths, const char* name);
void initShaders();

// --- draw_gl.cpp ---------------------------------------------------------------------------------------------------

void flushDraws();
extern int frameBuffers;  // How many there are
bool dropSpare();         // Deletes one that waits for another use
void setSky(bool on);  // See vitaDrawSky
void mapPicture(bool keep);  // See vitaMapPicture
void slide(int what);  // The picture that gets shown next stays, 0: until 2, and then leaves to the right, 1: to the left
extern std::atomic<bool> pagesMove;
void noMoreDepths();  // See vitaNoMoreDepths
// Darkens corners and what lies close to something else, from the depths so far. For an ordinary perspective
void drawOcclusion(bool only, float strength, float nearZ, float farZ, float scaleY);
void drawFocus(float blurX, float blurY, float start, bool inverse);  // With the picture as texture 0
struct BloomValues {
    float point, blurX, blurY, brightness;
    float parts[4];  // Of the next smaller size that gets added
    float color[4];
    bool screen;
};
void drawBloom(const BloomValues& values);  // With the picture as texture 0
void initRenderer();
void beginFrame();
extern bool copyWhenUsed;  // Applies to the next copy of the picture
void endFrame();  // Shows the picture
void drawVertices(GXPrimitive prim, GXVtxFmt fmt, uint32_t vertexCount, const uint8_t* vertices, const uint16_t* indices,
                  uint32_t indexCount, bool isStatic);
uint32_t vertexSize(GXVtxFmt fmt);  // in the command stream
// Triangles drawn once for every LeafCopy. In the last color of the vertices, 255 stands for the color of the copy
void drawCopies(GXVtxFmt fmt, uint32_t vertexCount, const uint8_t* vertices, const uint8_t* indices, uint32_t indexCount,
                const uint8_t* copies, uint32_t copyCount);
void* streamAlloc(uint32_t size);

struct FrameStats {
    uint32_t draws, merged, meshes, meshBuilds, vertices, streamed, copies, shaders, shaderBuilds;
};
extern FrameStats frameStats;

// --- gfx_texture.cpp -----------------------------------------------------------------------------------------------

void bindTexture(unsigned unit, const aurora::gfx::TextureBind& bind);
void bindRaw(unsigned unit, GLuint texture, GLenum filter);
aurora::gfx::TextureHandle newBc3Texture(uint32_t width, uint32_t height, uint32_t mips, const uint8_t* data);
extern uint64_t textureMemory;
}  // namespace vita
