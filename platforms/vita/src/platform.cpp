// What Aurora does with SDL and WebGPU: frames, window, controller and sound.
#include "platform.hpp"
#include "render.hpp"
#include "dusk/action_bindings.h"

#include "dolphin/vi/vi_internal.hpp"
#include "gx/fifo.hpp"
#include "gx/texture.hpp"
#include "window.hpp"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <aurora/texture.hpp>
#include <dolphin/pad.h>
#include <dolphin/si.h>
#include <dolphin/vi.h>

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <malloc.h>
#include <psp2/kernel/dmac.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/motion.h>
#include <psp2/power.h>
#include <string>
#include <vector>
#include <psp2/touch.h>

namespace aurora {
AuroraConfig g_config;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];
}  // namespace aurora

extern "C" unsigned int vgl_backend_us[6], vgl_backend_calls[6];
extern "C" int vgl_scene_trace;
extern "C" unsigned int vgl_scene_count;
extern "C" struct vgl_scene_entry {
    unsigned short width, height;
    unsigned int draws, us, tag, state;
} vgl_scenes[512];

namespace vita {
bool detailTimes = false;
Options options;
int testEffects = -1;
float occlusion = 0.0f;
bool occlusionOnly = false;

uint64_t micros() { return sceKernelGetProcessTimeWide(); }

namespace {
std::atomic<uint32_t> times[static_cast<int>(Part::Count)], totals[static_cast<int>(Part::Count)];
uint64_t reportStart;
uint32_t reportFrames, longestFrame;
std::atomic<uint32_t> soundLongest, soundTotal, soundCount, soundLate;
uint64_t lastFrame;

void report() {
    const uint64_t now = micros();
    if (lastFrame) longestFrame = std::max<uint32_t>(longestFrame, now - lastFrame);
    lastFrame = now;
    reportFrames++;
    if (now - reportStart < 5000000) {
        return;
    }
    static const char* names[] = {"game", "wait", "gx", "geometry", "draw", "textures", "shaders", "swap", "end", "caches", "peek", "blit", "steps", "rest"};
    char line[600];
    int n = snprintf(line, sizeof(line), "%.1f fps, longest %u ms |", reportFrames * 1e6 / double(now - reportStart), longestFrame / 1000);
    for (int i = 0; i < static_cast<int>(Part::Count); i++) {
        n += snprintf(line + n, sizeof(line) - n, " %s %.1f", names[i], times[i].exchange(0) / 1000.0 / reportFrames);
    }
    const auto& s = frameStats;
    const uint32_t f = reportFrames;
    snprintf(line + n, sizeof(line) - n, " | draws %u merged %u models %u (new %u) vertices %u streamed %u copies %u shaders %u",
             unsigned(s.draws / f), unsigned(s.merged / f), unsigned(s.meshes / f), unsigned(s.meshBuilds), unsigned(s.vertices / f),
             unsigned(s.streamed / f), unsigned(s.copies / f), unsigned(s.shaderBuilds));
    log("%s", line);
    if (fastMode == 2) {
        char wrong[500];
        describeFast(wrong, sizeof(wrong));
        log("shortcuts, wrong/compared:%s", wrong);
    }
    n = 0;
    static const char* calls[] = {"begin", "end", "vertex uniforms", "fragment uniforms", "draw", "finish"};
    for (int i = 0; i < 6; i++) {
        n += snprintf(line + n, sizeof(line) - n, " %s %.1f ms (%u)", calls[i], vgl_backend_us[i] / 1000.0 / f, vgl_backend_calls[i] / f);
        vgl_backend_us[i] = vgl_backend_calls[i] = 0;
    }
    if (const uint32_t count = soundCount.exchange(0)) {
        log("sound: %.1f ms for each %.1f ms, longest %.1f, too late %u times", soundTotal.exchange(0) / 1000.0 / count,
            512000.0 / options.audioRate, soundLongest.exchange(0) / 1000.0, unsigned(soundLate.exchange(0)));
    }
    log("gxm:%s, waits for frees %.1f", line, double(frameWaits) / f);
    frameWaits = 0;
    log("free: RAM %u KB, CDRAM %u KB, physical %u KB", unsigned(vglMemFree(VGL_MEM_RAM) / 1024), unsigned(vglMemFree(VGL_MEM_VRAM) / 1024),
        unsigned(vglMemFree(VGL_MEM_PHYCONT) / 1024));
    frameStats = {};
    reportStart = now;
    reportFrames = longestFrame = 0;
}

std::atomic<uint32_t> sentAt[4], restTime{0}, restCount{0};
uint32_t picturesSent = 0, picturesDone = 0;  // Each used by one thread only

void pictureDone(void*) {  // On the thread that shows the pictures, when the GPU has finished one
    const uint32_t rest = static_cast<uint32_t>(micros()) - sentAt[picturesDone++ % 4].load();
    addTime(Part::Rest, rest);
    if (options.seconds) {
        static uint64_t start = 0;
        static uint32_t count = 0, longest = 0, sum = 0;
        count++;
        sum += rest;
        longest = std::max(longest, rest);
        if (const uint64_t now = micros(); now - start >= 1000000) {
            log("second: %u pictures, rest %.1f, longest %.1f", unsigned(count), sum / 1000.0 / count, longest / 1000.0);
            start = now;
            count = longest = sum = 0;
        }
    }
    restTime.fetch_add(rest);
    restCount.fetch_add(1);
}

void initGl() {
    vglSetCircularPoolSize(24 * 1024 * 1024);
    vglSetParamBufferSize(8 * 1024 * 1024);
    vglUseTripleBuffering(GL_TRUE);
    vglSetupRenderTargetScenesNum(1, 8);  // The picture is drawn in many passes, and none shall wait for the one before
    // Leaves memory for the shader compiler, sound and the threads
    vglInitWithCustomThreshold(0, 960, 544, 20 * 1024 * 1024, 0, 0, 0, SCE_GXM_MULTISAMPLE_NONE);
    vglSetDisplayCallback(pictureDone);
    vglWaitVblankStart(GL_TRUE);  // Only the thread that shows the pictures waits
    log("clocks: CPU %d, GPU %d, bus %d, crossbar %d MHz", scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency(),
        scePowerGetBusClockFrequency(), scePowerGetGpuXbarClockFrequency());
    log("vitaGL is ready, free: RAM %u KB, CDRAM %u KB, physical %u KB", unsigned(vglMemFree(VGL_MEM_RAM) / 1024),
        unsigned(vglMemFree(VGL_MEM_VRAM) / 1024), unsigned(vglMemFree(VGL_MEM_PHYCONT) / 1024));
    initRenderer();
}

void endFrameOnGl() {
    Timed time(Part::End);
    {
        Timed caches(Part::EndCaches);
        aurora::gx::texture::end_frame();
    }
    endFrame();
    static int frames = 0;
    if (options.trace == 3) {
        for (unsigned i = 0; i < vgl_scene_count; i++) {
            const auto& e = vgl_scenes[i];
            if (e.width != 960) continue;
            static unsigned sum = 0, pictures = 0;
            sum += e.us;
            if (++pictures == 4) {
                log("first %d: %.2f ms, program %u, %u indices, state %x", traceLimit, sum / 4000.0, e.tag >> 20, e.tag & 0xfffff, e.state);
                sum = pictures = 0;
                traceLimit = traceLimit >= traceTo ? traceFrom : traceLimit + traceStep;
            }
            break;
        }
        traceDraws = 0;
    }
    if (options.trace == 4 && traceSplit) {  // The picture after a very long one, draw by draw
        traceSplit = false;
        std::string all;
        for (unsigned i = 0; i < vgl_scene_count; i++) {
            const auto& e = vgl_scenes[i];
            char text[100];
            snprintf(text, sizeof(text), "scene %u: %ux%u draws %d, %.2f ms, program %u, %u indices, state %x\n", i, e.width, e.height, int(e.draws), e.us / 1000.0,
                     e.tag >> 20, e.tag & 0xfffff, e.state);
            all += text;
        }
        static int number = 0;
        const std::string name = fmt::format(DATA_DIR "/scenes{}.txt", number++ % 8);
        const SceUID file = sceIoOpen(name.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        sceIoWrite(file, all.data(), all.size());
        sceIoClose(file);
        log("split picture %d", number - 1);
        vgl_scene_count = 0;
        return;
    }
    if (options.trace == 4) {  // Every picture that took long, with its passes
        unsigned total = 0;
        for (unsigned i = 0; i < vgl_scene_count; i++) total += vgl_scenes[i].us;
        static int number = 0;
        number++;
        static int calm = 0;
        if (total > 41000 && ++calm > 25) calm = 0, traceSplit = true;
        if (total > 24000) {
            std::string all;
            for (unsigned i = 0; i < vgl_scene_count; i++) {
                const auto& e = vgl_scenes[i];
                char text[60];
                snprintf(text, sizeof(text), " %ux%u:%d=%.1f", e.width, e.height, int(e.draws), e.us / 1000.0);
                all += text;
            }
            log("picture %d: %.1f ms |%s", number, total / 1000.0, all.c_str());
        }
        vgl_scene_trace = 1;
        vgl_scene_count = 0;
        return;
    }
    if (options.trace && ++frames % (options.trace == 2 ? 40 : 60) == 0) {
        std::string all;
        unsigned total = 0;
        for (unsigned i = 0; i < vgl_scene_count; i++) {
            const auto& e = vgl_scenes[i];
            char text[100];
            snprintf(text, sizeof(text), "scene %u: %ux%u draws %d, %.2f ms, program %u, %u indices, state %x\n", i, e.width, e.height, int(e.draws), e.us / 1000.0,
                     e.tag >> 20, e.tag & 0xfffff, e.state);
            all += text;
            total += e.us;
        }
        log("scenes: %.1f ms", total / 1000.0);
        const SceUID file = sceIoOpen(DATA_DIR "/scenes.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        sceIoWrite(file, all.data(), all.size());
        sceIoClose(file);
    }
    vgl_scene_trace = options.trace;
    vgl_scene_count = 0;
}
}  // namespace

float gpuRest() {
    const uint32_t count = restCount.exchange(0), time = restTime.exchange(0);
    return count ? time / 1000.0f / count : 0.0f;
}

void pictureSent() { sentAt[picturesSent++ % 4].store(static_cast<uint32_t>(micros())); }

void addTime(Part part, uint64_t us) {
    times[static_cast<int>(part)].fetch_add(static_cast<uint32_t>(us), std::memory_order_relaxed);
    totals[static_cast<int>(part)].fetch_add(static_cast<uint32_t>(us), std::memory_order_relaxed);
}

uint32_t totalTime(Part part) { return totals[static_cast<int>(part)].load(std::memory_order_relaxed); }

void initSystem() {
    scePowerSetArmClockFrequency(options.clock);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
}
}  // namespace vita

// --- Aurora ----------------------------------------------------------------------------------------------------------

namespace aurora::window {
AuroraWindowSize get_window_size() {
    AuroraWindowSize size{};
    size.width = size.native_fb_width = 960;
    size.height = size.native_fb_height = 544;
    size.fb_width = vita::options.width;
    size.fb_height = vita::options.height;
    size.scale = 1.f;
    return size;
}
void request_frame_buffer_resize() {}
void set_frame_buffer_scale(float) {}
void set_frame_buffer_aspect_fit(bool) {}
void set_title(const char*) {}
void set_fullscreen(bool) {}
bool get_fullscreen() { return true; }
void set_window_size(uint32_t, uint32_t) {}
void set_window_position(uint32_t, uint32_t) {}
void center_window() {}
SDL_Window* get_sdl_window() { return nullptr; }
}  // namespace aurora::window

namespace aurora::texture {
bool has_replacement(const GXTexObj*, const GXTlutObj*) { return false; }
}  // namespace aurora::texture

void AuroraOSInitMemory();

extern "C" {
AuroraInfo aurora_initialize(int, char**, const AuroraConfig* config) {
    aurora::g_config = *config;
    aurora::gx::fifo::init();
    vita::onGl(vita::initGl, true);
    aurora::gx::initialize();
    AuroraInfo info{};
    info.backend = BACKEND_OPENGLES;
    info.userPath = config->userPath;
    info.cachePath = config->cachePath;
    info.windowSize = aurora::window::get_window_size();
    return info;
}

void aurora_shutdown() {}

const AuroraEvent* aurora_update() {
    static AuroraEvent none{};
    none.type = AURORA_NONE;
    aurora::gx::update();
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
    return &none;
}

bool aurora_begin_frame() {
    aurora::gx::fifo::begin_frame();
    return true;
}

void aurora_end_frame() {
    vita::endStream(vita::endFrameOnGl);
    aurora::gx::fifo::end_frame();
    if (vita::options.profile) {
        vita::report();
    }
}

void aurora_set_log_level(AuroraLogLevel) {}
void aurora_set_pause_on_focus_lost(bool) {}
void aurora_set_background_input(bool) {}
void aurora_set_resampler(AuroraSampler) {}
AuroraBackend aurora_get_backend() { return BACKEND_OPENGLES; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
    static const AuroraBackend backends[] = {BACKEND_OPENGLES};
    *count = 1;
    return backends;
}
const AuroraStats* aurora_get_stats() {
    static AuroraStats stats{};
    return &stats;
}
float aurora_get_fps() { return 30.f; }

// --- Video interface -------------------------------------------------------------------------------------------------

static GXRenderModeObj sRenderMode;
static bool sHasRenderMode = false;

void VIInit() {}
void VIConfigure(const GXRenderModeObj* rm) { aurora::vi::configure(rm); }
void VIConfigurePan(u16, u16, u16, u16) {}
u32 VIGetTvFormat() { return 0; }
void VIFlush() {}
void VISetWindowTitle(const char*) {}
void VISetWindowFullscreen(bool) {}
bool VIGetWindowFullscreen() { return true; }
void VISetWindowSize(uint32_t, uint32_t) {}
void VISetWindowPosition(uint32_t, uint32_t) {}
void VICenterWindow() {}
void VISetFrameBufferScale(float) {}
}

namespace aurora::vi {
void configure(const GXRenderModeObj* rm) noexcept {
    sHasRenderMode = rm != nullptr;
    if (rm) sRenderMode = *rm;
}
Vec2<uint32_t> configured_fb_size() noexcept {
    if (!sHasRenderMode) {
        return {640, 480};
    }
    return {sRenderMode.fbWidth, sRenderMode.efbHeight};
}
}  // namespace aurora::vi

// --- Controller ------------------------------------------------------------------------------------------------------

namespace {
bool sMotion = false;

// ux0:data/dusklight/pad.txt: "buttons lx ly rx ry", the buttons in hex as in SceCtrlButtons, sticks 0 to 255
// ux0:data/dusklight/play.txt: "from to buttons lx ly rx ry" per line, in ms since the start
struct Input {
    uint32_t from, to;
    unsigned buttons, lx, ly, rx, ry;
};
std::vector<Input> inputs;
struct Shot {
    uint32_t at;
    char name[32];
    int count = 1;
};
std::vector<Shot> shots;  // "S ms name": what is on the screen then goes to shots/name.raw. "S ms name*8": eight in a row

int shotThread(SceSize, void*) {
    constexpr uint32_t copySize = 960 * 544 * 4;  // The lines have no gaps
    int most = 1;
    for (const auto& shot : shots) most = std::max(most, shot.count);
    uint8_t* const copies = static_cast<uint8_t*>(memalign(64, copySize * most));
    if (!copies) return sceKernelExitDeleteThread(0);
    for (const auto& shot : shots) {
        const int64_t wait = shot.at * 1000ll - static_cast<int64_t>(vita::micros());
        if (wait > 0) sceKernelDelayThread(wait);
        SceDisplayFrameBuf buffer{};
        buffer.size = sizeof(buffer);
        if (sceDisplayGetFrameBuf(&buffer, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !buffer.base) continue;
        std::string times;
        for (int n = 0; n < shot.count; n++) {
            const void* const before = buffer.base;  // One that has just come stays long enough to be copied
            for (int i = 0; i < 1000 && buffer.base == before; i++) {
                sceKernelDelayThread(500);
                sceDisplayGetFrameBuf(&buffer, SCE_DISPLAY_SETBUF_NEXTFRAME);
            }
            times += " " + std::to_string(sceDisplayGetVcount());
            sceDmacMemcpy(copies + n * copySize, buffer.base, copySize);
        }
        if (shot.count > 1) vita::log("pictures %s at the display's refreshes%s", shot.name, times.c_str());
        const std::string path = std::string(DATA_DIR "/shots/") + shot.name + ".raw";
        const SceUID file = sceIoOpen((path + ".part").c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        sceIoWrite(file, copies, copySize * shot.count);
        sceIoClose(file);
        sceIoRename((path + ".part").c_str(), path.c_str());
    }
    return sceKernelExitDeleteThread(0);
}

std::vector<std::pair<uint32_t, int>> effectChanges;

void readInputs() {
    const SceUID file = sceIoOpen(DATA_DIR "/play.txt", SCE_O_RDONLY, 0);
    if (file < 0) return;
    std::string text(sceIoLseek32(file, 0, SCE_SEEK_END), 0);
    sceIoLseek32(file, 0, SCE_SEEK_SET);
    sceIoRead(file, text.data(), text.size());
    sceIoClose(file);
    for (size_t at = 0; at < text.size(); at = text.find('\n', at) == std::string::npos ? text.size() : text.find('\n', at) + 1) {
        Input i{};
        Shot shot{};
        unsigned from;
        int mask;
        if (sscanf(text.c_str() + at, "E %u %d", &from, &mask) == 2) {
            effectChanges.push_back({from, mask});
            continue;
        }
        if (sscanf(text.c_str() + at, "S %u %31[^*\n]*%d", &shot.at, shot.name, &shot.count) >= 2) {
            shots.push_back(shot);
            continue;
        }
        if (sscanf(text.c_str() + at, "%u %u %x %u %u %u %u", &i.from, &i.to, &i.buttons, &i.lx, &i.ly, &i.rx, &i.ry) == 7) inputs.push_back(i);
    }
    if (!shots.empty()) {
        sceIoMkdir(DATA_DIR "/shots", 0777);
        sceKernelStartThread(sceKernelCreateThread("shots", shotThread, 100, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr), 0, nullptr);
    }
}

void remotePad(SceCtrlData& pad) {
    static bool first = true;
    static size_t next = 0;
    if (first) {
        first = false;
        readInputs();
    }
    while (!effectChanges.empty() && effectChanges.front().first <= vita::micros() / 1000) {
        vita::testEffects = effectChanges.front().second;
        vita::log("effects %d", vita::testEffects);
        effectChanges.erase(effectChanges.begin());
    }
    if (!inputs.empty()) {
        const uint32_t now = vita::micros() / 1000;
        while (next < inputs.size() && inputs[next].to <= now) next++;
        if (next < inputs.size() && inputs[next].from <= now) {
            const auto& i = inputs[next];
            pad.buttons |= i.buttons;
            pad.lx = i.lx;
            pad.ly = i.ly;
            pad.rx = i.rx;
            pad.ry = i.ry;
        }
        return;
    }
    static SceCtrlData held{};
    static int count = 0;
    static bool active = false;
    if (count++ % 3 == 0) {
        char text[64] = {};
        const SceUID file = sceIoOpen(DATA_DIR "/pad.txt", SCE_O_RDONLY, 0);
        active = false;
        if (file >= 0) {
            sceIoRead(file, text, sizeof(text) - 1);
            sceIoClose(file);
            unsigned buttons = 0, lx = 128, ly = 128, rx = 128, ry = 128;
            active = sscanf(text, "%x %u %u %u %u", &buttons, &lx, &ly, &rx, &ry) >= 1;
            held.buttons = buttons;
            held.lx = lx;
            held.ly = ly;
            held.rx = rx;
            held.ry = ry;
        }
    }
    if (active) {
        pad.buttons |= held.buttons;
        pad.lx = held.lx;
        pad.ly = held.ly;
        pad.rx = held.rx;
        pad.ry = held.ry;
    }
}

// Taps on the right half of the rear touchpad since the last call. The fingers that hold the Vita rest there or slide:
// only a short touch in one place counts.
int rearTaps() {
    struct Touch {
        uint64_t since;
        int16_t x, y;
        bool active, valid, seen;
    };
    static Touch touches[256];  // By number of the touch
    static uint64_t last = 0;
    SceTouchData samples[8];
    const int count = sceTouchPeek(SCE_TOUCH_PORT_BACK, samples, std::size(samples));
    if (count <= 0) return 0;
    std::sort(samples, samples + count, [](const auto& a, const auto& b) { return a.timeStamp < b.timeStamp; });
    int taps = 0;
    for (int n = 0; n < count; n++) {
        const SceTouchData& s = samples[n];
        if (s.timeStamp <= last) continue;
        last = s.timeStamp;
        for (auto& t : touches) t.seen = false;
        for (unsigned i = 0; i < std::min<unsigned>(s.reportNum, SCE_TOUCH_MAX_REPORT); i++) {
            const SceTouchReport& r = s.report[i];
            Touch& t = touches[r.id];
            if (!t.active) t = {s.timeStamp, r.x, r.y, true, r.x >= 1920 / 2, false};
            t.seen = true;
            if (std::abs(r.x - t.x) > 150 || std::abs(r.y - t.y) > 150) t.valid = false;
        }
        for (auto& t : touches) {
            if (t.active && !t.seen) {
                t.active = false;
                if (t.valid && s.timeStamp - t.since < 300'000) taps++;
            }
        }
    }
    return taps;
}

s8 stick(uint8_t value, bool flip) {
    const int v = value - 128;
    return static_cast<s8>(std::clamp(flip ? -v : v, -127, 127));
}

void clampTrigger(u8& value) {
    value = value <= 30 ? 0 : std::min<int>(value, 180) - 30;
}

// The octagon of the GameCube's stick
void clampStick(s8& px, s8& py, int max, int xy, int min) {
    int x = std::abs(px), y = std::abs(py);
    const int signX = px < 0 ? -1 : 1, signY = py < 0 ? -1 : 1;
    x = x <= min ? 0 : x - min;
    y = y <= min ? 0 : y - min;
    if (x == 0 && y == 0) {
        px = py = 0;
        return;
    }
    if (xy * y <= xy * x) {
        const int d = xy * x + (max - xy) * y;
        if (xy * max < d) {
            x = xy * max * x / d;
            y = xy * max * y / d;
        }
    } else {
        const int d = xy * y + (max - xy) * x;
        if (xy * max < d) {
            x = xy * max * x / d;
            y = xy * max * y / d;
        }
    }
    px = signX * x;
    py = signY * y;
}
}  // namespace

extern "C" {
u32 SIProbe(s32 chan) { return chan == 0 ? SI_GC_CONTROLLER : SI_ERROR_NO_RESPONSE; }

BOOL PADInit() { return TRUE; }
BOOL PADReset(u32) { return TRUE; }
BOOL PADRecalibrate(u32) { return TRUE; }
void PADSetSpec(u32) {}
void PADSetAnalogMode(u32) {}
void PADControlMotor(u32, u32) {}
void PADControlAllMotors(const u32*) {}

u32 PADRead(PADStatus* status) {
    memset(status, 0, sizeof(PADStatus) * PAD_CHANMAX);
    for (int i = 1; i < PAD_CHANMAX; i++) {
        status[i].err = PAD_ERR_NO_CONTROLLER;
    }
    SceCtrlData pad{};
    pad.lx = pad.ly = pad.rx = pad.ry = 128;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    if (vita::options.remote) {
        remotePad(pad);
    }
    static const struct {
        uint32_t vita;
        u16 cube;
    } map[] = {
        {SCE_CTRL_CROSS, PAD_BUTTON_A},   {SCE_CTRL_CIRCLE, PAD_BUTTON_B},   {SCE_CTRL_SQUARE, PAD_BUTTON_X},
        {SCE_CTRL_TRIANGLE, PAD_BUTTON_Y}, {SCE_CTRL_START, PAD_BUTTON_START}, {SCE_CTRL_L3 /* only from play.txt */, PAD_TRIGGER_Z},
        {SCE_CTRL_UP, PAD_BUTTON_UP},     {SCE_CTRL_DOWN, PAD_BUTTON_DOWN},  {SCE_CTRL_LEFT, PAD_BUTTON_LEFT},
        {SCE_CTRL_RIGHT, PAD_BUTTON_RIGHT}, {SCE_CTRL_LTRIGGER, PAD_TRIGGER_L}, {SCE_CTRL_RTRIGGER, PAD_TRIGGER_R},
    };
    PADStatus& out = status[0];
    for (const auto& m : map) {
        if (pad.buttons & m.vita) out.button |= m.cube;
    }
    // Z is a tap on the right half of the rear touchpad: pressed for one step of the game, then released for one
    static int taps = 0;
    static bool tapped = false;
    taps = std::min(taps + rearTaps(), 2);
    tapped = !tapped && taps > 0;
    if (tapped) {
        taps--;
        out.button |= PAD_TRIGGER_Z;
    }
    dusk::setVirtualActionBind(dusk::ActionBinds::FIRST_PERSON_CAMERA, 0, pad.buttons & SCE_CTRL_SELECT, vita::options.freeCamera);
    // Touching the upper right corner of the screen is Z as well
    SceTouchData touch{};
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
        for (unsigned i = 0; i < touch.reportNum; i++) {
            if (touch.report[i].x > 1920 * 2 / 3 && touch.report[i].y < 1088 / 2) out.button |= PAD_TRIGGER_Z;
        }
    }
    out.triggerLeft = pad.buttons & SCE_CTRL_LTRIGGER ? 255 : 0;
    out.triggerRight = pad.buttons & SCE_CTRL_RTRIGGER ? 255 : 0;
    out.stickX = stick(pad.lx, false);
    out.stickY = stick(pad.ly, true);
    out.substickX = stick(pad.rx, false);
    out.substickY = stick(pad.ry, true);
    return 0;
}

void PADClamp(PADStatus* status) {
    for (int i = 0; i < PAD_CHANMAX; i++) {
        if (status[i].err != PAD_ERR_NONE) continue;
        clampStick(status[i].stickX, status[i].stickY, 72, 40, 15);
        clampStick(status[i].substickX, status[i].substickY, 59, 31, 15);
        clampTrigger(status[i].triggerLeft);
        clampTrigger(status[i].triggerRight);
    }
}
void PADClampCircle(PADStatus* status) { PADClamp(status); }

u32 PADCount() { return 1; }
s32 PADGetIndexForPort(u32 port) { return port == 0 ? 0 : -1; }
void PADSetPortForIndex(u32, u32) {}
void PADClearPort(u32) {}
const char* PADGetName(u32) { return "PS Vita"; }
const char* PADGetNameForControllerIndex(u32) { return "PS Vita"; }
void PADBlockInput(bool) {}
void PADSetVirtualStatus(u32, const PADStatus*) {}
void PADClearVirtualStatus(u32) {}
void PADSerializeMappings() {}
BOOL PADSetColor(u32, u8, u8, u8) { return FALSE; }
BOOL PADHasLED(u32) { return FALSE; }
struct SDL_Gamepad* PADGetSDLGamepadForIndex(u32) { return nullptr; }
s32 PADGetNativeButtonPressed(u32) { return -1; }
PADDeadZones* PADGetDeadZones(u32) {
    static PADDeadZones zones{};
    return &zones;
}
PADButtonMapping* PADGetButtonMappings(u32, u32* count) {
    if (count) *count = 0;
    return nullptr;
}
PADAxisMapping* PADGetAxisMappings(u32, u32* count) {
    if (count) *count = 0;
    return nullptr;
}
PADKeyButtonBinding* PADGetKeyButtonBindings(u32, u32* count) {
    if (count) *count = 0;
    return nullptr;
}
PADControllerType PADGetControllerType(u32) { return PAD_TYPE_PS4; }

BOOL PADHasSensor(u32 port, PADSensorType sensor) { return port == 0 && (sensor == PAD_SENSOR_GYRO || sensor == PAD_SENSOR_ACCEL); }
BOOL PADSetSensorEnabled(u32, PADSensorType, BOOL enabled) {
    if (enabled && !sMotion) {
        sceMotionStartSampling();
        sMotion = true;
    }
    return TRUE;
}
BOOL PADGetSensorData(u32, PADSensorType sensor, f32* data, int count) {
    SceMotionState state;
    if (!sMotion || count < 3 || sceMotionGetState(&state) < 0) {
        return FALSE;
    }
    // A controller lies in the hands, the Vita stands: up is out of the screen
    const auto& v = sensor == PAD_SENSOR_GYRO ? state.angularVelocity : state.acceleration;
    const float scale = sensor == PAD_SENSOR_GYRO ? 1.f : -9.80665f;
    data[0] = v.x * scale;
    data[1] = v.z * scale;
    data[2] = -v.y * scale;
    return TRUE;
}
}

// --- The parts of SDL that the game uses -----------------------------------------------------------------------------

struct SDL_AudioStream {
    SDL_AudioStreamCallback callback;
    SceUID thread;
    std::atomic<bool> paused{true}, quit{false};
    float* ring;  // What the callback has delivered
    uint32_t have = 0, capacity = 0;
};

namespace {
constexpr int Grain = 512;
}

static int audioThread(SceSize, void* argument) {
    auto* stream = *static_cast<SDL_AudioStream**>(argument);
    const int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, Grain, vita::options.audioRate, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        vita::log("no sound: 0x%08x", port);
        return 0;
    }
    alignas(64) static int16_t buffers[2][Grain * 2];
    int current = 0;
    const uint32_t wanted = vita::options.record * vita::options.audioRate * 4;
    uint32_t recorded = 0;
    auto* record = wanted ? static_cast<uint8_t*>(malloc(wanted)) : nullptr;
    while (!stream->quit) {
        const uint64_t start = vita::micros();
        int16_t* out = buffers[current];
        current ^= 1;
        if (stream->paused) {
            memset(out, 0, sizeof(buffers[0]));
        } else {
            constexpr uint32_t need = Grain * 2;
            while (stream->have < need) {
                const uint32_t before = stream->have;
                stream->callback(nullptr, stream, (need - before) * sizeof(float), (need - before) * sizeof(float));
                if (stream->have == before) break;
            }
            const uint32_t count = std::min(stream->have, need);
            for (uint32_t i = 0; i < count; i++) {
                out[i] = static_cast<int16_t>(std::clamp(stream->ring[i] * 32767.f, -32768.f, 32767.f));
            }
            memset(out + count, 0, (need - count) * 2);
            stream->have -= count;
            memmove(stream->ring, stream->ring + count, stream->have * sizeof(float));
        }
        const uint32_t took = vita::micros() - start;
        vita::soundCount++;
        vita::soundTotal += took;
        if (took > vita::soundLongest) vita::soundLongest = took;
        if (took > Grain * 1000000ull / vita::options.audioRate) vita::soundLate++;
        if (record && !stream->paused) {
            const uint32_t n = std::min<uint32_t>(sizeof(buffers[0]), wanted - recorded);
            memcpy(record + recorded, out, n);
            recorded += n;
            if (recorded == wanted) {
                const SceUID file = sceIoOpen(DATA_DIR "/sound.raw", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
                sceIoWrite(file, record, wanted);
                sceIoClose(file);
                free(record);
                record = nullptr;
                vita::log("sound.raw is complete");
            }
        }
        sceAudioOutOutput(port, out);
    }
    sceAudioOutReleasePort(port);
    return 0;
}

extern "C" {
bool SDL_Init(SDL_InitFlags) { return true; }
void SDL_QuitSubSystem(SDL_InitFlags) {}
Uint64 SDL_GetTicksNS() { return sceKernelGetProcessTimeWide() * 1000; }
void SDL_DelayPrecise(Uint64 ns) {
    const uint64_t end = sceKernelGetProcessTimeWide() + ns / 1000;
    for (;;) {
        const int64_t left = static_cast<int64_t>(end - sceKernelGetProcessTimeWide());
        if (left <= 0) return;
        sceKernelDelayThread(std::max<int64_t>(left, 50));
    }
}

SDL_AudioStream* SDL_OpenAudioDeviceStream(SDL_AudioDeviceID, const SDL_AudioSpec*, SDL_AudioStreamCallback callback, void*) {
    auto* stream = new SDL_AudioStream{};
    stream->callback = callback;
    stream->capacity = 32768;
    stream->ring = static_cast<float*>(malloc(stream->capacity * sizeof(float)));
    // Above everything else, on a core the game does not use
    stream->thread = sceKernelCreateThread("audio", audioThread, 70, 256 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    sceKernelStartThread(stream->thread, sizeof(stream), &stream);
    return stream;
}
bool SDL_PutAudioStreamData(SDL_AudioStream* stream, const void* data, int length) {
    const uint32_t count = std::min<uint32_t>(length / sizeof(float), stream->capacity - stream->have);
    memcpy(stream->ring + stream->have, data, count * sizeof(float));
    stream->have += count;
    return true;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream* stream) {
    stream->paused = !vita::options.audio;
    return true;
}
bool SDL_PauseAudioStreamDevice(SDL_AudioStream* stream) {
    stream->paused = true;
    return true;
}
void SDL_DestroyAudioStream(SDL_AudioStream* stream) {
    stream->quit = true;
    sceKernelWaitThreadEnd(stream->thread, nullptr, nullptr);
    free(stream->ring);
    delete stream;
}
}
