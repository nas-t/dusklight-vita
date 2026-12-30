// Turns the state of the GX pipeline (transform, lighting, texture coordinates, TEV) into shaders in GLSL.
// Follows Aurora's gx/shader.cpp, which does the same for WebGPU.
#include "platform.hpp"
#include "render.hpp"
#include "helpers/batch.hpp"

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <fmt/format.h>
#include <xxhash.h>
#include <vsc_vita.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace vita {
using namespace aurora::gx;
using aurora::Module;

namespace {
constexpr Module Log{"vita::shader"};
constexpr uint32_t GeneratorVersion = 2;  // Raise it when the shaders change: the files of older versions are not used

using fmt::format;

bool isAlphaBump(GXChannelID id) { return id == GX_ALPHA_BUMP || id == GX_ALPHA_BUMPN; }
bool isEmboss(GXTexGenType type) { return type >= GX_TG_BUMP0 && type <= GX_TG_BUMP7; }

const char* channelName(GXTevColorChan c) {
    static const char* const names[] = {"r", "g", "b", "a"};
    return names[c & 3];
}

bool usesTexture(const TevStage& s) {
    if (s.texMapId == GX_TEXMAP_NULL) {
        return false;
    }
    const auto c = [](GXTevColorArg a) { return a == GX_CC_TEXC || a == GX_CC_TEXA; };
    const auto a = [](GXTevAlphaArg x) { return x == GX_CA_TEXA; };
    return c(s.colorPass.a) || c(s.colorPass.b) || c(s.colorPass.c) || c(s.colorPass.d) || a(s.alphaPass.a) ||
           a(s.alphaPass.b) || a(s.alphaPass.c) || a(s.alphaPass.d);
}

uint16_t registerCount(Uni kind) {
    switch (kind) {
    case Uni::Projection: return 4;
    case Uni::CurrentPos: case Uni::CurrentNrm: case Uni::TexMtx: case Uni::PostMtx: return 3;
    case Uni::AllPosTex: return 60;
    case Uni::AllNrm: return 30;
    case Uni::LineMask: case Uni::IndMtx: return 2;
    case Uni::Lights: return 1 + 8 * 5;
    default: return 1;
    }
}

// The code is written with float4, lerp and the like
constexpr const char* GlslPrelude =
    "#version 450\n"
    "#define float2 vec2\n#define float3 vec3\n#define float4 vec4\n"
    "#define half float\n#define half2 vec2\n#define half3 vec3\n#define half4 vec4\n"
    "#define lerp mix\n#define saturate(x) clamp(x, 0.0, 1.0)\n"
    "#define tex2D texture\n#define tex2Dproj textureProj\n"
    "#define fmod(x, y) ((x) - (y) * trunc((x) / (y)))\n";

struct Registers {
    std::vector<UniformItem>& items;
    uint16_t size = 0;

    int get(Uni kind, unsigned index, unsigned = 1) {
        for (const auto& item : items) {
            if (item.kind == kind && item.index == index) {
                return item.reg;
            }
        }
        const uint16_t reg = size;
        items.push_back({kind, static_cast<uint8_t>(index), reg});
        size += registerCount(kind);
        return reg;
    }
};

struct Generator {
    const ShaderConfig& config;
    const ShaderInfo& info;
    bool replaceAlpha;
    unsigned sameLights;
    uint32_t layout;
    Registers vs, fs;
    std::string vertex, fragment;          // What main() does
    std::string glslVertex, glslFragment;  // The whole shaders

    // Which constants are used, and for a variant what is known of them
    enum Known { Anything, Zero, One, Unit /* from 0 to 1 */ };
    std::vector<ConstantUse> constants;
    bool variant = false;
    uint64_t knownValues = 0;

    Known use(Uni kind, unsigned index, bool alpha) {
        const uint8_t part = alpha ? 2 : 1;
        for (size_t i = 0; i < constants.size(); i++) {
            auto& c = constants[i];
            if (c.kind == kind && c.index == index) {
                if (!variant) c.parts |= part;
                return variant ? Known(knownValues >> (i * 4 + (alpha ? 2 : 0)) & 3) : Anything;
            }
        }
        if (!variant) constants.push_back({kind, static_cast<uint8_t>(index), part, fs.get(kind, index)});
        return Anything;
    }

    std::string f(Uni kind, unsigned index, unsigned count = 1, unsigned offset = 0) {
        return format("f[{}]", fs.get(kind, index, count) + offset);
    }
    std::string v(Uni kind, unsigned index, unsigned count = 1, unsigned offset = 0) {
        return format("u[{}]", vs.get(kind, index, count) + offset);
    }

    // Water shows what lies behind it at places that waves move. There the copy of the picture can have a figure that stands
    // in front of the water. Its edges then seemed to run out into the water. The distance in the alpha of the copy tells.
    bool behind() const { return sameLights & 8; }
    int behindMap() const { return sameLights >> 4 & 7; }

    // --- Vertex stage ---

    bool has(GXAttr attr) const { return config.attrs[attr].attrType != GX_NONE; }

    std::string color(int i) const {
        if (!has(GXAttr(GX_VA_CLR0 + i))) return "float4(0.0,0.0,0.0,0.0)";
        const bool own = (layout & LayoutCopies) && (i == 1 || !has(GX_VA_CLR1));  // See drawCopies
        return own ? format("(aClr{} * aCopyClr)", i) : format("aClr{}", i);
    }

    std::string texIndex(int i) const {  // Texture matrix of the vertex
        return i < 3 ? format("aIdx0.{}", "yzw"[i]) : format("aIdx1.{}", "xyzw"[(i - 3) & 3]);
    }

    void lightLoop(int channel, const ColorChannelConfig& cc, const char* sum) {
        // Only the lights that are on are in the registers, so the loop ends early
        const int base = vs.get(Uni::Lights, channel, 1 + 8 * 5);
        const bool spec = cc.attnFn == GX_AF_SPEC;
        vertex += format(
            "  for (int i = 0; i < 8; i++) {{\n"
            "    if (float(i) >= u[{0}].x) break;\n"
            "    int l = {1} + i * 5;\n"
            "    float3 ldir = u[l].xyz - mv;\n"
            "    float dist2 = dot(ldir, ldir);\n"
            "    float dist = sqrt(dist2);\n"
            "    ldir = ldir / dist;\n"
            "    float attn = 1.0;\n",
            base, base + 1);
        if (cc.attnFn == GX_AF_SPOT) {
            vertex +=
                "    float cosine = max(0.0, dot(ldir, u[l + 1].xyz));\n"
                "    attn = max(0.0, dot(u[l + 3].xyz, float3(1.0, cosine, cosine * cosine)) /\n"
                "      dot(u[l + 4].xyz, float3(1.0, dist, dist2)));\n";
        } else if (spec) {
            vertex += format(
                "    attn = dot(nrm, ldir) >= 0.0 ? max(0.0, dot(nrm, u[l + 1].xyz)) : 0.0;\n"
                "    float3 powers = float3(1.0, attn, attn * attn);\n"
                "    attn = max(0.0, dot(u[l + 3].xyz, powers) / max(0.0, dot({}, powers)));\n",
                cc.diffFn != GX_DF_NONE ? "normalize(u[l + 4].xyz)" : "u[l + 4].xyz");
        }
        if (cc.diffFn == GX_DF_SIGN) {
            vertex += "    attn *= dot(ldir, nrm);\n";
        } else if (cc.diffFn == GX_DF_CLAMP) {
            vertex += "    attn *= max(0.0, dot(ldir, nrm));\n";
        }
        vertex += format("    {} += attn * u[l + 2];\n  }}\n", sum);
    }

    void lighting(int i) {
        const auto& cc = config.colorChannels[i];
        const auto& ca = config.colorChannels[i + 2];
        const auto source = [&](Uni kind, GXColorSrc src, int channel) {
            return src == GX_SRC_VTX ? color(i) : v(kind, channel);
        };
        const std::string matC = source(Uni::MatColor, cc.matSrc, i), matA = source(Uni::MatColor, ca.matSrc, i + 2);
        const std::string mat = matC == matA ? matC : format("float4({}.rgb, {}.a)", matC, matA);
        if (!cc.lightingEnabled && !ca.lightingEnabled) {
            vertex += format("  oClr{} = {};\n", i, mat);
            return;
        }
        const std::string ambC = cc.lightingEnabled ? source(Uni::AmbColor, cc.ambSrc, i) : "float4(1.0,1.0,1.0,1.0)";
        const std::string ambA = ca.lightingEnabled ? source(Uni::AmbColor, ca.ambSrc, i + 2) : "float4(1.0,1.0,1.0,1.0)";
        const bool shared = cc.lightingEnabled && ca.lightingEnabled && (sameLights & (1u << i)) && cc.attnFn == ca.attnFn &&
                            cc.diffFn == ca.diffFn;
        vertex += format("  {{\n  float4 lit = float4({}.rgb, {}.a);\n", ambC, ambA);
        if (shared) {
            lightLoop(i, cc, "lit");
        } else {
            if (cc.lightingEnabled) {
                vertex += "  float4 sumc = float4(0.0,0.0,0.0,0.0);\n";
                lightLoop(i, cc, "sumc");
                vertex += "  lit.rgb += sumc.rgb;\n";
            }
            if (ca.lightingEnabled) {
                vertex += "  float4 suma = float4(0.0,0.0,0.0,0.0);\n";
                lightLoop(i + 2, ca, "suma");
                vertex += "  lit.a += suma.a;\n";
            }
        }
        vertex += format("  oClr{} = {} * clamp(lit, 0.0, 1.0);\n  }}\n", i, mat);
    }

