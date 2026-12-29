#include "dusk/interp/frame_interpolation.h"

#include "dusk/game_clock.h"
#include "dusk/interp/lerp.h"
#include "dusk/interp/material.h"
#include "dusk/interp/particle.h"
#include "dusk/interp/samples.h"
#include "dusk/interp/vertex.h"

#include "mtx.h"

#ifdef __vita__
#include "helpers/vita_jobs.h"

#include <arm_neon.h>
#include <cstring>
#endif

#include <absl/container/flat_hash_map.h>
#include <algorithm>
#include <vector>

namespace dusk::interp {
void camera_on_sim_tick();
void camera_on_begin_record();
bool camera_apply_presentation();
void camera_restore_presentation();
void camera_invalidate_snapshots();
void clear_weather_samples();
}  // namespace dusk::interp

namespace {

#ifdef __vita__
// One table for the matrices of the last two steps and those in between, instead of three that get built anew each time.
// What lies in between is calculated when somebody asks for it.
class Matrices {
public:
    void begin() {
        m_step++;
        if (m_used * 2 > m_capacity) {
            rebuild();
        }
    }

    void record(uintptr_t key, const Mtx& value) {
        if (m_used + 1 >= m_capacity - m_capacity / 4) {
            rebuild();
        }
        const uint32_t i = find(key);
        Entry& e = m_entries[i];
        if (m_keys[i] != key) {
            m_keys[i] = key;
            m_used++;
            e.tick = e.previousTick = 0;
            e.now = 0;
        }
        if (e.tick != m_step) {
            e.previousTick = e.tick;
            e.tick = m_step;
            e.now ^= 1;
        }
        copy(e.values[e.now], value);
        e.presentation = 0;
    }

    const Mtx* present(uintptr_t key, float step) {
        if (m_capacity == 0) {
            return nullptr;
        }
        const uint32_t i = find(key);
        Entry& e = m_entries[i];
        if (m_keys[i] != key || e.tick != m_step || e.previousTick + 1 != m_step || e.previousTick == 0) {
            return nullptr;
        }
        if (e.presentation != m_presentation) {
            e.presentation = m_presentation;
            const float* a = e.values[e.now ^ 1][0];
            const float* b = e.values[e.now][0];
            for (int row = 0; row < 12; row += 4) {
                const float32x4_t from = vld1q_f32(a + row);
                vst1q_f32(e.between[0] + row, vmlaq_n_f32(from, vsubq_f32(vld1q_f32(b + row), from), step));
            }
        }
        return &e.between;
    }

    void next_presentation() { m_presentation++; }

    void forget(uintptr_t key) {
        if (m_capacity != 0) {
            const uint32_t i = find(key);
            if (m_keys[i] == key) {
                m_entries[i].tick = m_entries[i].previousTick = 0;
            }
        }
    }

    void clear() { m_step += 2; }  // Then all are too old
    uint32_t used() const { return m_used; }

private:
    struct Entry {
        Mtx values[2];
        Mtx between;
        uint32_t tick, previousTick, presentation, now;
    };

    static void copy(Mtx& to, const Mtx& from) {
        for (int row = 0; row < 3; row++) {
            vst1q_f32(to[row], vld1q_f32(from[row]));
        }
    }

    uint32_t find(uintptr_t key) const {
        uint32_t i = (static_cast<uint32_t>(key) * 2654435761u) >> m_shift;
        while (m_keys[i] != 0 && m_keys[i] != key) {
            i = (i + 1) & (m_capacity - 1);
        }
        return i;
    }

    void rebuild() {
        vita::finishMatrices();  // They may read some
        uint32_t alive = 0;
        for (uint32_t i = 0; i < m_capacity; i++) {
            alive += m_keys[i] != 0 && m_entries[i].tick + 1 >= m_step;
        }
        const std::vector<uintptr_t> keys = std::move(m_keys);
        const std::vector<Entry> entries = std::move(m_entries);
        const uint32_t before = m_capacity;
        m_capacity = 2048;
        m_shift = 32 - 11;
        while (m_capacity < alive * 4) {
            m_capacity *= 2;
            m_shift--;
        }
        m_keys.assign(m_capacity, 0);
        m_entries.assign(m_capacity, Entry{});
        m_used = 0;
        for (uint32_t i = 0; i < before; i++) {
            if (keys[i] != 0 && entries[i].tick + 1 >= m_step) {
                const uint32_t to = find(keys[i]);
                m_keys[to] = keys[i];
                m_entries[to] = entries[i];
                m_used++;
            }
        }
    }

