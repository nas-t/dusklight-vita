#include "helpers/vita_jobs.h"
#include "platform.hpp"

#include <cstdlib>

#include <psp2/kernel/threadmgr.h>

namespace vita::jobs {
Counters counters[GroupCount];
bool enabled = true;
unsigned disabled = 0;

namespace {
constexpr unsigned kSlots = 16;
constexpr unsigned kSizes[GroupCount] = {6 * 1024, 512, 16, 1024};

struct Slot {
    void* data = nullptr;
    Function function = nullptr;
    const void* owner = nullptr;
    std::atomic<bool> busy{false};
};
Slot sSlots[GroupCount][kSlots];
SceUID sWork = -1, sGameThread = -1, sWorker = -1;
constexpr int kPriority = 165, kUrgent = 155;
std::atomic<bool> sSleeping{false};

bool runOne(Group group) {
    Counters& c = counters[group];
    unsigned n = c.claimed.load();
    do {
        if (n == c.submitted.load()) {
            return false;
        }
    } while (!c.claimed.compare_exchange_weak(n, n + 1));
    Slot& slot = sSlots[group][n % kSlots];
    slot.function(slot.data);
    slot.busy.store(false, std::memory_order_release);
    c.finished.fetch_add(1, std::memory_order_release);
    return true;
}

int worker(SceSize, void*) {
    for (;;) {
        if (runOne(Envelopes) || runOne(Shadows) || runOne(Matrices) || runOne(Collision)) {
            continue;
        }
        sSleeping.store(true);
        // Something may have come between the test and the flag
        bool work = false;
        for (auto& c : counters) {
            work |= c.claimed.load() != c.submitted.load();
        }
        if (work && sSleeping.exchange(false)) {
            continue;
        }
        sceKernelWaitSema(sWork, 1, nullptr);
    }
    return 0;
}

void start() {
    sGameThread = sceKernelGetThreadId();
    for (int g = 0; g < GroupCount; g++) {
        for (auto& slot : sSlots[g]) {
            slot.data = aligned_alloc(16, kSizes[g]);
        }
    }
    sWork = sceKernelCreateSema("jobs", 0, 0, 0x7fffffff, nullptr);
    // Below the graphics thread and the sound, in the time they leave
    sWorker = sceKernelCreateThread("jobs", worker, kPriority, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    sceKernelStartThread(sWorker, 0, nullptr);
}
}  // namespace

void* prepare(Group group, unsigned size, const void* owner) {
    if (!enabled || (disabled >> group & 1) || size > kSizes[group]) {
        wait(group);  // An older one for the same owner may be on its way
        return nullptr;
    }
    if (sGameThread < 0) {
        start();
    }
    if (sceKernelGetThreadId() != sGameThread) {
        return nullptr;
    }
    Slot& slot = sSlots[group][counters[group].submitted.load() % kSlots];
    bool again = slot.busy.load(std::memory_order_acquire);
    for (auto& other : sSlots[group]) {
        again |= owner && other.owner == owner && other.busy.load(std::memory_order_acquire);
    }
    if (again) {
        finish(group);
    }
    slot.owner = owner;
    return slot.data;
}

void submit(Group group, Function function) {
    Slot& slot = sSlots[group][counters[group].submitted.load() % kSlots];
    slot.function = function;
    slot.busy.store(true, std::memory_order_relaxed);
    counters[group].submitted.fetch_add(1);
    if (sSleeping.exchange(false)) {
        sceKernelSignalSema(sWork, 1);
    }
}

bool busy(Group group, unsigned number) {
    return sSlots[group][number % kSlots].busy.load(std::memory_order_acquire);
}

void finish(Group group) {
    if (sceKernelGetThreadId() != sGameThread) {
        return;
    }
    while (runOne(group)) {
    }
    if (!pending(group)) {
        return;
    }
    // The other thread is in the middle of it. If the graphics thread took the CPU from it, that could last a whole picture
    // and more, in fights up to 40 ms: now the job goes first.
    sceKernelChangeThreadPriority(sWorker, kUrgent);
    while (pending(group)) {
        sceKernelDelayThread(30);
    }
    sceKernelChangeThreadPriority(sWorker, kPriority);
}

void waitAll() {
    finishMatrices();
    for (int g = 0; g < GroupCount; g++) {
        wait(static_cast<Group>(g));
    }
}
}  // namespace vita::jobs