    void texCoords() {
        // Emboss needs the coordinate of another one, which comes first
        for (int i = 0; i < 8; i++) {
            if (!info.sampledTexCoords.test(i)) {
                continue;
            }
            const auto& tcg = config.tcgs[i];
            if (isEmboss(tcg.type)) {
                vertex += format(
                    "  float3 bl{0} = normalize({1}.xyz - mv);\n"
                    "  float2 tc{0} = tc{2}.xy + float2(dot(bl{0}, rotate(aTan.xyz)), dot(bl{0}, rotate(aBin.xyz)));\n"
                    "  oTex{0} = tc{0};\n",
                    i, v(Uni::LightPos, tcg.type - GX_TG_BUMP0), tcg.embossSrc);
                continue;
            }
            std::string src;
            if (tcg.src >= GX_TG_TEX0 && tcg.src <= GX_TG_TEX7) {
                const int t = tcg.src - GX_TG_TEX0;
                src = has(GXAttr(GX_VA_TEX0 + t)) ? format("float4(aTex{}, 1.0, 1.0)", t) : "float4(0.0,0.0,1.0,1.0)";
            } else if (tcg.src == GX_TG_POS) {
                src = "float4(aPos, 1.0)";
            } else if (tcg.src == GX_TG_NRM) {
                src = has(GX_VA_NRM) ? "float4(aNrm.xyz, 1.0)" : "float4(1.0,0.0,0.0,1.0)";
            } else if (tcg.src == GX_TG_COLOR0 || tcg.src == GX_TG_COLOR1) {
                src = color(tcg.src - GX_TG_COLOR0);
            } else if (tcg.src == GX_TG_BINRM && (layout & LayoutNbt)) {
                src = "float4(aBin.xyz, 1.0)";
            } else if (tcg.src == GX_TG_TANGENT && (layout & LayoutNbt)) {
                src = "float4(aTan.xyz, 1.0)";
            } else {
                src = "float4(0.0,0.0,1.0,1.0)";
            }
            vertex += format("  float4 ts{} = {};\n", i, src);
            if (tcg.type == GX_TG_MTX2x4 || tcg.type == GX_TG_MTX3x4) {
                if (has(GXAttr(GX_VA_TEX0MTXIDX + i)) && i < 7) {
                    const int base = vs.get(Uni::AllPosTex, 0, 60);
                    vertex += format("  float3 tc{0} = mul3(ts{0}, int({1}) + {2});\n", i, texIndex(i), base);
                } else if (tcg.mtx == GX_IDENTITY) {
                    vertex += format("  float3 tc{0} = ts{0}.xyz;\n", i);
                } else {
                    vertex += format("  float3 tc{0} = mul3(ts{0}, {1});\n", i, vs.get(Uni::TexMtx, tcg.mtx / 3, 3));
                }
                if (tcg.type == GX_TG_MTX2x4) {
                    vertex += format("  tc{}.z = 1.0;\n", i);
                }
            } else {
                vertex += format("  float3 tc{0} = float3(ts{0}.xy, 1.0);\n", i);
            }
            if (tcg.normalize) {
                vertex += format("  tc{0} = normalize(tc{0});\n", i);
            }
            if (tcg.postMtx != GX_PTIDENTITY) {
                vertex += format("  tc{0} = mul3(float4(tc{0}, 1.0), {1});\n", i,
                                 vs.get(Uni::PostMtx, (tcg.postMtx - GX_PTTEXMTX0) / 3, 3));
            }
            if (config.lineMode == 3) {
                vertex += format("  tc{0}.xy += float2(corner.x > 0.0 ? 1.0 : 0.0, corner.y) * {1}.z * u[{2}].{3};\n", i,
                                 v(Uni::Line, 0), vs.get(Uni::LineMask, 0, 2) + i / 4, "xyzw"[i % 4]);
            } else if (config.lineMode != 0) {
                vertex += format("  tc{0}.y += (corner.x > 0.0 ? 1.0 : 0.0) * {1}.z * u[{2}].{3};\n", i, v(Uni::Line, 0),
                                 vs.get(Uni::LineMask, 0, 2) + i / 4, "xyzw"[i % 4]);
            }
            vertex += format("  oTex{0} = tc{0}{1};\n", i, tcg.type == GX_TG_MTX3x4 ? "" : ".xy");
        }
    }

    void vertexStage() {
        const bool palette = has(GX_VA_PNMTXIDX);
        bool normal = info.lightingEnabled;
        if (palette) {
            const int base = vs.get(Uni::AllPosTex, 0, 60);
            vertex += format("  int m = int(aIdx0.x);\n  float3 mv = mul3(float4(aPos, 1.0), m + {});\n", base);
        } else {
            if (layout & LayoutCopies) {
                vertex += "  float4 local = float4(aPos, 1.0);\n"
                          "  float3 placed = float3(dot(local, aCopy0), dot(local, aCopy1), dot(local, aCopy2));\n";
            }
            vertex += format("  float3 mv = mul3(float4({}, 1.0), {});\n", layout & LayoutCopies ? "placed" : "aPos",
                             vs.get(Uni::CurrentPos, 0, 3));
        }
        const int proj = vs.get(Uni::Projection, 0, 4);
        vertex += format("  float4 clip = project(mv, {});\n", proj);
        if (config.lineMode != 0) {
            const std::string line = v(Uni::Line, 0);
            vertex += "  float2 corner = aCorner.xy;\n";
            if (config.lineMode == 3) {
                vertex += format("  clip.xy += float2(corner.x, corner.y * 2.0 - 1.0) * {}.xy * clip.w;\n", line);
            } else {
                // Across the direction of the line in pixels
                vertex += format(
                    "  float4 other = project(mul3(float4(aEnd, 1.0), {0}), {1});\n"
                    "  float2 delta = (other.xy / other.w - clip.xy / clip.w) / {2}.xy;\n"
                    "  float len = dot(delta, delta);\n"
                    "  delta = len > 1e-10 ? delta / sqrt(len) : float2(1.0, 0.0);\n"
                    "  if (corner.y > 0.5) delta = -delta;\n"
                    "  clip.xy += float2(-delta.y, delta.x) * corner.x * {2}.xy * clip.w;\n",
                    palette ? format("m + {}", vs.get(Uni::AllPosTex, 0, 60)) : format("{}", vs.get(Uni::CurrentPos, 0, 3)),
                    proj, line);
            }
        }
        for (int i = 0; i < 8; i++) {
            if (info.sampledTexCoords.test(i) && isEmboss(config.tcgs[i].type)) {
                normal = true;
            }
        }
        std::string functions =
            "float3 mul3(float4 p, int r) { return float3(dot(p, u[r]), dot(p, u[r + 1]), dot(p, u[r + 2])); }\n"
            "float4 project(float3 p, int r) { float4 q = float4(p, 1.0);\n"
            "  return float4(dot(q, u[r]), dot(q, u[r + 1]), dot(q, u[r + 2]), dot(q, u[r + 3])); }\n";
        if (normal) {
            const std::string base =
                palette ? format("m + {}", vs.get(Uni::AllNrm, 0, 30)) : format("{}", vs.get(Uni::CurrentNrm, 0, 3));
            // `rotate` as a macro, since it needs the matrix of the vertex
            functions += format("#define rotate(n) mul3(float4(n, 0.0), {})\n", base);
            vertex += format(
                "  float3 nrm = rotate({});\n  float nlen = dot(nrm, nrm);\n  if (nlen > 1e-10) nrm = nrm / sqrt(nlen);\n",
                has(GX_VA_NRM) ? "aNrm.xyz" : "float3(1.0, 0.0, 0.0)");
        }
        for (int i = 0; i < 2; i++) {
            if (info.sampledColorChannels.test(i)) {
                lighting(i);
            }
        }
        texCoords();
        if (config.fogType != GX_FOG_NONE) {
            // The part of the fog that is linear in the picture: x / y (perspective) or x, without what stays clear
            const std::string fog = v(Uni::Fog, 0);
            if (config.fogType & 8) {
                vertex += format("  oFog = {0}.x * ({0}.y + clip.z * {0}.z) - {0}.w;\n", fog);
            } else {
                // The constants fit to the projection, so that x / y grows evenly with the distance
                vertex += format("  oFog = {0}.x * clip.w / ({0}.y * clip.w - clip.z * {0}.z) - {0}.w;\n", fog);
            }
        }
        if (behind()) vertex += "  oFar = clip.w;\n";
        // GX has depths from -w to 0
        vertex += "  oPos = float4(clip.xy, 2.0 * clip.z + clip.w, clip.w);\n";

        glslVertex = format("{}layout(push_constant) uniform Uniforms {{ vec4 u[{}]; }};\n", GlslPrelude, vs.size);
        glslVertex += between("out", "o");
        int location = 0;
        const auto input = [&](const char* type, const std::string& name) {
            glslVertex += format("layout(location = {}) in {} {};\n", location++, type, name);
        };
        input("vec3", "aPos");
        if (layout & LayoutIndex0) input("vec4", "aIdx0");
        if (layout & LayoutIndex1) input("vec4", "aIdx1");
        if (layout & LayoutNormal) input("vec4", "aNrm");
        if (layout & LayoutNbt) input("vec4", "aBin"), input("vec4", "aTan");
        for (int i = 0; i < 2; i++) {
            if (layout & (LayoutColor0 << i)) input("vec4", format("aClr{}", i));
        }
        for (int i = 0; i < 8; i++) {
            if (layout & (LayoutTex0 << i)) input("vec2", format("aTex{}", i));
        }
        if (layout & LayoutLine) input("vec3", "aEnd"), input("vec2", "aCorner");
        if (layout & LayoutCopies) input("vec4", "aCopy0"), input("vec4", "aCopy1"), input("vec4", "aCopy2"), input("vec4", "aCopyClr");
        glslVertex += format("out gl_PerVertex {{ vec4 gl_Position; }};\n#define oPos gl_Position\n{}void main() {{\n{}}}\n", functions, vertex);
    }

