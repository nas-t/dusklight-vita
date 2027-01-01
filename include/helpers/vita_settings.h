// What the page "PS Vita" in the options of the game changes. Implemented in platforms/vita/src/main.cpp.
#pragma once
#ifdef __vita__
namespace vita {
struct Settings {
    int effects;  // 0 off, 1 where there is time left, 2 on
    int fps;      // 30, 60 or 0: 60 where the Vita is fast enough. That needs the time of the effects.
    int bloom;    // 0 off, 1 as on the GameCube, 2 soft
    int shadows;  // 0 fine with the effects, 1 normal, 2 fine
    int showFps;  // 1: the pictures per second in the corner
    int samples;  // Multisampling: 0, 2 or 4 samples for each pixel
    int stick;    // The right stick. 0 as on the GameCube, 1 moves the camera around Link
    unsigned mods;  // A bit for each installed mod that is on
};
Settings settings();
int modCount();
void modName(int mod, char* name, unsigned size);  // In the code page of the game's fonts
int pageLanguage();  // Of the game, or language= in args.txt
void change(const Settings& settings);  // From the next picture on
void saveSettings();
void drawFps();  // If wanted
}  // namespace vita
#endif
