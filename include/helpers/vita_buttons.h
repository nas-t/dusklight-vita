// The buttons of the Vita in place of those of the GameCube, in every screen and text of the game
#pragma once
#ifdef __vita__
struct ResTIMG;
class J2DPictureEx;

namespace vita::buttons {
// The symbol for this texture of the game, or nullptr
const ResTIMG* find(const char* name);
const ResTIMG* shoulders();  // L and R
extern bool zIsShoulders;    // While a screen gets loaded that has them in the place of Z
bool is(const ResTIMG* image);

// Draws a picture of a screen whose texture is one of the symbols: square, and in the colors of the symbol.
// True: it is done. That goes for the gloss of the odd shapes X, Y and Z had, too.
bool draw(J2DPictureEx* picture, float (*matrix)[3][4]);
}  // namespace vita::buttons
#endif