    // GLSL: what goes from the vertex to the fragment stage
    std::string between(const char* way, const char* prefix) const {
        std::string out;
        int location = 0;
        const auto add = [&](int size, const std::string& name) {
            out += format("layout(location = {}) {} {} {}{};\n", location++, way, size == 1 ? "float" : format("vec{}", size), prefix, name);
        };
        for (int i = 0; i < 2; i++) {
            if (info.sampledColorChannels.test(i)) add(4, format("Clr{}", i));
        }
        for (int i = 0; i < 8; i++) {
            if (info.sampledTexCoords.test(i)) add(config.tcgs[i].type == GX_TG_MTX3x4 ? 3 : 2, format("Tex{}", i));
        }
        if (config.fogType != GX_FOG_NONE) add(1, "Fog");
        if (behind()) add(1, "Far");
        return out;
    }

    // --- Fragment stage ---

    std::string alphaBump(const TevStage& stage) {
        if (stage.indTexStage >= config.numIndStages || stage.indTexAlphaSel == GX_ITBA_OFF) {
            return "0.0";
        }
        const float unit = stage.indTexFormat == GX_ITF_5 ? 32.f : stage.indTexFormat == GX_ITF_4 ? 16.f : 8.f;
        std::string value = format("floor(ind{}.{} / {:.1f}) * {:.1f} / {}", underlying(stage.indTexStage),
                                   "?xyz"[stage.indTexAlphaSel], unit, unit,
                                   stage.channelId == GX_ALPHA_BUMPN ? "248.0" : "255.0");
        return format("half({})", value);
    }

    std::string konstant(int sel, bool alpha) {  // Selections of color and alpha share the numbers
        if (sel <= GX_TEV_KCSEL_1_8) {
            const auto number = format("{:.3f}", (8 - sel) / 8.f);
            return alpha ? number : format("half3({0},{0},{0})", number);
        }
        const bool whole = !alpha && sel >= GX_TEV_KCSEL_K0 && sel <= GX_TEV_KCSEL_K3;
        const int part = sel - GX_TEV_KCSEL_K0_R;
        const Known known = whole ? use(Uni::KColor, sel - GX_TEV_KCSEL_K0, false) : use(Uni::KColor, part & 3, (part >> 2 & 3) == 3);
        if (known == Zero) return "";
        if (known == One) return alpha ? "1.0" : "half3(1.0,1.0,1.0)";
        if (whole) {
            return format("half3({}.rgb)", f(Uni::KColor, sel - GX_TEV_KCSEL_K0));
        }
        const int n = sel - GX_TEV_KCSEL_K0_R;
        const auto value = format("{}.{}", f(Uni::KColor, n & 3), "rgba"[(n >> 2) & 3]);
        return alpha ? format("half({})", value) : format("half3({0},{0},{0})", value);
    }

    // State of the registers of the TEV while the code is written
    struct Range {
        float low, high;
        bool wrapped() const { return low >= 0.f && high <= 1.f; }
    };
    Range colorRange[4]{}, alphaRange[4]{};

    std::string registerValue(int reg, bool alpha, bool raw) {
        static const char* const names[] = {"prev", "c0", "c1", "c2"};
        const char* part = alpha ? "a" : "rgb";
        const bool own = alpha ? alphaWritten[reg] : colorWritten[reg];
        if (!own) {
            const Known known = use(raw ? Uni::TevReg : Uni::TevRegWrapped, reg, alpha);
            if (known == Zero) return "";
            if (known == One) return alpha ? "1.0" : "half3(1.0,1.0,1.0)";
            const auto reg4 = f(raw ? Uni::TevReg : Uni::TevRegWrapped, reg);
            return format("{}({}.{})", alpha ? "half" : "half3", reg4, part);
        }
        const auto value = format("{}.{}", names[reg], part);
        if (raw || (alpha ? alphaRange[reg] : colorRange[reg]).wrapped()) {
            return value;
        }
        return format("wrap{}({})", alpha ? 1 : 3, value);
    }
    bool colorWritten[4]{}, alphaWritten[4]{};

    static std::string three(const std::string& value) { return value.empty() ? "" : format("half3({0},{0},{0})", value); }

    std::string colorArg(GXTevColorArg arg, int index, const TevStage& stage, bool raw) {
        switch (arg) {
        case GX_CC_CPREV: case GX_CC_C0: case GX_CC_C1: case GX_CC_C2:
            return registerValue((arg - GX_CC_CPREV) / 2, false, raw);
        case GX_CC_APREV: case GX_CC_A0: case GX_CC_A1: case GX_CC_A2:
            return three(registerValue((arg - GX_CC_APREV) / 2, true, raw));
        case GX_CC_TEXC: {
            if (stage.texMapId == GX_TEXMAP_NULL) return "half3(1.0,1.0,1.0)";
            const auto& swap = config.tevSwapTable[stage.tevSwapTex];
            return format("{}.{}{}{}", samples[index], channelName(swap.red), channelName(swap.green), channelName(swap.blue));
        }
        case GX_CC_TEXA: {
            if (stage.texMapId == GX_TEXMAP_NULL) return "half3(1.0,1.0,1.0)";
            const char* c = channelName(config.tevSwapTable[stage.tevSwapTex].alpha);
            return format("{0}.{1}{1}{1}", samples[index], c);
        }
        case GX_CC_RASC: case GX_CC_RASA: {
            if (stage.channelId == GX_COLOR_ZERO || stage.channelId == GX_COLOR_NULL) return "half3(0.0,0.0,0.0)";
            if (isAlphaBump(stage.channelId)) return three(alphaBump(stage));
            const auto& swap = config.tevSwapTable[stage.tevSwapRas];
            const int i = color_channel(stage.channelId);
            if (arg == GX_CC_RASA) return format("ras{0}.{1}{1}{1}", i, channelName(swap.alpha));
            return format("ras{}.{}{}{}", i, channelName(swap.red), channelName(swap.green), channelName(swap.blue));
        }
        case GX_CC_ONE: return "half3(1.0,1.0,1.0)";
        case GX_CC_HALF: return "half3(0.5,0.5,0.5)";
        case GX_CC_KONST: return konstant(stage.kcSel, false);
        default: return "";
        }
    }

    std::string alphaArg(GXTevAlphaArg arg, int index, const TevStage& stage, bool raw) {
        switch (arg) {
        case GX_CA_APREV: case GX_CA_A0: case GX_CA_A1: case GX_CA_A2:
            return registerValue(arg - GX_CA_APREV, true, raw);
        case GX_CA_TEXA:
            if (stage.texMapId == GX_TEXMAP_NULL) return "1.0";
            return format("{}.{}", samples[index], channelName(config.tevSwapTable[stage.tevSwapTex].alpha));
        case GX_CA_RASA:
            if (stage.channelId == GX_COLOR_ZERO || stage.channelId == GX_COLOR_NULL) return "";
            if (isAlphaBump(stage.channelId)) return alphaBump(stage);
            return format("ras{}.{}", color_channel(stage.channelId), channelName(config.tevSwapTable[stage.tevSwapRas].alpha));
        case GX_CA_KONST: return konstant(stage.kaSel, true);
        default: return "";
        }
    }

    // An empty argument is zero
    std::string combine(const TevOp& op, const std::string& a, const std::string& b, const std::string& c,
                               const std::string& d, const std::string& ca, const std::string& cb, bool alpha, Range dRange, Range& range) const {
        const char* zero = alpha ? "0.0" : "half3(0.0,0.0,0.0)";
        const auto orZero = [&](const std::string& s) { return s.empty() ? std::string(zero) : s; };
        std::string value;
        range = {0.f, 1.f};  // What it can be without a clamp. The inputs a, b and c always are from 0 to 1
        if (op.op == GX_TEV_ADD || op.op == GX_TEV_SUB) {
            std::string mix;
            const std::string one = alpha ? "1.0" : "half3(1.0,1.0,1.0)";
            if (c.empty()) mix = a;
            else if (variant && c == one) mix = b;
            else if (variant && a.empty() && b == one) mix = c;
            else if (a.empty() && b.empty()) mix = "";
            else if (a.empty()) mix = format("({} * {})", b, c);
            else if (b.empty()) mix = format("({0} - {0} * {1})", a, c);
            else if (a == b) mix = a;
            else mix = format("lerp({}, {}, {})", a, b, c);
            value = d;
            if (!mix.empty()) {
                if (op.op == GX_TEV_SUB) value = format("{} - {}", value.empty() ? "" : value, mix);
                else value = value.empty() ? mix : format("{} + {}", value, mix);
            }
            range = d.empty() ? Range{0.f, 0.f} : dRange;
            if (!mix.empty()) (op.op == GX_TEV_SUB ? range.low : range.high) += op.op == GX_TEV_SUB ? -1.f : 1.f;
            const float bias = op.bias == GX_TB_ADDHALF ? 0.5f : op.bias == GX_TB_SUBHALF ? -0.5f : 0.f;
            const float scale = op.scale == GX_CS_SCALE_2 ? 2.f : op.scale == GX_CS_SCALE_4 ? 4.f : op.scale == GX_CS_DIVIDE_2 ? 0.5f : 1.f;
            range = {(range.low + bias) * scale, (range.high + bias) * scale};
            if (value.empty()) value = zero;
            if (op.bias == GX_TB_ADDHALF) value += " + 0.5";
            if (op.bias == GX_TB_SUBHALF) value += " - 0.5";
            if (op.scale == GX_CS_SCALE_2) value = format("({}) * 2.0", value);
            if (op.scale == GX_CS_SCALE_4) value = format("({}) * 4.0", value);
            if (op.scale == GX_CS_DIVIDE_2) value = format("({}) * 0.5", value);
        } else {
            const char* sign = (op.op & 1) ? "==" : ">";  // The _EQ operations have odd numbers
            const std::string x = orZero(ca.empty() ? "" : ca), y = orZero(cb.empty() ? "" : cb);
            const std::string three0 = "half3(0.0,0.0,0.0)";
            const std::string u = ca.empty() ? three0 : ca, w = cb.empty() ? three0 : cb;
            std::string test;
            switch (op.op) {
            case GX_TEV_COMP_R8_GT: case GX_TEV_COMP_R8_EQ:
                // Half a step of the 8 bits apart
                test = op.op & 1 ? format("abs({}.r - {}.r) < 0.00196", u, w) : format("{}.r - {}.r > 0.00196", u, w);
                break;
            case GX_TEV_COMP_GR16_GT: case GX_TEV_COMP_GR16_EQ:
                test = format("dot(byte3({}).rg, float2(1.0, 256.0)) {} dot(byte3({}).rg, float2(1.0, 256.0))", u, sign, w);
                break;
            case GX_TEV_COMP_BGR24_GT: case GX_TEV_COMP_BGR24_EQ:
                if (op.op == GX_TEV_COMP_BGR24_EQ) test = format("dot(abs(byte3({}) - byte3({})), float3(1.0, 1.0, 1.0)) < 0.5", u, w);
                else test = format("dot(byte3({}), float3(1.0, 256.0, 65536.0)) > dot(byte3({}), float3(1.0, 256.0, 65536.0))", u, w);
                break;
            default:  // For each component, and for alpha its own inputs
                if (alpha) {
                    test = op.op & 1 ? format("abs({} - {}) < 0.00196", orZero(a), orZero(b)) : format("{} - {} > 0.00196", orZero(a), orZero(b));
                } else {
                    value = op.op & 1 ? format("(half3(1.0,1.0,1.0) - saturate(abs({} - {}) * 510.0 - 0.5))", u, w)
                                      : format("saturate(({} - {}) * 510.0 - 0.5)", u, w);
                    value = format("{} * {}", value, orZero(c));
                }
            }
            if (value.empty()) {
                value = format("(({}) ? {} : {})", test, orZero(c), zero);
            }
            if (!d.empty()) range = {dRange.low, dRange.high + 1.f};
            if (!d.empty()) value = format("{} + {}", d, value);
        }
        if (range.wrapped()) return value;
        if (op.clamp) {
            const bool positive = range.low >= 0.f, small = range.high <= 1.f;
            range = {0.f, 1.f};
            if (variant && positive) return format("min({}, 1.0)", value);
            if (variant && small) return format("max({}, 0.0)", value);
            return format("saturate({})", value);
        }
        if (range.low >= -4.f && range.high <= 4.f) return value;
        range = {-4.f, 4.f};
        return format("clamp({}, -4.0, 4.0)", value);
    }

