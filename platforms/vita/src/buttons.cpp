// The buttons of the Vita, drawn by make_buttons.py. The screens of the game put a button together from up to three pictures:
// the base, a gloss on it and the letter. The first and the last one get other textures here, and lose the color of the
// GameCube buttons.
#include "helpers/vita_buttons.h"

#include "JSystem/J2DGraph/J2DMaterial.h"
#include "JSystem/J2DGraph/J2DPictureEx.h"
#include "JSystem/JUtility/JUTTexture.h"

#include <algorithm>
#include <cstring>

namespace vita::buttons {
namespace {
alignas(64) const uint8_t data[] = {
#embed "buttons.bin"
};

enum Symbol { Disc, Cross, Circle, Square, Triangle, Rear, Nothing, Start, Stick, TextCross, TextCircle, TextSquare, TextTriangle, TextRear, TextStick, TextBurst, Shoulders };
struct Name {
    const char* name;
    Symbol symbol;
};
constexpr Name names[] = {
    {"tt_zelda_button_ab_maru.bti", Disc},
    {"tt_zelda_button_x_base.bti", Disc},
    {"tt_zelda_button_y_base.bti", Disc},
    {"tt_zelda_button_x.bti", Disc},  // Below the base, a little larger
    {"tt_zelda_button_y.bti", Disc},
    {"tt_zelda_button_a_text.bti", Cross},
    {"tt_zelda_button_a_8ia.bti", Cross},
    {"tt_zelda_button_b_text.bti", Circle},
    {"tt_zelda_button_x_text.bti", Square},
    {"tt_zelda_button_y_text.bti", Triangle},
    {"im_zelda_button_z_base.bti", Rear},
    {"im_zelda_button_z_text.bti", Nothing},
    {"tt_start_00.bti", Start},
    {"c_stick_anim_otah.10.bti", Stick},
    {"font_09_2.bti", Stick},
    {"font_00.bti", TextCross},
    {"font_01.bti", TextCircle},
    {"font_02.bti", TextSquare},
    {"font_03.bti", TextTriangle},
    {"font_06.bti", TextRear},
    {"font_09.bti", TextStick},
    {"font_12.bti", TextBurst},
};

const uint8_t* start(Symbol symbol) {
    uint32_t offset;
    memcpy(&offset, data + symbol * 4, 4);
    return data + 128 + offset;
}

bool dark(JUtility::TColor a, JUtility::TColor b) {
    return std::max({a.r * b.r, a.g * b.g, a.b * b.b}) < 48 * 255;
}
}  // namespace

bool zIsShoulders = false;

const ResTIMG* shoulders() {
    return reinterpret_cast<const ResTIMG*>(start(Shoulders));
}

const ResTIMG* find(const char* name) {
    if (zIsShoulders && strcmp(name, "im_zelda_button_z_base.bti") == 0) {
        return shoulders();
    }
    for (const Name& n : names) {
        if (strcmp(n.name, name) == 0) {
            return reinterpret_cast<const ResTIMG*>(start(n.symbol));
        }
    }
    return nullptr;
}

bool is(const ResTIMG* image) {
    const auto* p = reinterpret_cast<const uint8_t*>(image);
    return p >= data && p < data + sizeof(data);
}

bool draw(J2DPictureEx* picture, float (*matrix)[3][4]) {
    const JUTTexture* texture = picture->getTexture(0);
    const ResTIMG* image = texture ? texture->getTexInfo() : nullptr;
    if (!is(image)) {
        switch (picture->mInfoTag) {
        case MULTI_CHAR('x_btn_l'):
        case MULTI_CHAR('y_btn_l'):
        case MULTI_CHAR('z_btnl'):
        case MULTI_CHAR('g_zbtn_l'):
            return true;
        default:
            return false;
        }
    }
    if (image == find("im_zelda_button_z_text.bti")) {
        return true;
    }
    float w = picture->getWidth(), h = picture->getHeight(), size = std::min(w, h);
    const auto* p = reinterpret_cast<const uint8_t*>(image);
    if (p == start(Disc)) {
        size = w == h ? w : size * 1.08f;
    } else if (p == start(Start)) {
        size = std::max(w, h) * 1.35f;
    } else if (p != start(Rear) && p != start(Stick) && p != start(Shoulders)) {
        size = std::max(w, h) * 1.15f;
    }

    J2DMaterial* material = picture->getMaterial();
    JUtility::TColor* materialColor = material->getColorBlock()->getMatColor(0);
    const JUtility::TColor oldMaterial = *materialColor;
    JUtility::TColor black, white, corners[4];
    picture->getBlackWhite(&black, &white);
    for (int i = 0; i < 4; i++) corners[i] = picture->corner(i);
    if (!dark(white, corners[0]) && !dark(white, oldMaterial)) {  // The dark ones are shadows
        picture->setBlackWhite(JUtility::TColor(0, 0, 0, 0), JUtility::TColor(255, 255, 255, white.a));
        *materialColor = JUtility::TColor(255, 255, 255, oldMaterial.a);
        const auto light = [&](int i) { return JUtility::TColor(255, 255, 255, corners[i].a); };
        picture->setCornerColor(light(0), light(1), light(2), light(3));
    } else {
        picture->setBlackWhite(black, white);  // The stages have to fit the format of the symbol
    }
    material->setGX();
    GXClearVtxDesc();
    GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
    GXSetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GXSetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    picture->drawTexCoord(picture->mBounds.i.x + (w - size) / 2, picture->mBounds.i.y + (h - size) / 2, size, size, 0, 0, 0x100, 0, 0, 0x100, 0x100, 0x100, matrix);
    picture->setBlackWhite(black, white);
    *materialColor = oldMaterial;
    picture->setCornerColor(corners[0], corners[1], corners[2], corners[3]);
    return true;
}
}  // namespace vita::buttons
