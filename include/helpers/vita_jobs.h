// Small calculations that a second thread can do while the game goes on. Only the game thread hands them out and
// waits for them; what nobody has begun by then, it does itself.
#pragma once
#ifdef __vita__
#include <atomic>

namespace vita::jobs {
enum Group { Envelopes, Shadows, Collision, Matrices, GroupCount };

using Function = void (*)(void* data);

struct Counters {
    std::atomic<unsigned> submitted{0}, claimed{0}, finished{0};
};
extern Counters counters[GroupCount];
extern bool enabled;  // jobs=0 in args.txt: everything at once, to compare
extern unsigned disabled;  // Groups that do everything at once, a bit for each

// Memory for the data of a job, or nullptr if it has to be done at once. Then submit() has to follow.
// owner: what the job writes to. A job before with the same owner is finished first.
void* prepare(Group group, unsigned size, const void* owner);
void submit(Group group, Function function);
void finish(Group group);
bool busy(Group group, unsigned number);  // number: how many were submitted before it. Not older than 16 jobs.

inline bool pending(Group group) {
    return counters[group].finished.load(std::memory_order_acquire) != counters[group].submitted.load(std::memory_order_relaxed);
}
inline void wait(Group group) {
    if (__builtin_expect(pending(group), 0)) {
        finish(group);
    }
}
void waitAll();
}  // namespace vita::jobs

namespace vita {
extern bool particlesFollow;  // Another group of particles is drawn right after this one
extern bool moreSteps, drawDiscarded;  // f_pc_manager.cpp
extern float occlusion;  // Strength of the ambient occlusion, 0 to 1
extern bool occlusionOnly;  // Shows nothing else, for tests
extern bool betweenSteps;  // The picture shows the same step of the game as the one before, moved on a little

// fifo.cpp: base * matrix as the position matrix of a slot, and what it means for normals. The place in the
// stream is taken now and filled by a job. False: has to be done at once.
enum : unsigned { MatrixUniform = 1, MatrixToTexture = 2 };
bool queueMatrix(const float (*base)[4], const float (*matrix)[4], unsigned slot, unsigned flags);
void finishMatrices();
extern bool matrixBaseChanged;  // The contents of base may differ from the last call
}
#endif