    std::string samples[16];

    void textures() {
        std::string& out = fragment;
        for (int i = 0; i < 8; i++) {
            if (info.sampledTexCoords.test(i)) {
                out += config.tcgs[i].type == GX_TG_MTX3x4 ? format("  float2 uv{0} = iTex{0}.xy / iTex{0}.z;\n", i)
                                                           : format("  float2 uv{0} = iTex{0};\n", i);
            }
        }
        for (int i = 0; i < 4; i++) {
            if (!info.usedIndStages.test(i)) {
                continue;
            }
            const auto& stage = config.indStages[i];
            const int coord = underlying(stage.texCoordId), map = underlying(stage.texMapId);
            out += format("  float3 ind{0} = 255.0 * tex2D(t{1}, uv{2} * ({3}.xy * float2({4}, {5}) * {6}.zw)).abg;\n", i, map, coord,
                          f(Uni::TexScale, coord), 1.f / (1 << underlying(stage.scaleS)), 1.f / (1 << underlying(stage.scaleT)),
                          f(Uni::TexSize, map));
        }
        if (info.usedIndStages.any()) {
            out += "  float2 tcoord = float2(0.0, 0.0);\n";
        }
        // As in copyLater, minus about 4 percent of the distance
        if (behind()) out += "  float own = min(log2(iFar) * 0.1 - 0.5, 1.0) - 0.006;\n";
        unsigned straight = 0;  // Coordinates at which the copy has been read without the waves
        absl::flat_hash_map<uint32_t, int> known;  // The same sample again
        uint64_t coordNow = 0;  // Where tcoord comes from
        std::array<uint64_t, 16> moved{};  // And the samples taken there
        for (uint32_t i = 0; i < config.tevStageCount; i++) {
            const auto& stage = config.tevStages[i];
            const bool indirect = stage.indTexMtxId != GX_ITM_OFF;
            const bool wraps = stage.indTexWrapS != GX_ITW_OFF || stage.indTexWrapT != GX_ITW_OFF;
            const bool sampled = usesTexture(stage);
            const bool hasBase = stage.texCoordId != GX_TEXCOORD_NULL && stage.texMapId != GX_TEXMAP_NULL;
            const int coord = underlying(stage.texCoordId), map = underlying(stage.texMapId);
            std::string uv;
            bool movedHere = false;
            if (info.usedIndStages.any() && (indirect || wraps || stage.indTexAddPrev)) {
                const uint64_t from = stage.indTexAddPrev ? 0 :
                    1 | uint64_t(coord & 255) << 8 | uint64_t(underlying(stage.indTexStage)) << 16 | uint64_t(underlying(stage.indTexFormat)) << 20 |
                    uint64_t(underlying(stage.indTexBiasSel)) << 24 | uint64_t(underlying(stage.indTexMtxId)) << 32 |
                    uint64_t(underlying(stage.indTexWrapS)) << 40 | uint64_t(underlying(stage.indTexWrapT)) << 44 | uint64_t(hasBase) << 48;
                if (from != 0 && from == coordNow) {  // The position is there already, and maybe the sample
                    if (!sampled) continue;
                    const uint64_t key = from | uint64_t(map + 1) << 52;
                    const auto same = std::find(moved.begin(), moved.begin() + i, key);
                    if (same != moved.begin() + i) {
                        samples[i] = samples[same - moved.begin()];
                        continue;
                    }
                }
                coordNow = from;
                if (sampled && from != 0) moved[i] = from | uint64_t(map + 1) << 52;
                std::string offset, direct;  // The second one for the case that only this sample uses it. Factors from outside go together
                if (indirect && stage.indTexStage < config.numIndStages) {
                    const int s = underlying(stage.indTexStage);
                    out += stage.indTexFormat == GX_ITF_8
                               ? format("  float3 ic{} = ind{};\n", i, s)
                               : format("  float3 ic{} = floor(ind{} / {:.1f});\n", i, s,
                                        stage.indTexFormat == GX_ITF_5 ? 8.f : stage.indTexFormat == GX_ITF_4 ? 16.f : 32.f);
                    if (stage.indTexBiasSel != GX_ITB_NONE) {
                        const char* bias = stage.indTexFormat == GX_ITF_8 ? "-128.0" : "1.0";
                        const int sel = stage.indTexBiasSel;  // Bits: S, T, U
                        out += format("  ic{} += float3({}, {}, {});\n", i, sel & 1 ? bias : "0.0", sel & 2 ? bias : "0.0",
                                      sel & 4 ? bias : "0.0");
                    }
                    if (stage.indTexMtxId >= GX_ITM_0 && stage.indTexMtxId <= GX_ITM_2) {
                        const int m = stage.indTexMtxId - GX_ITM_0;
                        const auto c0 = f(Uni::IndMtx, m, 2), c1 = f(Uni::IndMtx, m, 2, 1);
                        offset = format("float2(dot(float3({0}.xz, {1}.x), ic{2}), dot(float3({0}.yw, {1}.y), ic{2})) * {1}.z", c0, c1, i);
                        if (hasBase && sampled && !wraps && !stage.indTexAddPrev) {
                            const auto size = f(Uni::TexSize, map);
                            const auto part = [&](const char* column, char c) {
                                return format("ind{0}.{1} * ({2} * ({3}.z * {4}.zw))", s, c, column[0] == '2' ? c1 + ".xy" : c0 + column, c1, size);
                            };
                            if (stage.indTexFormat == GX_ITF_8) {
                                direct = format("uv{} * ({}.xy * {}.zw) + {} + {} + {}", coord, f(Uni::TexScale, coord), size, part(".xy", 'x'),
                                                part(".zw", 'y'), part("2", 'z'));
                                const int sel = stage.indTexBiasSel;
                                if (sel != GX_ITB_NONE) {
                                    std::string sum;
                                    if (sel & 1) sum = c0 + ".xy";
                                    if (sel & 2) sum += (sum.empty() ? "" : " + ") + c0 + ".zw";
                                    if (sel & 4) sum += (sum.empty() ? "" : " + ") + c1 + ".xy";
                                    direct += format(" - ({}) * (128.0 * {}.z * {}.zw)", sum, c1, size);
                                }
                            }
                        }
                    } else if (hasBase) {
                        const bool t = stage.indTexMtxId >= GX_ITM_T0;
                        const int m = stage.indTexMtxId - (t ? GX_ITM_T0 : GX_ITM_S0);
                        offset = format("uv{0} * {1}.xy * ic{2}.{3} * {4}.z / 256.0", coord, f(Uni::TexScale, coord), i, t ? "y" : "x",
                                        f(Uni::IndMtx, m, 2, 1));
                    }
                }
                std::string base;
                if (hasBase) {
                    out += format("  float2 tx{0} = uv{1} * {2}.xy;\n", i, coord, f(Uni::TexScale, coord));
                    base = format("tx{}", i);
                    if (wraps) {
                        const auto wrap = [&](GXIndTexWrap w, char c) -> std::string {
                            if (w == GX_ITW_OFF) return format("{}.{}", base, c);
                            if (w == GX_ITW_0) return "0.0";
                            const float n = 512 >> underlying(w);  // GX_ITW_256 is 1
                            return format("fmod({}.{}, {:.1f})", base, c, n);
                        };
                        base = format("float2({}, {})", wrap(stage.indTexWrapS, 'x'), wrap(stage.indTexWrapT, 'y'));
                    }
                }
                std::string sum = base.empty() ? offset : offset.empty() ? base : format("{} + {}", base, offset);
                if (!sum.empty()) {
                    out += format("  tcoord {}= {};\n", stage.indTexAddPrev ? "+" : "", sum);
                    if (sampled) {
                        uv = !direct.empty() ? direct : format("tcoord * {}.zw", f(Uni::TexSize, map));
                    }
                }
            }
            if (!sampled) {
                continue;
            }
            samples[i] = format("s{}", i);
            movedHere = !uv.empty();
            if (uv.empty()) {
                const auto [it, isNew] = known.try_emplace(map | coord << 8, i);
                if (!isNew) {
                    samples[i] = format("s{}", it->second);
                    continue;
                }
                uv = format("uv{}", coord);
                if (config.tcgs[coord].type == GX_TG_MTX3x4) {  // The GPU divides while it reads
                    out += format("  half4 s{} = tex2Dproj(t{}, iTex{});\n", i, map, coord);
                    continue;
                }
            }
            out += format("  half4 s{} = tex2D(t{}, {});\n", i, map, uv);
            if (behind() && movedHere && hasBase && map == behindMap()) {
                if (!(straight & (1u << coord))) {
                    straight |= 1u << coord;
                    out += config.tcgs[coord].type == GX_TG_MTX3x4 ? format("  half4 straight{0} = tex2Dproj(t{1}, iTex{0});\n", coord, map)
                                                                   : format("  half4 straight{0} = tex2D(t{1}, uv{0});\n", coord, map);
                }
                out += format("  s{0} = half4(float(s{0}.a) < own ? straight{1}.rgb : s{0}.rgb, 1.0);\n", i, coord);
            }
        }
    }

