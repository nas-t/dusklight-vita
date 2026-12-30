// Executes the command stream. Taken over from Aurora's gx/command_processor.cpp; the drawing is in draw_gl.cpp.
#include "render.hpp"

#include "helpers/batch.hpp"

#include "gx/command_processor.hpp"

#include "dolphin/gx/GXAurora.h"
#include "dolphin/gd/GDGeometry.h"
#include "gfx/depth_peek.hpp"
#include "gfx/recording.hpp"
#include "gx/regs.hpp"
#include "gx/texture.hpp"

#include <vector>
#include <cstring>
#include <tracy/Tracy.hpp>

namespace aurora::gx::fifo {
namespace {
constexpr Module Log{"aurora::gx::fifo"};

// GX FIFO opcodes - use CP_ prefix to avoid clashing with GXCommandList.h macros
constexpr u8 CP_CMD_NOP = GX_NOP;
constexpr u8 CP_CMD_LOAD_CP_REG = GX_LOAD_CP_REG;
constexpr u8 CP_CMD_LOAD_XF_REG = GX_LOAD_XF_REG;
constexpr u8 CP_CMD_LOAD_INDX_A = GX_LOAD_INDX_A;
constexpr u8 CP_CMD_LOAD_INDX_B = GX_LOAD_INDX_B;
constexpr u8 CP_CMD_LOAD_INDX_C = GX_LOAD_INDX_C;
constexpr u8 CP_CMD_LOAD_INDX_D = GX_LOAD_INDX_D;
constexpr u8 CP_CMD_CALL_DL = GX_CMD_CALL_DL;
constexpr u8 CP_CMD_INVAL_VTX = GX_CMD_INVL_VC;
constexpr u8 CP_CMD_LOAD_BP_REG = GX_LOAD_BP_REG & GX_OPCODE_MASK;

// Primitive type mask
constexpr u8 CP_OPCODE_MASK = GX_OPCODE_MASK;
constexpr u8 CP_VAT_MASK = GX_VAT_MASK;

bool inStaticList = false;

// Grass and flowers: many copies of a small template, see vitaBeginLeaves
struct Leaves {
  u32 corners = 0, count = 0;
  std::vector<u16> indices;  // Of as many copies as were needed up to now

