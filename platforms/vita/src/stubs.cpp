// Parts of the PC version that the Vita does not have: RmlUi, Dear ImGui, mouse, and of the mods what belongs to native code
#include "platform.hpp"

#include <dolphin/types.h>
#include "global.h"
#include "SSystem/SComponent/c_xyz.h"
#include "d/d_stage.h"
#include "dusk/config.hpp"
#include "dusk/config_var.hpp"

#include "dusk/camera_operators.hpp"
#include "dusk/commands.hpp"
#include "dusk/hq_minimap.hpp"
#include "dusk/mods/loader/loader.hpp"
#include "dusk/mods/queue.hpp"
#include "dusk/mods/svc/actor.hpp"
#include "dusk/mods/svc/audio_res/bst.hpp"
#include "dusk/mods/svc/audio_res/wsys.hpp"
#include "dusk/mods/svc/save.hpp"
#include "dusk/mods/svc/stage.hpp"
#include "dusk/mouse.h"
#include "dusk/presentation.hpp"
#include "dusk/mods/updates.hpp"
#include "dusk/ui/icon_provider.hpp"
#include "dusk/ui/mod_texture_provider.hpp"
#include "dusk/ui/prelaunch.hpp"
#include "dusk/ui/touch_controls.hpp"
#include "dusk/ui/ui.hpp"

#include "dusk/imgui/ImGuiConsole.hpp"
#include <imgui.h>

// Never constructed: only the two empty functions below get called
alignas(16) char consoleStorage[sizeof(dusk::ImGuiConsole)] asm("_ZN4dusk14g_imguiConsoleE");

namespace aurora::webgpu {
bool g_bcTexturesSupported = false;
bool g_textureComponentSwizzleSupported = false;
}  // namespace aurora::webgpu
namespace aurora::input {
struct GameController;
GameController* get_controller_for_player(uint32_t) noexcept { return nullptr; }
}  // namespace aurora::input

namespace dusk {
void ApplyBloomOverride() {}
bool isCameraDetached() { return false; }
void processCameraCommands() {}

void ImGuiConsole::PreDraw() {}
void ImGuiConsole::PostDraw() {}

namespace input {
void handleGamepadColor() {}
}  // namespace input

namespace texture_replacements {
void reload() {}
}  // namespace texture_replacements

namespace hq_minimap {
void register_pointer(int, u8*) {}
void set_active(bool) {}
void update() {}
void initialize_if_needed() {}
}  // namespace hq_minimap

namespace mouse {
void read() {}
void get_aim_deltas(float& yaw, float& pitch) { yaw = pitch = 0.f; }
void get_camera_deltas(float& yaw, float& pitch) { yaw = pitch = 0.f; }
}  // namespace mouse

namespace presentation {
void update_frame_rate_preference() {}
}  // namespace presentation

namespace ui {
void apply_scale() noexcept {}
bool any_document_visible() noexcept { return false; }
void push_toast(Toast toast) noexcept { vita::log("message: %s %s", toast.title.c_str(), toast.content.c_str()); }
bool is_prelaunch_open() noexcept { return false; }
PrelaunchState& prelaunch_state() noexcept {
    static PrelaunchState state;
    return state;
}
void return_to_prelaunch() noexcept {}
bool get_equip_target(int, EquipTarget&) noexcept { return false; }
void set_control_override(Control, ControlOverride) noexcept {}
void sync_virtual_input() noexcept {}
void update_midna_icon_texture(J2DPane*) noexcept {}
std::string escape(std::string_view text) noexcept { return std::string(text); }
std::string mod_image_source(const mods::LoadedMod&, std::string_view) { return {}; }
}  // namespace ui

namespace mods {
bool camera_run_operators(dCamera_c*) { return false; }

namespace queue {
void remove_by_mod_id(std::string_view) {}
}  // namespace queue
namespace updates {
std::string validate(const UpdatePrecondition&) { return "no updates on the Vita"; }
}  // namespace updates

namespace svc {
void save_slot_new(uint32_t) {}
void save_slot_loaded(uint32_t) {}
void save_slot_written(uint32_t) {}
void save_slot_copied(uint32_t, uint32_t) {}
void save_slot_erased(uint32_t) {}
void save_no_slot() {}
bool stage_apply_actor_edits(void*, void*, size_t, int8_t) { return true; }
void stage_create_new_actors(int8_t, void (*)(void*, const void*, size_t), void*) {}

namespace actor_impl {
process_profile_definition* get_profile_from_proc_name(s16) { return nullptr; }
dStage_objectNameInf* get_stageinfo_from_full_name(const std::string&) { return nullptr; }
const char* get_full_name_from_proc_name(s16) { return ""; }
}  // namespace actor_impl

namespace audio_res::bst {
std::shared_ptr<SoundTableReplacementSlot> get_override_for(JAISoundID) { return {}; }
std::shared_ptr<SoundEffectReplacementSlot> get_override_for_se(JAISoundID) { return {}; }
std::shared_ptr<StreamReplacementSlot> get_override_for_stream(JAISoundID) { return {}; }
}  // namespace audio_res::bst

namespace audio_res::wsys {
absl::flat_hash_map<AudioWaveKey, AudioWaveReplacementValue> s_replacements;
std::mutex s_replacements_mutex;
AudioWaveReplacementValue::~AudioWaveReplacementValue() = default;
const JASWaveInfo* AudioWaveReplacementValue::getWaveInfo() const { return &wave_info; }
intptr_t AudioWaveReplacementValue::getWavePtr() const { return 0; }
const void* AudioWaveReplacementValue::getAramBaseAddress() const { return nullptr; }
std::unique_ptr<JASSampleDataReference> AudioWaveReplacementValue::getSampleReference() const { return {}; }
}  // namespace audio_res::wsys
}  // namespace svc
}  // namespace mods
}  // namespace dusk

namespace ImGui {
ImGuiIO& GetIO() {
    alignas(16) static char io[sizeof(ImGuiIO)];
    return reinterpret_cast<ImGuiIO&>(io);
}
bool IsKeyDown(ImGuiKey) { return false; }
bool IsMouseDown(ImGuiMouseButton) { return false; }
}  // namespace ImGui
