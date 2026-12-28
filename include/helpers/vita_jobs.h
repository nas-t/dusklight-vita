// Small calculations that a second thread can do while the game goes on. Only the game thread hands them out and
// waits for them; what nobody has begun by then, it does itself.
#pragma once
#ifdef __vita__
#include <atomic>

namespace vita::jobs {
enum Group { Envelopes, Shadows, GroupCount };

using Function = void (*)(void* data);

struct Counters {
    std::atomic<unsigned> submitted{0}, claimed{0}, finished{0};
};
extern Counters counters[GroupCount];
extern bool enabled;  // jobs=0 in args.txt: everything at once, to compare

// Memory for the data of a job, or nullptr if it has to be done at once. Then submit() has to follow.
// owner: what the job writes to. A job before with the same owner is finished first.
void* prepare(Group group, unsigned size, const void* owner);
void submit(Group group, Function function);
void finish(Group group);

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
extern bool moreSteps, drawDiscarded;  // f_pc_manager.cpp
}
#endif
