#include "helpers/duskonvita/tev_setup.h"

#include "../../../extern/aurora/lib/dolphin/gx/gx.hpp"
#include "../../../extern/aurora/lib/dolphin/gx/__gx.h"

#include <cstring>

// From DuskOnVita, patch aurora/0033 (MIT, see include/helpers/duskonvita/LICENSE)
namespace {
constexpr u32 TevSetupMaxBytes = 5 * (8 + 8 + 2 * GX_MAX_TEVSTAGE + 8 + 8 + GX_MAX_TEVSTAGE);

// Writes the registers and the shadow state, and returns the end of the written bytes.
uint8_t* put_tev_setup(const GXTevSetup& s, uint8_t* out) {
  const auto put = [&out](const u32 value) {
    out[0] = 0x61;
    const u32 swapped = __builtin_bswap32(value);
    std::memcpy(out + 1, &swapped, 4);
    out += 5;
  };
  static constexpr u8 c2r[] = {0, 1, 0, 1, 0, 1, 7, 5, 6};
  auto& gx = *__gx;
  for (u32 i = 0; i < s.count; ++i) {
    const u8* order = s.orders + 4 * i;
    const u32 map = order[1];
    const u32 channel = order[2] == GX_COLOR_NULL ? 7 : c2r[order[2]];
    const u32 half = (map >= GX_MAX_TEXMAP ? 0 : map) | (order[0] >= GX_MAX_TEXCOORD ? 0 : order[0]) << 3 |
                     (map != GX_TEXMAP_NULL ? 1u << 6 : 0) | channel << 7;
    const u32 shift = i & 1 ? 12 : 0;
    gx.tref[i / 2] = (gx.tref[i / 2] & ~(0x3FFu << shift)) | half << shift;
    gx.texmapId[i] = map;
  }
  for (u32 i = 0; i < (s.count + 1) / 2; ++i) {
    put(gx.tref[i]);
  }
  for (u32 i = 0; i < 4; ++i) {
    const GXColorS10& c = s.colors[i];
    const u32 id = 0xE0 + 2 * ((i + 1) & 3);
    put((c.r & 0x7FFu) | (c.a & 0x7FFu) << 12 | id << 24);
    put((c.b & 0x7FFu) | (c.g & 0x7FFu) << 12 | (id + 1) << 24);
  }
  SET_REG_FIELD(0, gx.genMode, 4, 10, static_cast<u8>(s.count) - 1);
  for (u32 i = 0; i < s.count; ++i) {
    const u8* stage = s.stages + 8 * i;
    gx.tevc[i] = (gx.tevc[i] & 0xFF000000u) | stage[1] << 16 | stage[2] << 8 | stage[3];
    gx.teva[i] = (gx.teva[i] & 0xFF000000u) | stage[5] << 16 | stage[6] << 8 | stage[7];
    put(gx.tevc[i]);
    put(gx.teva[i]);
    const u32 color = s.kColorSel[i] != 0xFF ? s.kColorSel[i] : GX_TEV_KCSEL_1;
    const u32 alpha = s.kAlphaSel[i] != 0xFF ? s.kAlphaSel[i] : GX_TEV_KASEL_1;
    const u32 shift = i & 1 ? 14 : 4;
    SET_REG_FIELD(0, gx.tevKsel[i / 2], 5, shift, color);
    SET_REG_FIELD(0, gx.tevKsel[i / 2], 5, shift + 5, alpha);
  }
  for (u32 i = 0; i < 4; ++i) {
    const GXColor& c = s.kColors[i];
    const u32 id = 0xE0 + 2 * i;
    put(c.r | c.a << 12 | 8u << 20 | id << 24);
    put(c.b | c.g << 12 | 8u << 20 | (id + 1) << 24);
  }
  for (u32 i = 0; i < 4; ++i) {
    const u32 table = s.swapTables[i];
    u32* reg = &gx.tevKsel[2 * i];
    reg[0] = (reg[0] & ~0xFu) | (table >> 6 & 3) | (table >> 4 & 3) << 2;
    reg[1] = (reg[1] & ~0xFu) | (table >> 2 & 3) | (table & 3) << 2;
    put(reg[0]);
    put(reg[1]);
  }
  for (u32 i = 0; i < s.count; ++i) {
    const u32 v = s.indirect[i];
    put((v & 0x7F) | (v >> 22 & 3) << 7 | (v >> 16 & 0xF) << 9 | (v >> 8 & 0x3F) << 13 | (v >> 21 & 1) << 19 |
        (v >> 20 & 1) << 20 | (16 + i) << 24);
  }
  gx.dirtyState |= 1 | 4; // SU tex regs, gen mode
  gx.bpSent = 1;
  return out;
}

// What a run of BP writes leaves: the last value of each register, the TEV colours and the konst
// colours (bit 23) apart, as they share addresses.
struct TevRegisters {
  u32 value[256 + 8];
  bool written[256 + 8];
  bool other; // a byte that is not a BP write

  void read(const uint8_t* bytes, u32 length) {
    std::memset(this, 0, sizeof *this);
    for (; length >= 5; bytes += 5, length -= 5) {
      const u32 v = u32{bytes[1]} << 24 | u32{bytes[2]} << 16 | u32{bytes[3]} << 8 | bytes[4];
      u32 at = v >> 24;
      if (at >= 0xE0 && at < 0xE8 && (v & 1u << 23) != 0) {
        at = 256 + (at & 7);
      }
      other |= bytes[0] != 0x61;
      value[at] = v;
      written[at] = true;
    }
    other |= length != 0;
  }
};
uint8_t sExpected[TevSetupMaxBytes];
u32 sExpectedLength = 0;
u32 sExpectedFrom = 0;
__GXData_struct sExpectedGx;
} // namespace

extern "C" {
GXBool GXLoadTevSetup(const GXTevSetup* setup) {
  using namespace aurora::gx::fifo::detail;
  const u32 at = sBufferSize;
  if (sInDisplayList || sBufferCapacity - at < TevSetupMaxBytes) {
    return GX_FALSE;
  }
  sBufferSize = static_cast<u32>(put_tev_setup(*setup, sBufferData + at) - sBufferData);
  return GX_TRUE;
}

GXBool GXExpectTevSetup(const GXTevSetup* setup) {
  if (aurora::gx::fifo::detail::sInDisplayList) {
    return GX_FALSE;
  }
  static __GXData_struct before;
  std::memcpy(&before, __gx, sizeof before);
  sExpectedLength = static_cast<u32>(put_tev_setup(*setup, sExpected) - sExpected);
  std::memcpy(&sExpectedGx, __gx, sizeof sExpectedGx);
  std::memcpy(__gx, &before, sizeof before);
  sExpectedFrom = aurora::gx::fifo::detail::sBufferSize;
  return GX_TRUE;
}

GXBool GXCheckTevSetup(void) {
  using namespace aurora::gx::fifo::detail;
  static TevRegisters original, fast;
  original.read(sBufferData + sExpectedFrom, sBufferSize - sExpectedFrom);
  fast.read(sExpected, sExpectedLength);
  return !original.other && std::memcmp(&original, &fast, sizeof fast) == 0 &&
         std::memcmp(&sExpectedGx, __gx, sizeof sExpectedGx) == 0;
}
}
