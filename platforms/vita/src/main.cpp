// Start of the game and its main loop, instead of src/m_Do/m_Do_main.cpp and src/dusk/main.cpp.
#include "platform.hpp"
#include "helpers/batch.hpp"
#include "helpers/vita_jobs.h"
#include "helpers/vita_settings.h"
#include "helpers/vita_slide.h"

#include "m_Do/m_Do_main.h"

#include "DynamicLink.h"
#include "JSystem/JFramework/JFWSystem.h"
#include "JSystem/JKernel/JKRSolidHeap.h"
#include "JSystem/JUtility/JUTConsole.h"
#include "SSystem/SComponent/c_API_graphic.h"
#include "c/c_dylink.h"
#include "JSystem/JFramework/JFWSystem.h"
#include "JSystem/JUtility/JUTResFont.h"
#include "d/d_com_inf_game.h"
#include "d/d_item.h"
#include "d/d_menu_window.h"
#include "f_ap/f_ap_game.h"
#include "f_op/f_op_msg.h"
#include "m_Do/m_Do_MemCard.h"
#include "m_Do/m_Do_Reset.h"
#include "m_Do/m_Do_controller_pad.h"
#include "m_Do/m_Do_dvd_thread.h"
#include "m_Do/m_Do_ext.h"
#include "m_Do/m_Do_ext2.h"
#include "m_Do/m_Do_graphic.h"
#include "m_Do/m_Do_machine.h"

#include "dusk/audio/DuskAudioSystem.h"
#include "dusk/audio/DuskDsp.hpp"
#include "dusk/config.hpp"
#include "dusk/dusk.h"
#include "dusk/game_clock.h"
#include "dusk/game_combos.h"
#include "dusk/gyro.h"
#include "dusk/interp/frame_interpolation.h"
#include "dusk/logging.h"
#include "dusk/mod_loader.hpp"
#include "dusk/main.h"
#include "dusk/os.h"
#include "dusk/settings.h"
#include "dusk/ui/prelaunch.hpp"
#include "dusk/version.hpp"

#include <aurora/aurora.h>
#include <aurora/dvd.h>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

extern "C" {
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;
int _newlib_heap_size_user = 188 * 1024 * 1024;
}

DUSK_GAME_DATA s8 mDoMain::developmentMode = -1;
DUSK_GAME_DATA OSTime mDoMain::sPowerOnTime;
DUSK_GAME_DATA OSTime mDoMain::sHungUpTime;
DUSK_GAME_DATA u32 mDoMain::memMargin = 0xFFFFFFFF;
DUSK_GAME_DATA char mDoMain::COPYDATE_STRING[18] = "??/??/?? ??:??:??";
const int audioHeapSize = 0x14D800 * 2;

AuroraInfo auroraInfo;

s32 LOAD_COPYDATE(void*) { return 1; }

static u8 selectedLanguage;
u8 OSGetLanguage() { return selectedLanguage; }

bool JKRHeap::dump_sort() { return true; }