  const u16* get(u32 copies) {
    for (u32 have = indices.size() / count; have < copies; have++) {
      for (u32 i = 0; i < count; i++) {
        indices.push_back(indices[i] + have * corners);
      }
    }
    return indices.data();
  }
} leaves;
} // namespace

static void handle_draw(u8 cmd, ByteReader& reader) noexcept;
static void handle_aurora(ByteReader& reader) noexcept;

ProcessResult process(const u8* data, u32 size) noexcept {
  ZoneScoped;
  ByteReader reader{{data, size}};

  while (!reader.empty()) {
    {
      // Most commands set registers
      const u8* const start = data + reader.offset();
      const u8* const end = data + size;
      const u8* p = start;
      const auto word = [](const u8* at) { u32 v; memcpy(&v, at, 4); return __builtin_bswap32(v); };
      while (p != end) {
        __builtin_prefetch(p + 96);
        if (*p == GX_LOAD_BP_REG && end - p >= 5) {
          u32 raw;
          memcpy(&raw, p + 1, 4);
          if (g_knownBp[raw & 0xFF] == raw) {  // Materials repeat most of them
            do {
              p += 5;
              if (end - p < 5 || *p != GX_LOAD_BP_REG) break;
              memcpy(&raw, p + 1, 4);
            } while (g_knownBp[raw & 0xFF] == raw);
            g_gxState.bpRegCache[0xFE] = 0x00FFFFFF;  // A mask is for one write; with it these change nothing either
            continue;
          }
          const u32 value = __builtin_bswap32(raw);
          if (value >> 24 == GX_BP_REG_DRAWDONE) break;
          handle_bp(value);
          p += 5;
        } else if (*p == CP_CMD_LOAD_CP_REG && end - p >= 6) {
          handle_cp(p[1], word(p + 2));
          p += 6;
        } else if (*p == CP_CMD_LOAD_XF_REG && end - p >= 5) {
          const u32 header = word(p + 1);
          const u32 bytes = (((header >> 16) & 0xFFFF) + 1) * 4;
          if (static_cast<u32>(end - p) < 5 + bytes) break;
          if (header < XfRegCount + 0x1000 && header >= 0x1000) {  // One register
            const u32 reg = header - 0x1000;
            if (g_gxState.xfRegValid[reg] && g_gxState.xfRegCache[reg] == word(p + 5)) {
              p += 9;
              continue;
            }
          }
          handle_xf(header & 0xFFFF, {p + 5, bytes});
          p += 5 + bytes;
        } else if (*p == CP_CMD_NOP) {
          p++;
        } else {
          break;
        }
      }
      reader.skip(p - start);
      if (reader.empty()) break;
    }
    const u8 cmd = reader.read<u8>();
    u8 opcode = cmd & CP_OPCODE_MASK;

    switch (opcode) {
    case CP_CMD_NOP:
      continue;

    case CP_CMD_LOAD_BP_REG: {
      const u32 value = reader.read<u32>();
      handle_bp(value);
      if (reg_get(value, 8, 24) == GX_BP_REG_DRAWDONE) {
        return {static_cast<u32>(reader.offset()), true};
      }
      break;
    }

    case CP_CMD_LOAD_CP_REG: {
      const u8 addr = reader.read<u8>();
      handle_cp(addr, reader.read<u32>());
      break;
    }

    case CP_CMD_LOAD_XF_REG: {
      const u32 header = reader.read<u32>();
      const u32 count = ((header >> 16) & 0xFFFF) + 1;
      const u16 addr = header & 0xFFFF;
      handle_xf(addr, reader.take(count * sizeof(u32)));
      break;
    }

    case CP_CMD_LOAD_INDX_A:
    case CP_CMD_LOAD_INDX_B:
    case CP_CMD_LOAD_INDX_C:
    case CP_CMD_LOAD_INDX_D: {
      ZoneScopedN("LOAD_INDX");
      const u32 arrayType = GX_POS_MTX_ARRAY + (opcode - CP_CMD_LOAD_INDX_A) / 0x08;
      const u16 srcArrayIdx = reader.read<u16>();
      const u16 addrLen = reader.read<u16>();

      const u16 len = (addrLen >> 12) + 1;
      const u16 dstAddr = addrLen & 0x0FFF;
      auto const& array = g_gxState.arrays[arrayType];
      const u32 srcOffset = static_cast<u32>(srcArrayIdx) * array.stride;
      const u32 srcSize = static_cast<u32>(len) * sizeof(u32);
      AURORA_ASSERT(array.data != nullptr, "indexed XF load from unmapped array {}", arrayType);
      AURORA_ASSERT(srcOffset <= array.size && srcSize <= array.size - srcOffset,
                    "indexed XF load outside array {}: offset={}, size={}, array size={}", arrayType, srcOffset,
                    srcSize, array.size);
      auto const* srcData = static_cast<const u8*>(array.data) + srcOffset;
      if (!copy_xf_data(dstAddr, srcData, len, array.le ? std::endian::little : std::endian::big)) {
#ifndef NDEBUG
        Log.debug("Unimplemented indexed XF load (opcode 0x{:02X}, dstAddr=%04x)", opcode, dstAddr);
#endif
      }
      break;
    }

    case CP_CMD_CALL_DL: {
      // The memory stays as it is, so what is made of its vertices can be kept
      const auto* list = reinterpret_cast<const u8*>(static_cast<uintptr_t>(reader.read<u32>()));
      const u32 listSize = reader.read<u32>();
      const bool wasStatic = inStaticList;
      inStaticList = true;
      process(list, listSize);
      inStaticList = wasStatic;
      break;
    }

    case CP_CMD_INVAL_VTX: {
      break;
    }

    case GX_AURORA: {
      handle_aurora(reader);
      break;
    }

    // Draw commands: 0x80-0xBF
    case GX_DRAW_QUADS:
    case GX_DRAW_TRIANGLES:
    case GX_DRAW_TRIANGLE_STRIP:
    case GX_DRAW_TRIANGLE_FAN:
    case GX_DRAW_LINES:
    case GX_DRAW_LINE_STRIP:
    case GX_DRAW_POINTS: {
      handle_draw(cmd, reader);
      break;
    }

    default:
      // Check if it's a draw command (0x80-0xBF range)
      if (cmd >= 0x80) {
        handle_draw(cmd, reader);
      } else {
        // Hex dump surrounding bytes for debugging
        {
          const size_t pos = reader.offset();
          size_t dumpStart = (pos > 17) ? pos - 17 : 0;
          size_t dumpEnd = (pos + 16 < size) ? pos + 16 : size;
          std::string hex;
          for (size_t i = dumpStart; i < dumpEnd; i++) {
            if (i == pos - 1)
              hex += fmt::format("[{:02x}]", data[i]);
            else
              hex += fmt::format(" {:02x}", data[i]);
          }
          Log.error("  hex dump (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
        }
        FATAL("command_processor: unknown opcode 0x{:02X} at pos {}", cmd, reader.offset() - 1);
      }
      break;
    }
  }
  return {size, false};
}

static void handle_draw(u8 cmd, ByteReader& reader) noexcept {
  const auto fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
  const auto prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
  const u32 count = reader.read<u16>();
  const auto vertices = reader.take(count * vita::vertexSize(fmt));
  vita::drawVertices(prim, fmt, count, vertices.data(), nullptr, 0, inStaticList);
}

void handle_aurora(ByteReader& reader) noexcept {
  ZoneScoped;
  const u16 subCmd = reader.read<u16>();

  if (subCmd == 0x00f0) {
    vita::setSky(reader.read<u8>() != 0);
  } else if (subCmd == 0x00f2) {
    const bool only = reader.read<u8>() != 0;
    float values[4];
    for (auto& value : values) value = reader.read<f32>();
    vita::drawOcclusion(only, values[0], values[1], values[2], values[3]);
  } else if (subCmd == 0x00f8) {
    float values[3];
    for (auto& value : values) value = reader.read<f32>();
    vita::drawFocus(values[0], values[1], values[2], reader.read<u8>() != 0);
  } else if (subCmd == 0x00f7) {
    vita::BloomValues values;
    for (float* value = &values.point; value != values.color + 4; value++) *value = reader.read<f32>();
    values.screen = reader.read<u8>() != 0;
    vita::drawBloom(values);
  } else if (subCmd == 0x00f5) {
    vita::noMoreDepths();
  } else if (subCmd == 0x00f6) {
    vita::slide(reader.read<u8>());
  } else if (subCmd == 0x00f4) {
    vita::mapPicture(reader.read<u8>() != 0);
  } else if (subCmd == 0x00f1) {
    leaves.corners = reader.read<u16>();
    leaves.count = reader.read<u16>();
    if (leaves.count) {
      const auto data = reader.take(leaves.count * 2);
      if (leaves.indices.size() < leaves.count || memcmp(leaves.indices.data(), data.data(), data.size()) != 0) {
        leaves.indices.resize(leaves.count);
        memcpy(leaves.indices.data(), data.data(), data.size());
      } else {
        leaves.indices.resize(leaves.count);
      }
    }
  } else if (subCmd == 0x00f3) {  // See vitaDrawLeaves
    const u32 corners = reader.read<u16>();
    const u32 count = reader.read<u16>();
    const u32 copies = reader.read<u32>();
    const auto indices = reader.take(count * 2);
    const auto places = reader.take(copies * sizeof(LeafCopy));
    const auto vertices = reader.take(corners * vita::vertexSize(GX_VTXFMT1));
    vita::drawCopies(GX_VTXFMT1, corners, vertices.data(), indices.data(), count, places.data(), copies);
  } else if (subCmd == GX_AURORA_LOAD_VIEWPORT_RENDER) {
    const f32 left = reader.read<f32>();
    const f32 top = reader.read<f32>();
    const f32 width = reader.read<f32>();
    const f32 height = reader.read<f32>();
    const f32 nearZ = reader.read<f32>();
    const f32 farZ = reader.read<f32>();
    set_render_viewport({
        .left = left,
        .top = top,
        .width = width,
        .height = height,
        .znear = nearZ,
        .zfar = farZ,
    });
  } else if (subCmd == GX_AURORA_LOAD_SCISSOR_RENDER) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    set_render_scissor({left, top, width, height});
  } else if (subCmd == GX_AURORA_LOAD_PROJECTION_FULL) {
    auto& proj = g_gxState.proj;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        proj[r][c] = reader.read<f32>();
      }
    }
    // Invalidate projection XF regs
    for (u32 reg = 0x20; reg <= 0x26; ++reg) {
      g_gxState.xfRegValid.reset(reg);
    }
    g_gxState.dirty |= DirtyUniform;
  } else if (subCmd >= GX_AURORA_LOAD_ARRAYBASE && subCmd <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f)) {
    const u32 attrIdx = subCmd - GX_AURORA_LOAD_ARRAYBASE + GX_VA_POS;
    const u64 arrayAddr = reader.read<u64>();
    const u32 arraySize = reader.read<u32>();
    const bool le = reader.read<u8>() == 1;

    auto& array = g_gxState.arrays[attrIdx];
    const auto newData = reinterpret_cast<void*>(arrayAddr);
    if (array.data != newData || array.size != arraySize || array.le != le) {
      if (array.le != le) {
        // Endianness is baked into the shader
        g_gxState.dirty |= DirtyPipeline;
      }
      array.data = newData;
      array.size = arraySize;
      array.le = le;
      array.cachedRange = {};
      g_gxState.vertexGeneration++;
      g_gxState.dirty |= DirtyImmediates;
    }
  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {
    const auto texMapId = reader.read<u8>();
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const u32 newWidth = reader.read<u32>();
    const u32 newHeight = reader.read<u32>();
    const auto newFormat = static_cast<GXTexFmt>(reader.read<u32>());
    const auto newTlut = static_cast<GXTlut>(reader.read<u32>());
    u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (reader.read<u8>() != 0) {
      newFlags |= 1u;
    } else {
      newFlags &= ~1u;
    }
    const u32 newTexObjId = reader.read<u32>();
    const u32 newTexDataVersion = reader.read<u32>();
    if (slot.data != newData || slot.mWidth != newWidth || slot.mHeight != newHeight ||
        slot.mFormat != static_cast<u32>(newFormat) || slot.tlut != newTlut || slot.flags != newFlags ||
        slot.texObjId != newTexObjId || slot.texDataVersion != newTexDataVersion) {
      slot.data = newData;
      slot.mWidth = newWidth;
      slot.mHeight = newHeight;
      slot.mFormat = newFormat;
      slot.tlut = newTlut;
      slot.flags = newFlags;
      slot.texObjId = newTexObjId;
      slot.texDataVersion = newTexDataVersion;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX_AURORA_LOAD_TLUT) {
    const auto idx = reader.read<u8>();
    CHECK(idx < MaxTluts, "invalid tlut slot {}", idx);
    auto& slot = g_gxState.loadedTluts[idx];
    const auto newData = reinterpret_cast<const void*>(reader.read<u64>());
    const auto newFormat = static_cast<GXTlutFmt>(reader.read<u32>());
    const u16 newNumEntries = reader.read<u16>();
    const u32 newTlutObjId = reader.read<u32>();
    const u32 newTlutDataVersion = reader.read<u32>();
    const u8 newFlags = slot.flags & ~0x80u; // Reset no-cache flag
    if (slot.data != newData || slot.format != newFormat || slot.numEntries != newNumEntries ||
        slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion || slot.flags != newFlags) {
      if (slot.tlutObjId != newTlutObjId || slot.tlutDataVersion != newTlutDataVersion) {
        texture::invalidate_bindings();
      }
      slot.data = newData;
      slot.format = newFormat;
      slot.numEntries = newNumEntries;
      slot.tlutObjId = newTlutObjId;
      slot.tlutDataVersion = newTlutDataVersion;
      slot.flags = newFlags;
      g_gxState.dirty |= DirtyTextures;
    }
  } else if (subCmd == GX2_SET_POLYGON_OFFSET) {
    const f32 frontOffset = reader.read<f32>();
    const f32 frontScale = reader.read<f32>();
    const f32 backOffset = reader.read<f32>();
    const f32 backScale = reader.read<f32>();
    const f32 clamp = reader.read<f32>();
    if (g_gxState.frontOffset != frontOffset || g_gxState.frontScale != frontScale ||
        g_gxState.backOffset != backOffset || g_gxState.backScale != backScale || g_gxState.clamp != clamp) {
      g_gxState.frontOffset = frontOffset;
      g_gxState.frontScale = frontScale;
      g_gxState.backOffset = backOffset;
      g_gxState.backScale = backScale;
      g_gxState.clamp = clamp;
      g_gxState.dirty |= DirtyPipeline;
    }
  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {
    const s32 left = reader.read<s32>();
    const s32 top = reader.read<s32>();
    const s32 width = reader.read<s32>();
    const s32 height = reader.read<s32>();
    g_gxState.texCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_COPY_DST) {
    g_gxState.texCopyDstWidth = reader.read<u32>();
    g_gxState.texCopyDstHeight = reader.read<u32>();
    g_gxState.texCopyFmt = static_cast<GXTexFmt>(reader.read<u32>());
    reader.skip(1); // mipmap is not implemented, but remains part of the command payload
    g_gxState.texCopyDstWide = true;
  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {
    const u64 dest = reader.read<u64>();
    g_gxState.texCopyDest = reinterpret_cast<const void*>(static_cast<uintptr_t>(dest));
    vita::copyWhenUsed = dest >> 63;
  } else if (subCmd == GX_AURORA_REQUEST_DEPTH_SNAPSHOT) {
    gfx::depth_peek::request_snapshot();
  } else if (subCmd == GX_AURORA_BEGIN_OFFSCREEN) {
    const u32 width = reader.read<u32>();
    const u32 height = reader.read<u32>();
    gfx::begin_offscreen(width, height);
  } else if (subCmd == GX_AURORA_END_OFFSCREEN) {
    gfx::end_offscreen();
  } else if (subCmd == GX_AURORA_DESTROY_TEXOBJ) {
    evict_texture_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_TLUT) {
    evict_tlut_object(reader.read<u32>());
  } else if (subCmd == GX_AURORA_DESTROY_COPY_TEX) {
    evict_copy_texture(reinterpret_cast<const void*>(reader.read<u64>()));
  } else if (subCmd == GX_AURORA_DRAW_SIZED) {
    const u8 cmd = reader.read<u8>();
    const u32 byteLen = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    if (byteLen != 0) {
      const u32 vtxSize = vita::vertexSize(fmt);
      AURORA_ASSERT(vtxSize != 0 && byteLen % vtxSize == 0,
                    "GX_AURORA_DRAW_SIZED: {} bytes is not a whole number of size-{} vertices", byteLen, vtxSize);
      u32 vtxCount = byteLen / vtxSize;
      AURORA_ASSERT(vtxCount <= 0xFFFF, "GX_AURORA_DRAW_SIZED: too many vertices ({})", vtxCount);
      const auto vertices = reader.take(byteLen);
      if (leaves.count) {
        const u32 copies = vtxCount / leaves.corners;
        vita::drawVertices(prim, fmt, vtxCount, vertices.data(), leaves.get(copies), copies * leaves.count, inStaticList);
        return;
      }
      vita::drawVertices(prim, fmt, vtxCount, vertices.data(), nullptr, 0, inStaticList);
    }
  } else if (subCmd == GX_AURORA_DRAW_INDEXED) {
    ZoneScopedN("DRAW_INDEXED");
    const u8 cmd = reader.read<u8>();
    const u16 vtxCount = reader.read<u16>();
    const u32 indexCount = reader.read<u32>();
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    AURORA_ASSERT(prim == GX_TRIANGLES, "GX_AURORA_DRAW_INDEXED: primitive must be GX_TRIANGLES, got {}",
                  static_cast<u32>(prim));
    const size_t idxBytes = static_cast<size_t>(indexCount) * sizeof(u16);
    // Index data is always host-endian; push it to the GPU buffer as-is
    const auto indexData = reader.take(idxBytes);
    const auto vertexData = reader.take(vtxCount * vita::vertexSize(fmt));
    if (indexCount != 0) {
      vita::drawVertices(prim, fmt, vtxCount, vertexData.data(), reinterpret_cast<const u16*>(indexData.data()), indexCount,
                         inStaticList);
    }
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH) {
    reader.read_string();
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_POP) {

  } else if (subCmd == GX_AURORA_DEBUG_MARKER_INSERT) {
    reader.read_string();
  }

  else {
    Log.error("Unknown Aurora subcommand: {:04X}", subCmd);
  }
}

void clear_draw_cache() noexcept {}

} // namespace aurora::gx::fifo
