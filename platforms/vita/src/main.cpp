// Start of the game and its main loop, instead of src/m_Do/m_Do_main.cpp and src/dusk/main.cpp.
#include "platform.hpp"
#include "helpers/vita_jobs.h"

#include "m_Do/m_Do_main.h"

#include "DynamicLink.h"
#include "JSystem/JFramework/JFWSystem.h"
#include "JSystem/JKernel/JKRSolidHeap.h"
#include "JSystem/JUtility/JUTConsole.h"
#include "SSystem/SComponent/c_API_graphic.h"
#include "c/c_dylink.h"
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
#include "dusk/main.h"
#include "dusk/os.h"
#include "dusk/settings.h"
#include "dusk/ui/prelaunch.hpp"
#include "dusk/version.hpp"

#include <aurora/aurora.h>
#include <aurora/dvd.h>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
bool equip = false;  // With stage=: Link has what he needs for the bosses, for tests
std::string isoPath = DATA_DIR "/game.iso";

// ux0:data/dusklight/args.txt, a setting in every line: width=720, stage=F_SP103,0,0,-1, game.bloomMode=0
void readArguments() {
    const SceUID file = sceIoOpen(DATA_DIR "/args.txt", SCE_O_RDONLY, 0);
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
        else if (name == "trace") vita::options.trace = number, vita::detailTimes = number != 0;
        else if (name == "jobs") vita::jobs::enabled = number & 1, skipDiscarded = number & 2, vita::jobs::disabled = number >> 2;
        else if (name == "fps") vita::options.fps = number;
        else if (name == "effects") vita::options.effects = number;
        else if (name == "log") vita::logLevel(number);
        else if (name == "iso") isoPath = value;
        else if (name == "develop") mDoMain::developmentMode = number, dusk::OSReportReallyForceEnable = number != 0;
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
    s.game.shadowResolutionMultiplier.setValue(1);
    s.game.enableFrameInterpolation.setValue(dusk::FrameInterpMode::Off);
    s.game.bloomMode.setValue(dusk::BloomMode::Classic);  // As on the GameCube, and four times as fast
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
    vita::occlusion += std::clamp(goal - vita::occlusion, -1.0f / 16, 1.0f / 16);  // Comes and goes slowly
    vita::occlusionOnly = effects & vita::OcclusionOnly;
    game.bloomMode.setValue(effects & vita::SoftBloom ? dusk::BloomMode::Dusk : dusk::BloomMode::Classic);
    game.shadowResolutionMultiplier.setValue(effects & vita::FineShadows ? 2 : 1);
}

// Shows the effects where the GPU has enough time left. Each second it looks at the last one.
// A picture has 33 ms, and the effects take up to 7 of them. Less than 5 ms: a black screen.
class EffectChoice {
public:
    uint32_t frame() {
        const uint64_t now = vita::micros(), passed = now - start;
        if (passed >= 1000000) {
            const float rest = vita::gpuRest();
            if (passed < 1500000 && rest > 0.0f) second(rest);
            start = now;
        }
        return on || vita::options.effects > 1 ? vita::Occlusion | vita::FineShadows : 0;
    }

private:
    void second(float rest) {
        const char* stage = dComIfGp_getStartStageName();
        if (strncmp(stage, lastStage, sizeof(lastStage) - 1) != 0) {
            strncpy(lastStage, stage, sizeof(lastStage) - 1);
            pause = 8;
            waits = count = 0;
        }
        if (waits > 0) {
            waits--;
            return;
        }
        count = (on ? rest > 32.0f : rest > 5.0f && rest < 18.0f) ? count + (rest > 45.0f ? 2 : 1) : 0;
        if (count < 2) return;
        on = !on;
        count = 0;
        if (!on) {
            waits = pause;
            pause = std::min(pause * 2, 64);
        }
        vita::log("effects %s, the GPU took %.1f ms after a picture was sent", on ? "on" : "off", rest);
    }

    uint64_t start = 0;
    int count = 0, waits = 0, pause = 8;
    bool on = false;
    char lastStage[9] = {};
};

// The game always runs with 30 steps per second. With pictures in between (fps=60) it is shown one step late. When drawing takes longer, there are two steps before the next picture.
void mainLoop() {
    showBetween(vita::options.fps > 30);
    FrameRate rate;
    EffectChoice choice;
    dusk::game_clock::initialize();
    while (dusk::IsRunning) {
        aurora_update();
        const auto* timing = &dusk::game_clock::advance();
        while (timing->numSimTicks == 0 && !timing->interpolating) {
            sceKernelDelayThread(500);
            timing = &dusk::game_clock::advance();
        }
        if (vita::options.effects || vita::testEffects >= 0) {
            const uint32_t chosen = vita::options.effects ? choice.frame() : 0;
            setEffects(vita::testEffects >= 0 ? vita::testEffects : chosen);
        }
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
                if (equip && !dusk::StageRequested.set) {  // The place is chosen, but not loaded yet
                    equip = false;
                    giveEquipment();
                }
                mDoAud_Execute();
                dusk::game_clock::commit_sim_tick();
            }
            dusk::interp::begin_presentation(timing->interpolating ? dusk::game_clock::sample_interpolation_step() : 1.0f);
            fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);
            cAPIGph_Painter();
            dusk::interp::end_presentation();
        }
        aurora_end_frame();
        if (vita::options.fps == 0 && !vita::options.effects) {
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
}  // namespace

int main(int argc, char* argv[]) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    vita::logOpen();
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);

    dusk::registerSettings();
    dusk::ConfigPath = DATA_DIR;
    dusk::CachePath = DATA_DIR;
    defaults();
    dusk::config::load_from_user_preferences();
    readArguments();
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
    if (dusk::version::isRegionPal()) {
        selectedLanguage = static_cast<u8>(dusk::getSettings().game.language.getValue());
    }

    OSInit();
    mDoMain::sPowerOnTime = OSGetSystemTime();
    static mDoRstData resetData = {0};
    mDoRst::setResetData(&resetData);
    mDoRst::offReset();
    mDoRst::setLogoScnFlag(0);
    dComIfG_ct();
    mDoDvdThd::SyncWidthSound = false;
    dusk::ui::prelaunch_state().firstLaunch = false;
    runGame();
    sceKernelExitProcess(0);
    return 0;
}