    static std::string compare(GXCompare comp, unsigned ref) {  // "true" and "false" are constant
        const char* sign = nullptr;
        switch (comp) {
        case GX_NEVER: return "false";
        case GX_ALWAYS: return "true";
        // Without rounding the value to the 8 bits it has on the original
        case GX_LESS: return ref == 0 ? "false" : format("(result.a < {:.6f})", (ref - 0.5) / 255.0);
        case GX_LEQUAL: return ref == 255 ? "true" : format("(result.a < {:.6f})", (ref + 0.5) / 255.0);
        case GX_GEQUAL: return ref == 0 ? "true" : format("(result.a >= {:.6f})", (ref - 0.5) / 255.0);
        case GX_GREATER: return ref == 255 ? "false" : format("(result.a >= {:.6f})", (ref + 0.5) / 255.0);
        case GX_EQUAL: sign = "=="; break;
        case GX_NEQUAL: sign = "!="; break;
        }
        return format("(alpha {} {}.0)", sign, ref);
    }

    std::string alphaTest() {
        const auto& ac = config.alphaCompare;
        const std::string x = compare(ac.comp0, ac.ref0 & 255), y = compare(ac.comp1, ac.ref1 & 255);
        const bool xc = x == "true" || x == "false", yc = y == "true" || y == "false";
        const bool xt = x == "true", yt = y == "true";
        const auto negate = [](const std::string& s) { return format("(!{})", s); };
        const auto fixed = [](bool b) { return std::string(b ? "true" : "false"); };
        switch (ac.op) {
        case GX_AOP_AND:
            if (xc) return xt ? y : "false";
            if (yc) return yt ? x : "false";
            if (x == y) return x;
            return format("({} && {})", x, y);
        case GX_AOP_OR:
            if (xc) return xt ? "true" : y;
            if (yc) return yt ? "true" : x;
            if (x == y) return x;
            return format("({} || {})", x, y);
        case GX_AOP_XOR:
            if (xc && yc) return fixed(xt != yt);
            if (xc) return xt ? negate(y) : y;
            if (yc) return yt ? negate(x) : x;
            return format("(({0} && !{1}) || (!{0} && {1}))", x, y);
        default:
            if (xc && yc) return fixed(xt == yt);
            if (xc) return xt ? y : negate(y);
            if (yc) return yt ? x : negate(x);
            return format("(({0} && {1}) || (!{0} && !{1}))", x, y);
        }
    }