namespace {
bool skipDiscarded = true;  // jobs=0 or 1 in args.txt: draw them, to compare
float startTime = -1;  // With stage=: hour of the day, for tests
bool equip = false;  // With stage=: Link has what he needs for the bosses, for tests
std::string isoPath = DATA_DIR "/game.iso";

#define SETTINGS_FILE DATA_DIR "/settings.txt"  // Written by the options of the game

// SETTINGS_FILE and ux0:data/dusklight/args.txt, a setting in every line: width=720, stage=F_SP103,0,0,-1, effects=0
void readArguments(const char* path) {
    const SceUID file = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (file < 0) {
        return;
    }
    char text[4096];
    const int size = sceIoRead(file, text, sizeof(text) - 1);
    sceIoClose(file);
    text[std::max(size, 0)] = 0;
    for (char* line = strtok(text, "\r\n"); line; line = strtok(nullptr, "\r\n")) {
        char* value = strchr(line, '=');
        if (!value || line[0] == '#') {
            continue;
        }
        *value++ = 0;
        const std::string name = line;
        const int number = atoi(value);
        vita::log("%s = %s", line, value);
        if (name == "width") vita::options.width = number;
        else if (name == "height") vita::options.height = number;
        else if (name == "counts") vita::options.counts = number;
        else if (name == "record") vita::options.record = number;
        else if (name == "audio") vita::options.audio = number != 0;
        else if (name == "profile") vita::options.profile = number != 0;
        else if (name == "remote") vita::options.remote = number != 0;
        else if (name == "clock") vita::options.clock = number;
        else if (name == "vsc") vita::options.vsc = number;
        else if (name == "trace") {
            vita::options.trace = number;
            if (number > 1000) {  // 3150185: like 3, but every draw from 150 to 185
                vita::options.trace = 3;
                vita::traceFrom = vita::traceLimit = number / 1000 % 1000;
                vita::traceTo = number % 1000;
                vita::traceStep = 1;
            }
            vita::detailTimes = number != 0;
        }
        else if (name == "jobs") vita::jobs::enabled = number & 1, skipDiscarded = number & 2, vita::jobs::disabled = number >> 2;
        else if (name == "buffers") vita::mostFrameBuffers = number;
        else if (name == "fps") vita::options.fps = number;
        else if (name == "effects") vita::options.effects = number;
        else if (name == "seconds") vita::options.seconds = number != 0;
        else if (name == "bloom") {
            vita::manyPasses = number == 3;
            vita::options.bloom = std::min<int>(number, 2);
        }
        else if (name == "shadows") vita::options.shadows = number;
        else if (name == "samples") vita::options.samples = number;
        else if (name == "fast") vita::fastMode = number, vita::applyFast();
        else if (name == "showfps") vita::options.showFps = number != 0;
        else if (name == "stick") vita::options.freeCamera = number != 0;
        else if (name == "language") vita::options.language = number;
        else if (name == "log") vita::logLevel(number);
        else if (name == "iso") isoPath = value;
        else if (name == "develop") mDoMain::developmentMode = number, dusk::OSReportReallyForceEnable = number != 0;
        else if (name == "time") startTime = float(atof(value));
        else if (name == "equip") equip = number != 0;
        else if (name == "save") dusk::SaveRequested = number;
        else if (name == "stage") {
            char stage[16] = {};
            int room = 0, point = 0, layer = -1;
            sscanf(value, "%15[^,],%d,%d,%d", stage, &room, &point, &layer);
            dusk::StageRequested = {stage, true, static_cast<s8>(room), static_cast<s16>(point), static_cast<s8>(layer)};
        } else if (name.find('.') != std::string::npos) {
            dusk::config::load_arg_override(name, value);
        }
    }
}

void defaults() {
    auto& s = dusk::getSettings();
    s.game.enableTextureReplacements.setValue(false);
    s.game.enableHighQualityMinimapTextures.setValue(false);
    s.game.enableFrameInterpolation.setValue(dusk::FrameInterpMode::Off);
    s.game.enableTouchControls.setValue(false);
    s.game.enableMenuPointer.setValue(false);
    s.game.hideTvSettingsScreen.setValue(true);
    s.backend.wasPresetChosen.setValue(true);
    s.audio.masterVolume.setValue(100);  // The Vita has buttons for it
    s.audio.outputMode.setValue(dusk::AudioOutputMode::StereoSpeakers);
}

void giveEquipment() {
    for (int item : {dItemNo_WEAR_KOKIRI_e, dItemNo_WEAR_ZORA_e, dItemNo_SWORD_e, dItemNo_MASTER_SWORD_e, dItemNo_HYLIA_SHIELD_e,
                     dItemNo_BOOMERANG_e, dItemNo_KANTERA_e, dItemNo_SPINNER_e, dItemNo_HVY_BOOTS_e, dItemNo_BOW_e, dItemNo_HAWK_EYE_e,
                     dItemNo_IRONBALL_e, dItemNo_COPY_ROD_e, dItemNo_HOOKSHOT_e, dItemNo_W_HOOKSHOT_e, dItemNo_BOMB_IN_BAG_e}) {
        execItemGet(static_cast<u8>(item));
    }
    dComIfGs_setSelectEquipClothes(dItemNo_WEAR_KOKIRI_e);
    dComIfGs_setSelectEquipSword(dItemNo_MASTER_SWORD_e);
    dComIfGs_setSelectEquipShield(dItemNo_HYLIA_SHIELD_e);
    dComIfGs_setMaxLife(100);
    dComIfGs_setLife(80);
}

void showBetween(bool on) {
    dusk::getSettings().game.enableFrameInterpolation.setValue(on ? dusk::FrameInterpMode::Unlimited : dusk::FrameInterpMode::Off);
}

// Shows 60 pictures per second where the Vita keeps up with it, and 30 everywhere else: an even 30 looks better than
// something between. Each second it looks at what the last one took.
class FrameRate {
public:
    void frame(int steps, bool interpolating) {
        frames++;
        this->steps += steps;
        const uint64_t now = vita::micros();
        const uint64_t passed = now - start;
        if (passed < 1000000) {
            return;
        }
        const char* stage = dComIfGp_getStartStageName();
        if (strncmp(stage, lastStage, sizeof(lastStage) - 1) != 0) {
            strncpy(lastStage, stage, sizeof(lastStage) - 1);
            pause = 8;
            waits = good = 0;
        }
        const float game = used(vita::Part::Game, 0), step = used(vita::Part::Steps, 1), gx = used(vita::Part::Gx, 2);
        const float fps = frames * 1e6f / passed;
        if (frames != 0 && this->steps != 0 && passed < 1500000) {
            const float perStep = step / this->steps, perDraw = (game - step) / frames, perPicture = gx / frames;
            if (interpolating) {
                bad = fps < 54.0f ? bad + 1 : 0;
                if (fps < 48.0f || bad == 3) {
                    change(false, fps, perStep, perDraw, perPicture);
                    waits = pause;
                    pause = std::min(pause * 2, 64);
                } else if (bad == 0 && ++good > 30) {
                    pause = 8;
                }
            } else if (waits > 0) {
                waits--;
            } else {
                // Moving everything on a little takes the game thread about a third longer than drawing alone
                good = fps > 29.0f && perPicture > 2.0f && perStep + perDraw * 2.7f < 30.0f && perPicture < 15.8f ? good + 1 : 0;
                if (good == 2) {
                    change(true, fps, perStep, perDraw, perPicture);
                }
            }
        }
        start = now;
        frames = this->steps = 0;
    }

private:
    float used(vita::Part part, int i) {
        const uint32_t now = vita::totalTime(part), difference = now - before[i];
        before[i] = now;
        return difference / 1000.0f;
    }

