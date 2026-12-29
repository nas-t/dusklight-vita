#pragma once

#include <dolphin/gx.h>

extern "C" {
// From DuskOnVita, patch aurora/0033 (MIT, see LICENSE): all that J2DTevBlock1/2/4/8/16::setGX load for their TEV stages, as the
// arrays of a J2D material hold it.
typedef struct {
  u32 count;
  const u8* orders;         // 4 bytes a stage: texture coordinate, texture map, channel, unused
  const u8* stages;         // 8 bytes a stage: the colour register's bits 0-23 at 1-3, the alpha register's at 5-7
  const u32* indirect;      // a stage's J2DIndTevStage
  const u8* kColorSel;      // 0xFF: GX_TEV_KCSEL_1
  const u8* kAlphaSel;      // 0xFF: GX_TEV_KASEL_1
  const u8* swapTables;     // 4 tables, two bits a channel, red on top
  const GXColorS10* colors; // GX_TEVREG0, 1, 2 and GX_TEVPREV
  const GXColor* kColors;   // 4
} GXTevSetup;
// The registers GXSetTevOrder, GXSetTevColorS10, GXSetNumTevStages, GXSetTevColorIn and the rest leave
// for this setup, each written once. False, with nothing written, while a display list is recorded or
// when the FIFO has no room: the caller makes the calls.
GXBool GXLoadTevSetup(const GXTevSetup* setup);
// Verify: GXExpectTevSetup before the original calls, GXCheckTevSetup after them (true: the same
// registers and the same shadow state). Expect returns false when it cannot be checked.
GXBool GXExpectTevSetup(const GXTevSetup* setup);
GXBool GXCheckTevSetup(void);
}
