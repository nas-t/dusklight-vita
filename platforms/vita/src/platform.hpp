// Shared by the files of the Vita port
#pragma once

#include <cstddef>
#include <cstdint>

#define DATA_DIR "ux0:data/dusklight"

namespace vita {
// log.cpp
void logOpen();
void logLevel(int level);  // 0 trace to 5 fatal
void logWrite(int level, const char* module, const char* text, size_t length);
void log(const char* format, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void die();

// platform.cpp
struct Options {
    int effects = 1;  // 1: better effects where there is time left, instead of 60 pictures, 2: always, 0: never, see Effect
    int fps = 0;  // 30, 60 (pictures between the steps of the game) or 0: 60 where the Vita is fast enough
    int bloom = 1;  // 0 off, 1 as on the GameCube, 2 soft and four times as slow
    bool seconds = false;  // Logs how long the GPU took, each second
    int shadows = 0;  // 0: fine ones belong to the effects, 1: never, 2: always
    int samples = 2;  // Multisampling: 0, 2 or 4 samples for each pixel
    bool showFps = false;  // In the corner of the picture
    bool freeCamera = false;  // The right stick moves the camera around Link, SELECT looks through his eyes
    int language = -1;  // In the order of OSGetLanguage, -1: the one of the Vita
    int counts = 0;  // Seconds until counts.gcfn gets written, see pgo.cpp
    int record = 0;  // Seconds of sound to write to sound.raw, for tests
    int width = 960;   // Size of the EFB on the Vita. The game takes the shape of the picture from it.
    int height = 544;
    int audioRate = 48000;
    bool audio = true;
    bool profile = false;
    bool remote = false;  // Buttons also come from ux0:data/dusklight/pad.txt, for tests from the PC
    int clock = 444;
    int vsc = 1;  // 2: compile every shader on the Vita, without the programs from the PC and from earlier, for tests
    int trace = 0;  // 1: time of every scene of the GPU, 2: of every draw, 3: of the first 10, 20, 30... draws, and the sources of the shaders. Slow.
};
extern Options options;

// fast.cpp
extern int fastMode;  // 1: shortcuts with the same results, 0: without them, 2: both, to count the differences
void applyFast();
void describeFast(char* text, unsigned size);

extern bool waterTakesAll;  // Water also shows what stands in front of it, as on the GameCube
enum Effect : uint32_t { Occlusion = 1, SoftBloom = 2, FineShadows = 4, OcclusionOnly = 8 /* to look at it */, WaterTakesAll = 16 /* the old way, to compare */ };
extern int traceDraws, traceLimit, traceFrom, traceTo, traceStep;  // For trace=3
extern int mostFrameBuffers;  // buffers=, to test with fewer
extern bool manyPasses;  // bloom=3: the soft glow drawn like on the PC, to compare
extern bool traceSplit;  // With trace=4: this picture gets a scene for each draw
extern int testEffects;  // From play.txt, or -1
void initSystem();       // Clocks, touch, power

uint64_t micros();
void importSaves(const char* gameName, const char* company);  // From other ports, see saves.cpp

// Time spent in parts of a frame, written to the log every few seconds
enum class Part { Game, FifoWait, Gx, Geometry, Draw, Textures, Shaders, Swap, End, EndCaches, EndPeek, EndBlit, Steps, Rest, Count };
void addTime(Part part, uint64_t us);
uint32_t totalTime(Part part);  // In us since the start, only differences mean something
void dumpCounts();
float gpuRest();  // For how many ms the GPU went on after a picture was sent, on average since the last call. 0 without pictures
void pictureSent();  // When the last command of a picture is on its way to the GPU
struct Timed {
    Part part;
    uint64_t start;
    explicit Timed(Part p) : part(p), start(micros()) {}
    ~Timed() { addTime(part, micros() - start); }
};
extern bool detailTimes;  // For every draw. Costs 2 ms per picture
struct DetailTimed {
    Part part;
    uint64_t start;
    explicit DetailTimed(Part p) : part(p), start(detailTimes ? micros() : 0) {}
    ~DetailTimed() { if (start) addTime(part, micros() - start); }
};
}  // namespace vita