    void change(bool on, float fps, float step, float draw, float gx) {
        vita::log("%d pictures per second from now on, before %.1f: step %.1f ms, draw %.1f, gx %.1f", on ? 60 : 30, fps, step, draw, gx);
        showBetween(on);
        good = bad = 0;
    }

    uint64_t start = 0;
    uint32_t before[3] = {};
    int frames = 0, steps = 0, good = 0, bad = 0, waits = 0, pause = 8;
    char lastStage[9] = {};
};

// Effects beyond the GameCube, as an alternative to 60 pictures per second
void setEffects(uint32_t effects) {
    auto& game = dusk::getSettings().game;
    const float goal = effects & (vita::Occlusion | vita::OcclusionOnly) ? 1.0f : 0.0f;
    vita::occlusion += std::clamp(goal - vita::occlusion, -1.0f / 6, 1.0f / 16);  // Comes slowly, but goes when there is no time
    vita::occlusionOnly = effects & vita::OcclusionOnly;
    vita::waterTakesAll = effects & vita::WaterTakesAll;
    const int bloom = effects & vita::SoftBloom ? 2 : vita::options.bloom, shadows = vita::options.shadows;
    game.bloomMode.setValue(bloom == 0 ? dusk::BloomMode::Off : bloom == 1 ? dusk::BloomMode::Classic : dusk::BloomMode::Dusk);
    game.shadowResolutionMultiplier.setValue(shadows == 2 || (shadows == 0 && effects & vita::FineShadows) ? 2 : 1);
}

// Shows the effects where the GPU has enough time left. It has 33 ms for a picture and starts before the last draws are
// sent, so from about 27 ms after that on the pictures begin to queue up and come late. In a fight that takes a few
// pictures only, so the effects go as soon as it gets tight, and come back after two calm seconds.
class EffectChoice {
public:
    uint32_t frame() {
        const float rest = vita::gpuRest();  // 0 if the GPU has finished no picture since the last one
        const char* stage = dComIfGp_getStartStageName();
        if (strncmp(stage, lastStage, sizeof(lastStage) - 1) != 0) {
            strncpy(lastStage, stage, sizeof(lastStage) - 1);
            pause = 4;
            waits = 0;
            calm = tight = 0;
        }
        const uint64_t now = vita::micros();
        const bool gap = now - last > 200000;  // Something was loaded
        last = now;
        if (gap) {
            calm = tight = 0;
        } else if (rest > 0.0f) {
            picture(rest, now);
        }
        return on || vita::options.effects > 1 ? vita::Occlusion | vita::FineShadows : 0;
    }

private:
    void picture(float rest, uint64_t now) {
        average += (rest - average) / 8;
        if (on) {
            tight = rest > 25.0f ? tight + 1 : 0;
            if (tight < 2) return;
            // If they were there for a while, the next try may come soon
            pause = now - since > 60000000 ? 4 : std::min(pause * 2, 64);
            waits = now + pause * 1000000ull;
        } else {
            calm = rest < 18.0f && average < 15.0f ? calm + 1 : 0;
            if (calm < 60 || now < waits) return;
        }
        on = !on;
        since = now;
        calm = tight = 0;
        vita::log("effects %s, the GPU took %.1f ms after a picture was sent, before %.1f", on ? "on" : "off", rest, average);
    }