    void fragmentStage() {
        static const char* const names[] = {"prev", "c0", "c1", "c2"};
        for (int i = 0; i < 2; i++) {
            if (info.sampledColorChannels.test(i)) fragment += format("  half4 ras{0} = iClr{0};\n", i);
        }
        textures();
        std::string body;
        for (uint32_t i = 0; i < config.tevStageCount; i++) {
            const auto& s = config.tevStages[i];
            const auto ca = colorArg(s.colorPass.a, i, s, false), cb = colorArg(s.colorPass.b, i, s, false);
            // Alpha reads the registers as they were before the color was written
            const bool ownColor = s.colorPass.d <= GX_CC_A2, ownAlpha = s.alphaPass.d <= GX_CA_A2;
            const int colorReg = ownColor ? s.colorPass.d / 2 : 0;
            const auto constant = [&](int reg, bool isAlpha) {
                const Known known = variant ? use(Uni::TevReg, reg, isAlpha) : Anything;
                return known == Zero ? Range{0.f, 0.f} : known == One ? Range{1.f, 1.f} : known == Unit ? Range{0.f, 1.f} : Range{-4.f, 4.f};
            };
            const auto konst = [](int sel) { return sel <= GX_TEV_KCSEL_1_8 ? Range{(8 - sel) / 8.f, (8 - sel) / 8.f} : Range{0.f, 1.f}; };
            const Range colorD = !ownColor ? s.colorPass.d == GX_CC_KONST ? konst(s.kcSel) : Range{0.f, 1.f}
                                 : s.colorPass.d & 1 ? alphaWritten[colorReg] ? alphaRange[colorReg] : constant(colorReg, true)
                                                     : colorWritten[colorReg] ? colorRange[colorReg] : constant(colorReg, false);
            const Range alphaD = !ownAlpha ? s.alphaPass.d == GX_CA_KONST ? konst(s.kaSel) : Range{0.f, 1.f}
                                           : alphaWritten[s.alphaPass.d] ? alphaRange[s.alphaPass.d] : constant(s.alphaPass.d, true);
            Range newColor, newAlpha;
            const auto color = combine(s.colorOp, ca, cb, colorArg(s.colorPass.c, i, s, false), colorArg(s.colorPass.d, i, s, true),
                                       ca, cb, false, colorD, newColor);
            const auto alpha = combine(s.alphaOp, alphaArg(s.alphaPass.a, i, s, false), alphaArg(s.alphaPass.b, i, s, false),
                                       alphaArg(s.alphaPass.c, i, s, false), alphaArg(s.alphaPass.d, i, s, true), ca, cb, true, alphaD, newAlpha);
            const bool compares = s.alphaOp.op >= GX_TEV_COMP_R8_GT;  // Its inputs can be the color that is written now
            if (compares) {
                body += format("  {{ half al = {};\n", alpha);
            }
            body += format("  {}.rgb = {};\n", names[s.colorOp.outReg], color);
            body += compares ? format("  {}.a = al; }}\n", names[s.alphaOp.outReg]) : format("  {}.a = {};\n", names[s.alphaOp.outReg], alpha);
            colorWritten[s.colorOp.outReg] = true;
            colorRange[s.colorOp.outReg] = newColor;
            alphaWritten[s.alphaOp.outReg] = true;
            alphaRange[s.alphaOp.outReg] = newAlpha;
        }
        fragment += "  half4 prev, c0, c1, c2;\n" + body;
        std::string rgb = "half3(0.0,0.0,0.0)", a = "0.0";
        if (config.tevStageCount != 0) {
            const auto& last = config.tevStages[config.tevStageCount - 1];
            rgb = registerValue(last.colorOp.outReg, false, false);
            a = registerValue(last.alphaOp.outReg, true, false);
        }
        fragment += format("  half4 result = half4({}, {});\n", rgb, a);
        if (config.alphaCompare) {
            const std::string pass = alphaTest();
            if (pass == "false") {
                fragment += "  discard;\n";
            } else if (pass != "true") {
                if (pass.find("(alpha ") != std::string::npos) fragment += "  float alpha = floor(result.a * 255.0 + 0.5);\n";
                fragment += format("  if (!{}) discard;\n", pass);
            }
        }
        if (config.fogType != GX_FOG_NONE) {
            const auto fog = f(Uni::FogColor, 0);
            fragment += "  half fog = saturate(iFog);\n";
            switch (config.fogType & 7) {
            case 4: fragment += "  fog = 1.0 - exp2(-8.0 * fog);\n"; break;
            case 5: fragment += "  fog = 1.0 - exp2(-8.0 * fog * fog);\n"; break;
            case 6: fragment += "  fog = exp2(-8.0 * (1.0 - fog));\n"; break;
            case 7: fragment += "  fog = 1.0 - fog; fog = exp2(-8.0 * fog * fog);\n"; break;
            }
            fragment += format("  result.rgb = lerp(result.rgb, half3({}.rgb), fog);\n", fog);
        }
        if (replaceAlpha) {
            fragment += format("  result.a = {}.x;\n", f(Uni::DstAlpha, 0));
        }

        const char* const functions =
            // What stays of a value outside of 0 to 255 in the 8 bits of an input
            "half wrap1(half x) { float y = floor(float(x) * 255.0 + 0.5); return half((y - floor(y / 256.0) * 256.0) / 255.0); }\n"
            "half3 wrap3(half3 x) { float3 y = floor(float3(x) * 255.0 + 0.5); return half3((y - floor(y / 256.0) * 256.0) / 255.0); }\n"
            "float byte1(half x) { return floor(float(x) * 255.0 + 0.5); }\n"
            "float3 byte3(half3 x) { return floor(float3(x) * 255.0 + 0.5); }\n";
        glslFragment = GlslPrelude;
        if (fs.size) glslFragment += format("layout(push_constant) uniform Uniforms {{ vec4 f[{}]; }};\n", fs.size);
        for (int i = 0; i < 8; i++) {
            if (info.sampledTextures.test(i)) glslFragment += format("layout(binding = {0}) uniform sampler2D t{0};\n", i);
        }
        glslFragment += between("in", "i");
        glslFragment += format("layout(location = 0) out vec4 oColor;\n{}void main() {{\n{}  oColor = result;\n}}\n", functions, fragment);
    }
};

struct Key {
    uint64_t low, high;
    bool operator==(const Key&) const = default;
    template <typename H>
    friend H AbslHashValue(H h, const Key& k) {
        return H::combine(std::move(h), k.low, k.high);
    }
};
absl::flat_hash_map<Key, std::unique_ptr<Program>> programs;

// Removes what makes no difference for the shaders
ShaderConfig canonical(const ShaderConfig& source, const ShaderInfo& info) {
    ShaderConfig c = source;
    c.vtxStride = 0;
    c.fogRangeEnabled = 0;
    for (size_t i = c.tevStageCount; i < c.tevStages.size(); i++) c.tevStages[i] = {};
    for (size_t i = c.numIndStages; i < c.indStages.size(); i++) c.indStages[i] = {};
    for (size_t i = 0; i < c.attrs.size(); i++) {
        const auto old = c.attrs[i];
        c.attrs[i] = {};
        if (old.attrType != GX_NONE) {
            c.attrs[i].attrType = GX_DIRECT;
            c.attrs[i].cnt = i == GX_VA_NRM ? old.cnt : 1;
        }
    }
    for (int i = 0; i < 8; i++) {
        if (!info.sampledTexCoords.test(i)) c.tcgs[i] = {};
    }
    for (int i = 0; i < 2; i++) {
        if (!info.sampledColorChannels.test(i)) c.colorChannels[i] = c.colorChannels[i + 2] = {};
    }
    return c;
}

// --- Compiling -----------------------------------------------------------------------------------------------------
// vita-shaderc translates all shaders: tools/vsc.py does it on the PC and writes vsc.bin. What is missing there is translated
// by the same compiler on the Vita, which is linked in and searches less for short programs, and goes into the file
// vsc_missing.bin for the PC.
// A shader takes up to a second and a half, mostly a quarter, and the very first one two more. This runs in a thread of its
// own; what needs a new shader is not drawn until then. All results go into one file, which is read at the start.

struct Record {
    uint64_t hash;
    uint32_t size, magic;
};
constexpr uint32_t RecordMagic = 0x31534b44 + GeneratorVersion;
#define SHADER_FILE DATA_DIR "/vsc_vita.bin"

absl::flat_hash_map<uint64_t, std::vector<uint8_t>> binaries;
absl::flat_hash_map<uint64_t, GLuint> stages;

struct Job {
    GLenum type;
    uint64_t hash;
    std::string source;
    std::vector<uint8_t> binary;
    bool later = false;  // The picture is right without it
};
std::vector<std::unique_ptr<Job>> jobs, finished;  // Guarded by the lock
absl::flat_hash_set<uint64_t> requested;
struct Pending {
    Program* program;
    uint64_t vertex, fragment;
};
std::vector<Pending> pending;
struct PendingVariant {
    Program* program;
    uint64_t known, fragment;
};
std::vector<PendingVariant> pendingVariants;
SceKernelLwMutexWork jobLock __attribute__((aligned(8))), compilerLock __attribute__((aligned(8)));
SceUID jobSema = -1;

struct Locked {
    SceKernelLwMutexWork* work;
    explicit Locked(SceKernelLwMutexWork& w) : work(&w) { sceKernelLockLwMutex(work, 1, nullptr); }
    ~Locked() { sceKernelUnlockLwMutex(work, 1); }
};

#define VSC_FILE "vsc.bin"
#define MISSING_FILE DATA_DIR "/vsc_missing.bin"
absl::flat_hash_set<uint64_t> missing;

void readBinaries(const char* path, absl::flat_hash_map<uint64_t, std::vector<uint8_t>>& binaries) {
    const SceUID file = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (file < 0) {
        return;
    }
    Record record;
    while (sceIoRead(file, &record, sizeof(record)) == sizeof(record) && record.magic == RecordMagic && record.size < 1024 * 1024) {
        std::vector<uint8_t> data(record.size);
        if (sceIoRead(file, data.data(), record.size) != static_cast<int>(record.size)) {
            break;
        }
        binaries[record.hash] = std::move(data);
    }
    sceIoClose(file);
}

void append(SceUID file, uint64_t hash, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> all(sizeof(Record) + data.size());
    const Record record{hash, static_cast<uint32_t>(data.size()), RecordMagic};
    memcpy(all.data(), &record, sizeof(record));
    memcpy(all.data() + sizeof(record), data.data(), data.size());
    sceIoWrite(file, all.data(), all.size());
}

// `half` becomes mediump, and its conversions functions with a mediump result, as in tools/vsc.py
std::string mediumPrecision(const std::string& source) {
    static const char functions[] =
        "#version 450\nprecision highp float;\nprecision highp int;\n"
        "mediump float toHalf(float x) { return x; }\n"
        "mediump vec2 toHalf2(vec2 x) { return x; }\n"
        "mediump vec2 toHalf2(float x) { return vec2(x); }\n"
        "mediump vec2 toHalf2(float x, float y) { return vec2(x, y); }\n"
        "mediump vec3 toHalf3(vec3 x) { return x; }\n"
        "mediump vec3 toHalf3(float x) { return vec3(x); }\n"
        "mediump vec3 toHalf3(float x, float y, float z) { return vec3(x, y, z); }\n"
        "mediump vec3 toHalf3(vec2 x, float y) { return vec3(x, y); }\n"
        "mediump vec4 toHalf4(vec4 x) { return x; }\n"
        "mediump vec4 toHalf4(float x) { return vec4(x); }\n"
        "mediump vec4 toHalf4(vec3 x, float y) { return vec4(x, y); }\n"
        "mediump vec4 toHalf4(float x, float y, float z, float w) { return vec4(x, y, z, w); }\n";
    std::string out = functions;
    const auto word = [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    const auto at = [&](size_t i) { return i < source.size() ? source[i] : '\0'; };
    for (size_t i = source.find('\n') + 1; i < source.size();) {
        if (at(i) == '#' && source.compare(i, 12, "#define half") == 0) {
            i = source.find('\n', i) + 1;
        } else if (source.compare(i, 17, "uniform sampler2D") == 0) {
            out += "uniform mediump sampler2D";
            i += 17;
        } else if (source.compare(i, 4, "half") == 0 && (i == 0 || !word(at(i - 1)))) {
            size_t end = i + 4;
            const char size = isdigit(static_cast<unsigned char>(at(end))) ? at(end++) : 0;
            if (word(at(end))) {
                out += source[i++];
                continue;
            }
            size_t next = end;
            while (isspace(static_cast<unsigned char>(at(next)))) next++;
            if (at(next) == '(') {
                out += "toHalf";
                if (size) out += size;
            } else {
                out += size ? "mediump vec" : "mediump float";
                if (size) out += size;
            }
            i = end;
        } else {
            out += source[i++];
        }
    }
    return out;
}

// On any thread. Empty if the compiler refuses the shader
std::vector<uint8_t> compile(GLenum type, uint64_t hash, const std::string& source) {
    Locked lock(compilerLock);
    const uint64_t start = micros();
    const bool fragment = type == GL_CG_FRAGMENT_SHADER_EXT;
    const bool depths = source.find("highp sampler2D") != std::string::npos;
    std::vector<uint8_t> data;
    size_t size = 0;
    char message[512];
    void* program = vsc_compile(fragment ? mediumPrecision(source).c_str() : source.c_str(),
                                (fragment ? VSC_FRAGMENT : 0) | (depths ? VSC_NO_HALF : 0), &size, message, sizeof(message));
    if (!program) {
        Log.error("the compiler refuses a shader: {}\n{}", message, source);
        return data;
    }
    data.resize(5 + size);  // vitaGL has 5 bytes before it: no matrices, no blocks
    memcpy(data.data() + 5, program, size);
    free(program);
    const SceUID file = options.vsc == 2 ? -1 : sceIoOpen(SHADER_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (file >= 0) {
        append(file, hash, data);
        sceIoClose(file);
    }
    Log.debug("compiled a {} shader in {} ms, {:016x}", fragment ? "fragment" : "vertex", (micros() - start) / 1000, hash);
    return data;
}

int compilerThread(SceSize, void*) {
    for (;;) {
        sceKernelWaitSema(jobSema, 1, nullptr);
        std::unique_ptr<Job> job;
        {
            Locked lock(jobLock);
            auto next = std::ranges::find_if(jobs, [](const auto& j) { return !j->later; });
            if (next == jobs.end()) next = jobs.begin();
            job = std::move(*next);
            jobs.erase(next);
        }
        job->binary = compile(job->type, job->hash, job->source);
        Locked lock(jobLock);
        finished.push_back(std::move(job));
    }
    return 0;
}

uint64_t glslHash(GLenum type, const std::string& source) {
    return XXH3_64bits_withSeed(source.data(), source.size(), 100 + (type == GL_CG_VERTEX_SHADER_EXT));
}

void noteMissing(GLenum type, uint64_t hash, const std::string& source) {
    if (binaries.contains(hash) || !missing.insert(hash).second) {
        return;
    }
    const SceUID file = sceIoOpen(MISSING_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (file >= 0) {
        // The magic number tells the stage
        const Record record{hash, static_cast<uint32_t>(source.size()), type == GL_CG_VERTEX_SHADER_EXT ? 0x54524556u : 0x47415246u};
        std::string all(reinterpret_cast<const char*>(&record), sizeof(record));
        all += source;
        sceIoWrite(file, all.data(), all.size());
        sceIoClose(file);
    }
}

// The compiler has tried it and failed
bool refused(uint64_t hash) {
    const auto it = binaries.find(hash);
    return it != binaries.end() && it->second.empty();
}

// The shader if it is ready. 0: a thread is at work on it, or it does not compile.
GLuint findStage(GLenum type, const std::string& source, uint64_t hash, bool wait, bool later = false) {
    if (const auto it = stages.find(hash); it != stages.end()) {
        return it->second;
    }
    auto it = binaries.find(hash);
    if (it == binaries.end()) {
        if (!wait) {
            if (requested.insert(hash).second) {
                frameStats.shaderBuilds++;
                Locked lock(jobLock);
                jobs.push_back(std::make_unique<Job>(Job{type, hash, source, {}, later}));
                sceKernelSignalSema(jobSema, 1);
            }
            return 0;
        }
        frameStats.shaderBuilds++;
        Timed time(Part::Shaders);
        it = binaries.emplace(hash, compile(type, hash, source)).first;
    }
    GLuint shader = 0;
    if (!it->second.empty()) {
        shader = glCreateShader(type);
        glShaderBinary(1, &shader, 0, it->second.data(), it->second.size());
    }
    return stages[hash] = shader;
}

GLuint linkProgram(GLuint vs, GLuint fs, const char* name) {
    const GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    GLint status = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status) {
        Log.error("{}: link failed", name);
        return 0;
    }
    glUseProgram(program);
    for (int i = 0; i < 8; i++) {
        const char sampler[] = {'t', static_cast<char>('0' + i), 0};
        const GLint location = glGetUniformLocation(program, sampler);
        if (location != -1) {
            glUniform1i(location, i);
        }
    }
    return program;
}
}  // namespace

uint32_t layoutOf(const ShaderConfig& config) {
    uint32_t layout = 0;
    const auto has = [&](int attr) { return config.attrs[attr].attrType != GX_NONE; };
    if (has(GX_VA_PNMTXIDX) || has(GX_VA_TEX0MTXIDX) || has(GX_VA_TEX1MTXIDX) || has(GX_VA_TEX2MTXIDX)) layout |= LayoutIndex0;
    if (has(GX_VA_TEX3MTXIDX) || has(GX_VA_TEX4MTXIDX) || has(GX_VA_TEX5MTXIDX) || has(GX_VA_TEX6MTXIDX)) layout |= LayoutIndex1;
    if (has(GX_VA_NRM)) {
        layout |= LayoutNormal;
        if (config.attrs[GX_VA_NRM].cnt == 9) layout |= LayoutNbt;
    }
    for (int i = 0; i < 2; i++) {
        if (has(GX_VA_CLR0 + i)) layout |= LayoutColor0 << i;
    }
    for (int i = 0; i < 8; i++) {
        if (has(GX_VA_TEX0 + i)) layout |= LayoutTex0 << i;
    }
    if (config.lineMode != 0) layout |= LayoutLine;
    return layout;
}

uint32_t layoutStride(uint32_t layout) {
    uint32_t size = 12;
    if (layout & LayoutIndex0) size += 4;
    if (layout & LayoutIndex1) size += 4;
    if (layout & LayoutNormal) size += 8;
    if (layout & LayoutNbt) size += 16;
    if (layout & LayoutColor0) size += 4;
    if (layout & LayoutColor1) size += 4;
    size += 8 * __builtin_popcount((layout >> 6) & 0xff);
    if (layout & LayoutLine) size += 20;
    return size;
}

static void setLayout(GLuint program, uint32_t layout) {
    std::vector<vglVertexField> fields;
    uint16_t at = 0;
    const auto add = [&](const char* name, SceGxmAttributeFormat format, int count, int size) {
        fields.push_back({name, static_cast<uint8_t>(format), static_cast<uint8_t>(count), at});
        at += size;
    };
    add("aPos", SCE_GXM_ATTRIBUTE_FORMAT_F32, 3, 12);
    if (layout & LayoutIndex0) add("aIdx0", SCE_GXM_ATTRIBUTE_FORMAT_U8, 4, 4);
    if (layout & LayoutIndex1) add("aIdx1", SCE_GXM_ATTRIBUTE_FORMAT_U8, 4, 4);
    if (layout & LayoutNormal) add("aNrm", SCE_GXM_ATTRIBUTE_FORMAT_S16N, 4, 8);
    if (layout & LayoutNbt) {
        add("aBin", SCE_GXM_ATTRIBUTE_FORMAT_S16N, 4, 8);
        add("aTan", SCE_GXM_ATTRIBUTE_FORMAT_S16N, 4, 8);
    }
    static const char* const colors[] = {"aClr0", "aClr1"};
    static const char* const coords[] = {"aTex0", "aTex1", "aTex2", "aTex3", "aTex4", "aTex5", "aTex6", "aTex7"};
    for (int i = 0; i < 2; i++) {
        if (layout & (LayoutColor0 << i)) add(colors[i], SCE_GXM_ATTRIBUTE_FORMAT_U8N, 4, 4);
    }
    for (int i = 0; i < 8; i++) {
        if (layout & (LayoutTex0 << i)) add(coords[i], SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, 8);
    }
    if (layout & LayoutLine) {
        add("aEnd", SCE_GXM_ATTRIBUTE_FORMAT_F32, 3, 12);
        add("aCorner", SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, 8);
    }
    static const vglVertexField copies[] = {{"aCopy0", SCE_GXM_ATTRIBUTE_FORMAT_F32, 4, 0},
                                            {"aCopy1", SCE_GXM_ATTRIBUTE_FORMAT_F32, 4, 16},
                                            {"aCopy2", SCE_GXM_ATTRIBUTE_FORMAT_F32, 4, 32},
                                            {"aCopyClr", SCE_GXM_ATTRIBUTE_FORMAT_U8N, 4, 48}};
    if (!vglProgramVertexLayoutInstanced(program, fields.data(), fields.size(), at, copies, layout & LayoutCopies ? 4 : 0,
                                         sizeof(LeafCopy))) {
        Log.error("vertex layout {:x} refused", layout);
    }
}

GLuint screenProgram(const char* functions, const char* body, int size, int samplers, bool depths, const char* name) {
    const std::string vertexBody = "  oPos = float4(aPos, 1.0);\n  oTex = aTex0;\n";
    std::string vertex = GlslPrelude;
    vertex += "layout(location = 0) in vec3 aPos;\nlayout(location = 1) in vec2 aTex0;\nlayout(location = 0) out vec2 oTex;\n"
              "out gl_PerVertex { vec4 gl_Position; };\n#define oPos gl_Position\nvoid main() {\n" + vertexBody + "}\n";
    // Depths need 32 bits: tools/vsc.py translates what has a highp sampler with --no-half
    std::string fragment = GlslPrelude;
    fragment += "#define depth(at) texture(t0, at).x\n";
    if (size) {
        fragment += format("layout(push_constant) uniform Uniforms {{ vec4 f[{}]; }};\n", size);
    }
    for (int i = 0; i < samplers; i++) {
        fragment += format("layout(binding = {0}) uniform {1}sampler2D t{0};\n", i, depths ? "highp " : "");
    }
    fragment += format("layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 oColor;\n{}void main() {{\n  float4 result;\n{}  oColor = result;\n}}\n",
                       functions, body);
    const auto stage = [](GLenum type, const std::string& glsl) {
        const uint64_t hash = glslHash(type, glsl);
        noteMissing(type, hash, glsl);
        return findStage(type, glsl, hash, true);
    };
    const GLuint vs = stage(GL_CG_VERTEX_SHADER_EXT, vertex), fs = stage(GL_CG_FRAGMENT_SHADER_EXT, fragment);
    const GLuint program = vs && fs ? linkProgram(vs, fs, name) : 0;
    const vglVertexField fields[] = {{"aPos", SCE_GXM_ATTRIBUTE_FORMAT_F32, 3, 0}, {"aTex0", SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, 12}};
    if (program && !vglProgramVertexLayout(program, fields, 2, 20)) {
        Log.error("{}: vertex layout refused", name);
        return 0;
    }
    return program;
}

void initShaders() {
    sceKernelCreateLwMutex(&jobLock, "shader_jobs", 0, 0, nullptr);
    sceKernelCreateLwMutex(&compilerLock, "shader_compiler", 0, 0, nullptr);
    jobSema = sceKernelCreateSema("shader_jobs", 0, 0, 0x7fffffff, nullptr);
    sceIoRemove(DATA_DIR "/shaders.bin");  // Of older versions, by another compiler
    readBinaries(SHADER_FILE, binaries);
    absl::flat_hash_map<uint64_t, std::vector<uint8_t>> ours;
    readBinaries("app0:" VSC_FILE, ours);
    readBinaries(DATA_DIR "/" VSC_FILE, ours);
    Log.info("{} shaders from the PC, {} compiled here", ours.size(), binaries.size());
    // Without what a crash may have left at the end
    if (const SceUID file = sceIoOpen(SHADER_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777); file >= 0) {
        for (const auto& [hash, data] : binaries) append(file, hash, data);
        sceIoClose(file);
    }
    if (options.vsc == 2) {
        binaries.clear();
    } else {
        for (auto& [hash, data] : ours) binaries[hash] = std::move(data);
    }
    const SceUID thread = sceKernelCreateThread("shaders", compilerThread, 185, 512 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    sceKernelStartThread(thread, 0, nullptr);
}

static void complete(Program& program, GLuint vs, GLuint fs) {
    program.id = linkProgram(vs, fs, "gx");
    program.usable = program.id != 0;
    if (program.usable) {
        setLayout(program.id, program.layout);
    }
}

bool finishShaders() {
    if (pending.empty() && pendingVariants.empty()) {
        return false;
    }
    {
        Locked lock(jobLock);
        for (auto& job : finished) binaries.try_emplace(job->hash, std::move(job->binary));
        finished.clear();
    }
    bool any = false;
    static const std::string none;
    std::erase_if(pending, [&](const Pending& p) {
        if (!binaries.contains(p.vertex) || !binaries.contains(p.fragment)) {
            return false;
        }
        const GLuint vs = findStage(GL_CG_VERTEX_SHADER_EXT, none, p.vertex, false);
        const GLuint fs = findStage(GL_CG_FRAGMENT_SHADER_EXT, none, p.fragment, false);
        if (vs && fs) {
            complete(*p.program, vs, fs);
            any = true;
        }
        return true;
    });
    std::erase_if(pendingVariants, [&](const PendingVariant& p) {
        if (!binaries.contains(p.fragment)) {
            return false;
        }
        if (!refused(p.fragment)) {
            // findVariant makes it when it is needed again
            std::erase_if(p.program->variants, [&](const auto& v) { return v.first == p.known && !v.second; });
            any = true;
        }
        return true;
    });
    return any;
}

// The states of the last draws, so that most draws need no closer look
struct Recent {
    uint32_t a = 0, b = 0;
    const Program* program = nullptr;
};
constexpr size_t RecentCount = 1024;
Recent recents[RecentCount];

// Two independent hashes of what is in use, together 64 bits
struct FastHash {
    uint32_t a, b = 0x2545f491;

    template <typename T>
    void add(const T& value) {
        static_assert(sizeof(T) % 4 == 0);
        const auto* p = reinterpret_cast<const char*>(&value);
        for (size_t i = 0; i < sizeof(T); i += 4) {
            uint32_t word;
            memcpy(&word, p + i, 4);
            a = (std::rotl(a, 5) ^ word) * 0x9e3779b1u;
            b = std::rotl(b + word * 0x85ebca6bu, 13);
        }
    }
};

const Program& lookUpProgram(const ShaderConfig& source, bool replaceAlpha, unsigned sameLights, bool wait);

const Program& findProgram(const ShaderConfig& source, uint32_t (&attributeHash)[2], bool replaceAlpha, unsigned sameLights, bool wait) {
    FastHash hash{(replaceAlpha ? 1u : 0u) | sameLights << 1 | source.tevStageCount << 8 | source.numIndStages << 16};
    hash.add(source.fogType | source.vtxStride << 8 | source.lineMode << 16 | source.fogRangeEnabled << 24);
    if (!(attributeHash[0] | attributeHash[1])) {
        FastHash attributes{0x51ed270b};
        attributes.add(source.attrs);
        attributeHash[0] = attributes.a;
        attributeHash[1] = attributes.b;
    }
    hash.add(attributeHash);
    hash.add(source.tevSwapTable);
    for (uint32_t i = 0; i < source.tevStageCount; i++) hash.add(source.tevStages[i]);
    for (uint32_t i = 0; i < source.numIndStages; i++) hash.add(source.indStages[i]);
    hash.add(source.colorChannels);
    hash.add(source.tcgs);
    hash.add(source.alphaCompare);
    Recent& recent = recents[(hash.a ^ hash.a >> 15) % RecentCount];
    if (recent.program && recent.a == hash.a && recent.b == hash.b) {
        return *recent.program;
    }
    const Program& program = lookUpProgram(source, replaceAlpha, sameLights, wait);
    if (program.usable) {
        recent = {hash.a, hash.b, &program};
    }
    return program;
}

const Program& lookUpProgram(const ShaderConfig& source, bool replaceAlpha, unsigned sameLights, bool wait) {
    const ShaderInfo info = build_shader_info(source);
    const ShaderConfig config = canonical(source, info);
    const XXH128_hash_t hash = XXH3_128bits_withSeed(&config, sizeof(config), (replaceAlpha ? 1 : 0) | sameLights << 1);
    auto& slot = programs[Key{hash.low64, hash.high64}];
    if (!slot) {
        slot = std::make_unique<Program>();
        slot->info = info;
        slot->layout = layoutOf(config) | (sameLights & 4 ? LayoutCopies : 0);
        // The first run only finds the registers. The lights go last, because only as many as there are get written
        Generator first{config, info, replaceAlpha, sameLights, slot->layout, {slot->vertex}, {slot->fragment}};
        first.vertexStage();
        std::stable_sort(slot->vertex.begin(), slot->vertex.end(), [](const auto& a, const auto& b) { return a.kind < b.kind; });
        const uint16_t size = first.vs.size;
        for (size_t i = 0; i < slot->vertex.size(); i++) {
            slot->vertex[i].reg = i == 0 ? 0 : slot->vertex[i - 1].reg + registerCount(slot->vertex[i - 1].kind);
        }
        Generator generator{config, info, replaceAlpha, sameLights, slot->layout, {slot->vertex, size}, {slot->fragment}};
        generator.vertexStage();
        generator.fragmentStage();
        slot->vertexSize = generator.vs.size;
        slot->fragmentSize = generator.fs.size;
        slot->number = programs.size();
        slot->constants = generator.constants;
        slot->config = std::make_unique<ShaderConfig>(config);
        slot->replaceAlpha = replaceAlpha;
        slot->options = sameLights;
        for (uint32_t i = 0; i < config.tevStageCount; i++) {
            const auto& s = config.tevStages[i];
            if (s.indTexMtxId != GX_ITM_OFF && s.texCoordId != GX_TEXCOORD_NULL && usesTexture(s)) slot->movedMaps |= 1u << underlying(s.texMapId);
        }
        if (options.trace) {
            const SceUID file = sceIoOpen(DATA_DIR "/sources.txt", SCE_O_WRONLY | SCE_O_CREAT | (slot->number == 1 ? SCE_O_TRUNC : SCE_O_APPEND), 0777);
            const auto text = format("==== {}\n{}----\n{}", slot->number, generator.glslVertex, generator.glslFragment);
            sceIoWrite(file, text.data(), text.size());
            sceIoClose(file);
        }
        const uint64_t vertex = glslHash(GL_CG_VERTEX_SHADER_EXT, generator.glslVertex);
        const uint64_t fragment = glslHash(GL_CG_FRAGMENT_SHADER_EXT, generator.glslFragment);
        noteMissing(GL_CG_VERTEX_SHADER_EXT, vertex, generator.glslVertex);
        noteMissing(GL_CG_FRAGMENT_SHADER_EXT, fragment, generator.glslFragment);
        Log.debug("program {}, {:016x}", slot->number, fragment);
        slot->vertexHash = vertex;
        const GLuint vs = findStage(GL_CG_VERTEX_SHADER_EXT, generator.glslVertex, vertex, wait);
        const GLuint fs = findStage(GL_CG_FRAGMENT_SHADER_EXT, generator.glslFragment, fragment, wait);
        if (vs && fs) {
            complete(*slot, vs, fs);
        } else if (!wait) {
            pending.push_back({slot.get(), vertex, fragment});
        }
        frameStats.shaders++;
    }
    return *slot;
}

uint64_t knownConstants(const Program& program, const float (*registers)[4]) {
    uint64_t known = 0;
    unsigned at = 0;
    for (const auto& c : program.constants) {
        if (at >= 64) {
            break;
        }
        const float* v = registers[c.reg];
        const bool raw = c.kind == Uni::TevReg;  // The others always are from 0 to 1
        const auto classify = [raw](float low, float high) -> uint64_t {
            return low == 0.f && high == 0.f ? Generator::Zero : low == 1.f && high == 1.f ? Generator::One
                   : raw && low >= 0.f && high <= 1.f ? Generator::Unit : Generator::Anything;
        };
        if (c.parts & 1) known |= classify(std::min({v[0], v[1], v[2]}), std::max({v[0], v[1], v[2]})) << at;
        if (c.parts & 2) known |= classify(v[3], v[3]) << (at + 2);
        at += 4;
    }
    return known;
}

const Program& findVariant(const Program& program, uint64_t known) {
    for (const auto& [values, variant] : program.variants) {
        if (values == known) {
            return variant ? *variant : program;
        }
    }
    static std::vector<std::unique_ptr<Program>> all;
    const Program* found = nullptr;
    if (program.vertexHash) {
        auto made = std::make_unique<Program>();
        made->fragment = program.fragment;
        Generator generator{*program.config, program.info, program.replaceAlpha, program.options & ~7u, program.layout, {made->vertex}, {made->fragment, program.fragmentSize}};
        generator.constants = program.constants;
        generator.variant = true;
        generator.knownValues = known;
        generator.fragmentStage();
        const uint64_t fragment = glslHash(GL_CG_FRAGMENT_SHADER_EXT, generator.glslFragment);
        noteMissing(GL_CG_FRAGMENT_SHADER_EXT, fragment, generator.glslFragment);
        if (!binaries.contains(fragment) && generator.fs.size == program.fragmentSize) {
            findStage(GL_CG_FRAGMENT_SHADER_EXT, generator.glslFragment, fragment, false, true);
            pendingVariants.push_back({const_cast<Program*>(&program), known, fragment});
        } else if (binaries.contains(fragment) && generator.fs.size == program.fragmentSize) {
            static const std::string none;
            const GLuint vs = findStage(GL_CG_VERTEX_SHADER_EXT, none, program.vertexHash, false);
            const GLuint fs = findStage(GL_CG_FRAGMENT_SHADER_EXT, none, fragment, false);
            if (vs && fs) {
                made->layout = program.layout;
                made->number = program.number;
                complete(*made, vs, fs);
                if (made->usable) found = all.emplace_back(std::move(made)).get();
            }
        }
        frameStats.shaders++;
    }
    const_cast<Program&>(program).variants.emplace_back(known, found);
    return found ? *found : program;
}
}  // namespace vita