    std::vector<uintptr_t> m_keys;
    std::vector<Entry> m_entries;
    uint32_t m_capacity = 0, m_shift = 0, m_used = 0, m_step = 2, m_presentation = 1;
};

Matrices s_matrices;

struct Pending {
    const Mtx* matrices;
    uint32_t count;
};
std::vector<Pending> s_pending;  // A job still calculates them
#endif

struct Recording {
    absl::flat_hash_map<uintptr_t, Mtx> matrix_values;
};

bool s_recording = false;
bool s_replacementsActive = false;
bool s_syncPresentation = false;

float s_step = 0.0f;
uint64_t s_simTickSeq = 0;
uint64_t s_observedPresentationEpoch = 0;

Recording s_currentRecording;
Recording s_previousRecording;

absl::flat_hash_map<uintptr_t, Mtx> g_replacements;

int s_presentationDepth = 0;
bool s_cameraPresentationActive = false;

const Mtx* resolve_replacement(const Mtx* source, Mtx* scratch) {
    if (!s_replacementsActive || source == nullptr || dusk::interp::presentation_sync_active()) {
        return source;
    }

#ifdef __vita__
    const Mtx* const between = s_matrices.present(reinterpret_cast<uintptr_t>(source), s_step);
    return between != nullptr ? between : source;
#endif
    auto it = g_replacements.find(reinterpret_cast<uintptr_t>(source));
    if (it == g_replacements.end()) {
        return source;
    }

    MTXCopy(it->second, *scratch);
    return scratch;
}

bool has_recording_data(const Recording& recording) {
    return !recording.matrix_values.empty();
}

void clear_replacements() {
    g_replacements.clear();
}

void interpolate_replacements() {
#ifdef __vita__
    vita::finishMatrices();
    s_matrices.next_presentation();
    s_replacementsActive = dusk::interp::is_enabled() && !s_recording && !s_syncPresentation;
    return;
#endif
    clear_replacements();
    s_replacementsActive = dusk::interp::is_enabled() && !s_recording && !s_syncPresentation &&
                           has_recording_data(s_currentRecording);
    if (!s_replacementsActive) {
        return;
    }
    for (auto const& old : s_previousRecording.matrix_values) {
        if (auto it = s_currentRecording.matrix_values.find(old.first);
            it != s_currentRecording.matrix_values.end())
        {
            dusk::interp::lerp(g_replacements[old.first], old.second, it->second, s_step);
        }
    }
}

struct InterpolationCallBackWork {
    dusk::interp::InterpolationCallBack pCallBack;
    void* pUserWork;
    std::shared_ptr<void> owner;
};

std::vector<InterpolationCallBackWork> s_interpolationCallBackWork;

void clear_callbacks() {
    s_interpolationCallBackWork.clear();
}

void callbacks_run() {
    for (const auto& work : s_interpolationCallBackWork) {
        if (work.pCallBack != nullptr) {
            work.pCallBack(work.pUserWork);
        }
    }
}

void clear_interpolation_history() {
    s_recording = false;
    s_replacementsActive = false;
    s_syncPresentation = false;
    s_previousRecording = {};
    s_currentRecording = {};
#ifdef __vita__
    s_matrices.clear();
    s_pending.clear();
#endif
    clear_replacements();
    clear_callbacks();
    dusk::interp::camera_invalidate_snapshots();
    dusk::interp::clear_owned_samples();
    dusk::interp::clear_weather_samples();
    dusk::interp::material::clear();
    dusk::interp::particle::clear();
    dusk::interp::vertex::clear();
    s_presentationDepth = 0;
    s_cameraPresentationActive = false;
}

}  // namespace