    uint64_t last = 0, since = 0, waits = 0;
    float average = 0.0f;
    int calm = 0, tight = 0, pause = 4;
    bool on = false;
    char lastStage[9] = {};
};

// The game always runs with 30 steps per second. With pictures in between (fps=60) it is shown one step late. When drawing takes longer, there are two steps before the next picture.
float picturesPerSecond = 0.0f;

void countPicture() {
    static uint64_t start = 0;
    static int count = 0;
    count++;
    const uint64_t now = vita::micros();
    if (now - start >= 500000) {
        picturesPerSecond = start ? count * 1e6f / (now - start) : 0.0f;
        start = now;
        count = 0;
    }
}

void mainLoop() {
    int fps = -1;
    FrameRate rate;
    EffectChoice choice;
    dusk::game_clock::initialize();
    while (dusk::IsRunning) {
        aurora_update();
        const int wanted = vita::options.fps == 0 && vita::options.effects ? 30 : vita::options.fps;
        if (fps != wanted) {
            fps = wanted;
            showBetween(fps > 30);
        }
        const auto* timing = &dusk::game_clock::advance();
        while (timing->numSimTicks == 0 && !timing->interpolating) {
            sceKernelDelayThread(500);
            timing = &dusk::game_clock::advance();
        }
        const uint64_t pictureStart = vita::micros();
        uint64_t stepsEnd = 0, gameEnd = 0;
        const uint32_t chosen = vita::options.effects ? choice.frame() : 0;
        setEffects(vita::testEffects >= 0 ? vita::testEffects : chosen);
        aurora_begin_frame();
        VIWaitForRetrace();
        dusk::lastFrameAuroraStats = *aurora_get_stats();
        mDoGph_gInf_c::updateRenderSize();
        {
            vita::Timed time(vita::Part::Game);
            vita::betweenSteps = timing->numSimTicks == 0;
            dusk::interp::begin_frame(0.0f);
            for (int i = 0; i < timing->numSimTicks; i++) {
                if (dMw_isCapturePending()) {  // It has to be painted before the next step
                    break;
                }
                vita::moreSteps = skipDiscarded && !timing->interpolating && i + 1 < timing->numSimTicks;
                if (timing->interpolating) {
                    dusk::interp::begin_sim_tick();
                }
                dusk::game_clock::begin_sim_tick();
                mDoCPd_c::read();
                dusk::gyro::read(dusk::game_clock::kSimPeriod);
                dusk::processGameCombos();
                vita::Timed step(vita::Part::Steps);
                fapGm_Execute();
                if (startTime >= 0 && !dusk::StageRequested.set) {
                    dComIfGs_setTime(startTime * 15);
                    startTime = -1;
                }
                if (equip && !dusk::StageRequested.set) {  // The place is chosen, but not loaded yet
                    equip = false;
                    giveEquipment();
                }
                mDoAud_Execute();
                dusk::game_clock::commit_sim_tick();
            }
            stepsEnd = vita::micros();
            dusk::interp::begin_presentation(timing->interpolating ? dusk::game_clock::sample_interpolation_step() : 1.0f);
            fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);
            cAPIGph_Painter();
            dusk::interp::end_presentation();
            gameEnd = vita::micros();
        }
        aurora_end_frame();
        if (vita::options.seconds && vita::micros() - pictureStart > 45000) {
            vita::log("long picture: %d steps %.1f ms, painting %.1f, end %.1f", timing->numSimTicks, (stepsEnd - pictureStart) / 1000.0,
                      (gameEnd - stepsEnd) / 1000.0, (vita::micros() - gameEnd) / 1000.0);
        }
        countPicture();
        if (fps == 0) {
            rate.frame(timing->numSimTicks, timing->interpolating);
        }
        if (vita::options.counts && vita::micros() > vita::options.counts * 1000000ull) {
            vita::options.counts = 0;
            vita::dumpCounts();
        }
    }
}

