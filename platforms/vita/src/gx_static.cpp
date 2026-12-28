// Calls a display list that stays in memory without copying it into the command stream.
#include "dolphin/gx/gx.hpp"
#include "dolphin/gx/__gx.h"

#include <dolphin/gx/GXCommandList.h>

extern "C" void VitaCallStaticList(const void* data, u32 size) {
    if (__gx->dirtyState != 0) {
        __GXSetDirtyState();
    }
    if (*reinterpret_cast<u32*>(&__gx->vNum) != 0) {
        __GXSendFlushPrim();
    }
    GX_WRITE_U8(GX_CMD_CALL_DL);
    GX_WRITE_U32(reinterpret_cast<uintptr_t>(data));
    GX_WRITE_U32(size);
    aurora::gx::fifo::finish_draw();
}
