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
    int fps = 0;  // 30, 60 (pictures between the steps of the game) or 0: 60 where the Vita is fast enough
    int counts = 0;  // Seconds until counts.gcfn gets written, see pgo.cpp
    int record = 0;  // Seconds of sound to write to sound.raw, for tests
    int width = 960;   // Size of the EFB on the Vita. The game takes the shape of the picture from it.
    int height = 544;
    int audioRate = 48000;
    bool audio = true;
    bool profile = false;
    bool remote = false;  // Buttons also come from ux0:data/dusklight/pad.txt, for tests from the PC
    int clock = 444;
    bool vsc = true;  // Use the programs of vita-shaderc where there are any
    int trace = 0;  // 1: time of every scene of the GPU, 2: of every draw, and the sources of the shaders. Slow.
};
extern Options options;
void initSystem();       // Clocks, touch, power

uint64_t micros();

// Time spent in parts of a frame, written to the log every few seconds
enum class Part { Game, FifoWait, Gx, Geometry, Draw, Textures, Shaders, Swap, End, EndCaches, EndPeek, EndBlit, Steps, Count };
void addTime(Part part, uint64_t us);
uint32_t totalTime(Part part);  // In us since the start, only differences mean something
void dumpCounts();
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