void runGame() {
    mDoMch_Create();
    for (JKRHeap* heap : {(JKRHeap*)JKRGetRootHeap(), (JKRHeap*)mDoExt_getZeldaHeap(), (JKRHeap*)mDoExt_getGameHeap(),
                          (JKRHeap*)mDoExt_getArchiveHeap(), (JKRHeap*)mDoExt_getJ2dHeap()}) {
        vita::log("heap %s: %u KB, free %u KB", heap->getName(), unsigned(heap->getSize() / 1024), unsigned(heap->getTotalFreeSize() / 1024));
    }
    mDoGph_Create();
    mDoCPd_c::create();
    if (JUTConsole* console = JFWSystem::getSystemConsole()) {
        console->setOutput(JUTConsole::OUTPUT_NONE);
        console->setPosition(32, 42);
    }
    fapGm_Create();
    fopAcM_initManager();
    cDyl_InitAsync();
    g_mDoAud_audioHeap = JKRCreateSolidHeap(audioHeapSize, JKRGetCurrentHeap(), false);
    JKRHEAP_NAME(g_mDoAud_audioHeap, "g_mDoAud_audioHeap");
    if (DUSK_AUDIO_DISABLED) {
        mDoAud_zelAudio_c::onInitFlag();
    }
    vita::log("the main loop starts");
    mainLoop();
}

void initMods() {
    sceIoMkdir(DATA_DIR "/mods", 0777);
    auto& loader = dusk::mods::ModLoader::instance();
    loader.set_search_dirs({{.path = DATA_DIR "/mods"}, {.path = "app0:mods"}});  // The latter come with the game
    loader.set_cache_dir(DATA_DIR "/mod_cache");
    loader.init();
}