namespace dusk::interp {

void begin_sim_tick() {
    if (!is_enabled()) {
        return;
    }

    clear_callbacks();
    camera_on_sim_tick();
    ++s_simTickSeq;
    material::prune();
    particle::prune();
    vertex::prune();
}

uint64_t sim_tick_seq() {
    return s_simTickSeq;
}

void begin_frame(float step) {
    const game_clock::FrameTiming& timing = game_clock::g_frameTiming;
    if (s_observedPresentationEpoch != timing.presentationEpoch) {
        s_observedPresentationEpoch = timing.presentationEpoch;
        clear_interpolation_history();
    }

    s_step = std::clamp(step, 0.0f, 1.0f);
    if (!is_enabled()) {
        clear_interpolation_history();
    }
}

bool is_enabled() {
    return game_clock::g_frameTiming.interpolating;
}

bool should_capture() {
    return is_enabled() && game_clock::is_sim_frame();
}

void begin_record() {
    if (!is_enabled()) {
        clear_interpolation_history();
        return;
    }

    s_syncPresentation = false;
    s_previousRecording = std::move(s_currentRecording);
    s_currentRecording = {};
#ifdef __vita__
    s_matrices.begin();
    s_pending.clear();
#endif
    s_recording = true;
    s_replacementsActive = false;
    clear_replacements();
    camera_on_begin_record();
}

void end_record() {
#ifdef __vita__
    if (s_recording && !s_pending.empty()) {
        vita::jobs::wait(vita::jobs::Envelopes);
        for (const Pending& p : s_pending) {
            for (uint32_t i = 0; i < p.count; i++) {
                s_matrices.record(reinterpret_cast<uintptr_t>(&p.matrices[i]), p.matrices[i]);
            }
        }
        s_pending.clear();
    }
#endif
    s_recording = false;
}

void request_presentation_sync() {
    if (!is_enabled()) {
        return;
    }
    s_syncPresentation = true;
}

bool presentation_sync_active() {
    if (!is_enabled()) {
        return false;
    }
    return s_syncPresentation;
}

float get_interpolation_step() {
    return presentation_sync_active() ? 1.0f : s_step;
}

void record_final_mtx(Mtx m, const void* key) {
    if (!s_recording || m == nullptr) {
        return;
    }

#ifdef __vita__
    s_matrices.record(reinterpret_cast<uintptr_t>(key), *reinterpret_cast<const Mtx*>(m));
    return;
#endif
    auto& it = s_currentRecording.matrix_values[reinterpret_cast<uintptr_t>(key)];
    MTXCopy(m, it);
}

void record_final_mtx(Mtx m) {
    record_final_mtx(m, m);
}

#ifdef __vita__
void record_later(const Mtx* matrices, uint32_t count) {
    if (s_recording && count != 0) {
        s_pending.push_back({matrices, count});
    }
}

const Mtx* presented(const void* key) {
    return resolve_replacement(static_cast<const Mtx*>(key), nullptr);
}
#endif

void forget_mtx(const void* key) {
    const auto address = reinterpret_cast<uintptr_t>(key);
#ifdef __vita__
    std::erase_if(s_pending, [=](const Pending& p) {
        return address >= reinterpret_cast<uintptr_t>(p.matrices) && address < reinterpret_cast<uintptr_t>(p.matrices + p.count);
    });
    s_matrices.forget(address);
    return;
#endif
    s_previousRecording.matrix_values.erase(address);
    s_currentRecording.matrix_values.erase(address);
    g_replacements.erase(address);
}

bool lookup_replacement(const void* key, Mtx out) {
    if (presentation_sync_active() || !s_replacementsActive || key == nullptr) {
        return false;
    }

#ifdef __vita__
    if (const Mtx* const between = s_matrices.present(reinterpret_cast<uintptr_t>(key), s_step)) {
        MTXCopy(*between, out);
        return true;
    }
    return false;
#endif
    auto it = g_replacements.find(reinterpret_cast<uintptr_t>(key));
    if (it == g_replacements.end()) {
        return false;
    }

    MTXCopy(it->second, out);
    return true;
}

bool lookup_concat_replacement(const void* lhs, const void* rhs, Mtx out) {
    if (presentation_sync_active() || !s_replacementsActive || lhs == nullptr || rhs == nullptr) {
        return false;
    }

    Mtx lhs_scratch;
    Mtx rhs_scratch;
    const Mtx* resolved_lhs = resolve_replacement(reinterpret_cast<const Mtx*>(lhs), &lhs_scratch);
    const Mtx* resolved_rhs = resolve_replacement(reinterpret_cast<const Mtx*>(rhs), &rhs_scratch);
    if (resolved_lhs == reinterpret_cast<const Mtx*>(lhs) &&
        resolved_rhs == reinterpret_cast<const Mtx*>(rhs))
    {
        return false;
    }

    MTXConcat(*resolved_lhs, *resolved_rhs, out);
    return true;
}

void begin_presentation(float step) {
    begin_frame(step);
    if (!is_enabled()) {
        return;
    }

    interpolate_replacements();

    if (s_presentationDepth > 0) {
        s_presentationDepth++;
        return;
    }
    s_presentationDepth = 1;
    s_cameraPresentationActive = camera_apply_presentation();
    if (s_cameraPresentationActive) {
        callbacks_run();
    }
}

void end_presentation() {
    if (s_presentationDepth == 0) {
        return;
    }
    s_presentationDepth--;
    if (s_presentationDepth > 0) {
        return;
    }

    if (s_cameraPresentationActive) {
        camera_restore_presentation();
        s_cameraPresentationActive = false;
    }
}

bool is_presentation_active() {
    return s_presentationDepth > 0;
}

void add_interpolation_callback(InterpolationCallBack pCallBack, void* pUserWork) {
    if (!is_enabled() || is_presentation_active() || !game_clock::is_sim_frame()) {
        return;
    }
    if (pCallBack == nullptr) {
        return;
    }

    s_interpolationCallBackWork.push_back({pCallBack, pUserWork});
}

void add_interpolation_callback(InterpolationCallBack pCallBack, void* pUserWork,
                                std::shared_ptr<void> owner) {
    if (!should_capture() || is_presentation_active() || pCallBack == nullptr) {
        return;
    }
    s_interpolationCallBackWork.push_back({pCallBack, pUserWork, std::move(owner)});
}

}  // namespace dusk::interp
