// Pages of a menu that push each other aside, where the game has a fade to black. Implemented in platforms/vita/src/main.cpp.
#pragma once
#ifdef __vita__
namespace vita {
// Right before the fade out: the next picture stays on the screen until the fade in has ended, and then makes way for
// the new page, to the left if `next`. The game's fade is very short and not visible.
void startSlide(bool next);
bool slideHidesFade();  // From then until the end of the fade in
bool slideWaits();      // There was no picture yet since startSlide
void slideReady();      // The fade in has ended
bool sliding();         // Also while the pages move
void drawSlide();       // Once in every picture
}  // namespace vita
#endif
