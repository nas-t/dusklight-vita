#pragma once

#include <dolphin/types.h>

namespace batch {

struct LeafTemplate {
    static constexpr u32 kMaxVtx = 192;
    static constexpr u32 kMaxPosRefs = 64;

    struct Vtx {
        u8 pos;
        u8 nrm;
        u8 clr;
        u8 tex;
    };
    Vtx vtx[kMaxVtx];
    u16 vtxCount = 0;
    u8 posRefs[kMaxPosRefs];
    u8 posRefCount = 0;
#ifdef __vita__
    Vtx unique[kMaxVtx];  // The corners that triangles share only once
    u16 uniqueCount = 0;
    u16 indices[kMaxVtx];
#endif
};

void decode_leaf_template(const u8* dl, u32 size, LeafTemplate& out);

}  // namespace batch

#ifdef __vita__
#include <arm_neon.h>
#include <dolphin/gx/GXStruct.h>
#include <dolphin/mtx.h>

void vitaWriteFifo(const void* data, uint32_t size);
u8* vitaReserveFifo(uint32_t size);  // To be filled at once
// Until the end, every draw consists of copies of this template: only the unique corners, one copy after the other
void vitaBeginLeaves(const batch::LeafTemplate& tpl);
void vitaEndLeaves();

// Or the GPU makes the copies (the idea is from DuskOnVita, patch 107)
struct LeafCopy {
    Mtx matrix;
    GXColor color;
};
extern bool vitaLeafCopies;
void vitaAddLeaf(const Mtx matrix, GXColor color);
// Draws the added ones. The unique corners must follow in the vertex format 1
bool vitaDrawLeaves(const batch::LeafTemplate& tpl);

// Keeps the picture that the current frame buffer has now, or fills the frame buffer with the kept one (the map)
void vitaMapPicture(bool keep);
void vitaSlide(unsigned char what);  // See vita_slide.h. 0, 1: keep this picture, 2: move
// What follows in this picture most likely has no depth test, so the depths need not be loaded
void vitaNoMoreDepths();

inline void vitaPutPosition(u8* out, const Vec& p) {
    vst1_u8(out, vrev32_u8(vld1_u8(reinterpret_cast<const u8*>(&p))));
    const u32 z = __builtin_bswap32(*reinterpret_cast<const u32*>(&p.z));
    __builtin_memcpy(out + 8, &z, 4);
}

inline void vitaTransform(const batch::LeafTemplate& tpl, const Vec* in, const Mtx m, Vec* out) {
    const float32x4_t r0 = vld1q_f32(m[0]), r1 = vld1q_f32(m[1]), r2 = vld1q_f32(m[2]);
    const float32x4x2_t a = vzipq_f32(r0, r2), b = vzipq_f32(r1, vdupq_n_f32(0.f));
    const float32x4x2_t lo = vzipq_f32(a.val[0], b.val[0]), hi = vzipq_f32(a.val[1], b.val[1]);
    for (u32 i = 0; i < tpl.posRefCount; i++) {
        const u32 k = tpl.posRefs[i];
        const float* p = &in[k].x;
        float32x4_t v = vmlaq_n_f32(hi.val[1], lo.val[0], p[0]);
        v = vmlaq_n_f32(v, lo.val[1], p[1]);
        v = vmlaq_n_f32(v, hi.val[0], p[2]);
        vst1_f32(&out[k].x, vget_low_f32(v));
        out[k].z = vgetq_lane_f32(v, 2);
    }
}
#endif