// The language of the Vita in the order of OSGetLanguage, English for those the game does not have
int systemLanguage() {
    SceAppUtilInitParam init{};
    SceAppUtilBootParam boot{};
    sceAppUtilInit(&init, &boot);
    int language = -1;
    const int result = sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &language);
    vita::log("language of the Vita: %d, result 0x%X", language, result);
    if (result < 0) return OS_LANGUAGE_ENGLISH;
    switch (language) {
    case SCE_SYSTEM_PARAM_LANG_GERMAN: return OS_LANGUAGE_GERMAN;
    case SCE_SYSTEM_PARAM_LANG_FRENCH: return OS_LANGUAGE_FRENCH;
    case SCE_SYSTEM_PARAM_LANG_SPANISH: return OS_LANGUAGE_SPANISH;
    case SCE_SYSTEM_PARAM_LANG_ITALIAN: return OS_LANGUAGE_ITALIAN;
    default: return OS_LANGUAGE_ENGLISH;
    }
}
}  // namespace

namespace vita {
void drawFps() {
    if (!options.showFps) {
        return;
    }
    char text[8];
    snprintf(text, sizeof(text), "%d", int(picturesPerSecond + 0.5f));
    JUTFont* font = JFWSystem::getSystemFont();
    font->setGX();
    font->setCharColor(JUtility::TColor(0, 0, 0, 200));
    font->drawString_scale(13.0f, 23.0f, 14.0f, 16.0f, text, true);
    font->setCharColor(JUtility::TColor(255, 255, 255, 255));
    font->drawString_scale(12.0f, 22.0f, 14.0f, 16.0f, text, true);
}

extern std::atomic<bool> pagesMove;
static enum class Slide { None, Wanted, Kept, Ready } slideState;
static bool slideNext;

void startSlide(bool next) {
    slideState = Slide::Wanted;
    slideNext = next;
}

bool slideHidesFade() { return slideState == Slide::Wanted || slideState == Slide::Kept; }
bool slideWaits() { return slideState == Slide::Wanted; }
bool sliding() { return slideState != Slide::None || pagesMove; }

void slideReady() {
    if (slideState == Slide::Kept) {
        slideState = Slide::Ready;
    }
}

void drawSlide() {
    if (slideState == Slide::Wanted) {
        vitaSlide(slideNext);
        slideState = Slide::Kept;
    } else if (slideState == Slide::Ready) {
        vitaSlide(2);
        slideState = Slide::None;
    }
}

int pageLanguage() {
    return options.language >= 0 ? options.language : OSGetLanguage();
}

// In the order of their names, which stays while the game runs
static const std::vector<dusk::mods::LoadedMod*>& sortedMods() {
    static std::vector<dusk::mods::LoadedMod*> list;
    if (list.empty()) {
        for (auto& mod : dusk::mods::ModLoader::instance().mods()) {
            list.push_back(&mod);
        }
        std::sort(list.begin(), list.end(), [](auto* a, auto* b) { return strcasecmp(a->metadata.name.c_str(), b->metadata.name.c_str()) < 0; });
        list.resize(std::min<size_t>(list.size(), 32));  // See Settings::mods
    }
    return list;
}

int modCount() { return int(sortedMods().size()); }

void modName(int mod, char* name, unsigned size) {
    const auto& metadata = sortedMods()[mod]->metadata;
    // Without the letters of a name like a Russian one the ID says more
    const bool known = std::none_of(metadata.name.begin(), metadata.name.end(), [](char c) { return uint8_t(c) >= 0xC4; });
    const std::string& text = known ? metadata.name : metadata.id;
    unsigned n = 0;
    for (size_t i = 0; i < text.size() && n + 1 < size; i++) {
        const uint8_t c = text[i];
        if (c < 0x80) {
            name[n++] = char(c);
        } else if ((c == 0xC2 || c == 0xC3) && i + 1 < text.size()) {  // Two bytes of UTF-8, one in the game
            name[n++] = char((c & 3) << 6 | (text[++i] & 0x3F));
        }
    }
    name[n] = 0;
}

Settings settings() {
    unsigned mods = 0;
    for (int i = 0; i < modCount(); i++) {
        mods |= unsigned(sortedMods()[i]->cvarIsEnabled->getValue()) << i;
    }
    return {options.effects, options.fps == 0 && options.effects ? 30 : options.fps, options.bloom, options.shadows, options.showFps, options.samples, options.freeCamera, mods};
}

void change(const Settings& s) {
    options.effects = s.effects;
    options.fps = s.fps;
    options.bloom = s.bloom;
    options.shadows = s.shadows;
    options.showFps = s.showFps;
    options.samples = s.samples;
    options.freeCamera = s.stick != 0;
    dusk::getSettings().game.freeCamera.setValue(options.freeCamera);
    for (int i = 0; i < modCount(); i++) {
        auto& enabled = *sortedMods()[i]->cvarIsEnabled;
        const bool on = s.mods >> i & 1;
        if (enabled.getValue() != on) {
            enabled.setValue(on);  // The loader notices it and saves it
        }
    }
}

void saveSettings() {
    char text[120];
    const Settings s = settings();
    const int size = snprintf(text, sizeof(text), "effects=%d\nfps=%d\nbloom=%d\nshadows=%d\nshowfps=%d\nsamples=%d\nstick=%d\n", s.effects, s.fps, s.bloom, s.shadows, s.showFps,
                              s.samples, s.stick);
    const SceUID file = sceIoOpen(SETTINGS_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (file < 0 || sceIoWrite(file, text, size) != size) {
        log("cannot write " SETTINGS_FILE);
    }
    if (file >= 0) {
        sceIoClose(file);
    }
}
}  // namespace vita

int main(int argc, char* argv[]) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    vita::logOpen();
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);

    dusk::registerSettings();
    dusk::ConfigPath = DATA_DIR;
    dusk::CachePath = DATA_DIR;
    dusk::config::load_from_user_preferences();  // Only settings of mods are changed there
    defaults();
    readArguments(SETTINGS_FILE);
    readArguments(DATA_DIR "/args.txt");
    dusk::getSettings().game.freeCamera.setValue(vita::options.freeCamera);
    vita::initSystem();

    AuroraConfig config{};
    config.appName = "Dusklight";
    config.userPath = DATA_DIR;
    config.cachePath = DATA_DIR;
    config.mem1Size = 92 * 1024 * 1024;
    config.mem2Size = 24 * 1024 * 1024;
    auroraInfo = aurora_initialize(argc, argv, &config);
    AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);

    dusk::audio::SetMasterVolume(dusk::audio::MasterVolumeToLinear(dusk::getSettings().audio.masterVolume / 100.0f));
    dusk::audio::SetEnableReverb(dusk::getSettings().audio.enableReverb);

    if (!aurora_dvd_open(isoPath.c_str())) {
        vita::log("The disc image %s is missing or damaged", isoPath.c_str());
        vita::die();
    }
    dusk::IsGameLaunched = true;
    dusk::version::init();
    vita::importSaves(dusk::version::getDiskID().gameName, dusk::version::getDiskID().company);
    const int vitaLanguage = systemLanguage();
    if (dusk::version::isRegionPal()) {  // The other discs have only one language
        const int language = vita::options.language >= 0 ? vita::options.language : vitaLanguage;
        selectedLanguage = std::min(language, int(OS_LANGUAGE_ITALIAN));
        dusk::getSettings().game.language.setValue(static_cast<dusk::GameLanguage>(selectedLanguage));
        vita::log("language %d", selectedLanguage);
    }

    OSInit();
    mDoMain::sPowerOnTime = OSGetSystemTime();
    static mDoRstData resetData = {0};
    mDoRst::setResetData(&resetData);
    mDoRst::offReset();
    mDoRst::setLogoScnFlag(0);
    initMods();
    dComIfG_ct();
    mDoDvdThd::SyncWidthSound = false;
    dusk::ui::prelaunch_state().firstLaunch = false;
    runGame();
    sceKernelExitProcess(0);
    return 0;
}
