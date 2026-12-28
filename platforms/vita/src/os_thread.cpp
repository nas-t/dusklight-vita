// OSThread, OSMutex and OSCond on the threads of the Vita. The native state lives inside the GameCube structures:
// a mutex that nobody waits for never enters the kernel.
#include <dolphin/dolphin.h>
#include <dolphin/os.h>

#include <atomic>
#include <cstring>

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "dusk/os.h"

#undef CRASH
#define CRASH(...) OSPanic(__FILE__, __LINE__, __VA_ARGS__)
extern "C" void __OSThreadInit(void);

namespace {
struct Native {
    SceUID thread;
    SceUID wake;  // Semaphore: this thread may go on
    void* (*func)(void*);
    void* param;
    bool started;
    bool suspended;
    const char* name;
};
static_assert(sizeof(Native) <= sizeof(OSContext::storage));

Native& native(OSThread* t) { return *reinterpret_cast<Native*>(t->context.storage); }

// Thread id -> OSThread. Few threads, few changes.
struct Entry {
    std::atomic<SceUID> id;
    OSThread* thread;
};
Entry sTable[48];
OSThread sForeign[16];  // Threads that the game did not create
std::atomic<int> sForeignCount;
OSThread sMain;
u8 sMainStack[64];
std::atomic<s32> sSchedulerSuspend, sActive;
OSSwitchThreadCallback sSwitchCallback;

void enter(SceUID id, OSThread* thread) {
    for (Entry& e : sTable) {
        SceUID free = 0;
        if (e.id.load() == 0 && e.id.compare_exchange_strong(free, -1)) {
            e.thread = thread;
            e.id.store(id);
            return;
        }
    }
    CRASH("too many threads");
}

void leave(SceUID id) {
    for (Entry& e : sTable) {
        if (e.id.load() == id) {
            e.id.store(0);
        }
    }
}

// Guards the lists of waiting threads
struct ListLock {
    static SceKernelLwMutexWork* work() {
        static SceKernelLwMutexWork w __attribute__((aligned(8)));
        static int r = sceKernelCreateLwMutex(&w, "os_lists", 0, 0, nullptr);
        (void)r;
        return &w;
    }
    ListLock() { sceKernelLockLwMutex(work(), 1, nullptr); }
    ~ListLock() { sceKernelUnlockLwMutex(work(), 1); }
};

void clear(OSThread* t, s32 priority) {
    memset(t, 0, sizeof(*t));
    t->state = OS_THREAD_STATE_RUNNING;
    t->priority = t->base = priority;
    t->val = (void*)-1;
    native(t).wake = sceKernelCreateSema("os_wake", 0, 0, 0x7fffffff, nullptr);
}

OSThread* adopt() {
    const SceUID id = sceKernelGetThreadId();
    if (sceKernelGetProcessId() == id || sActive.load() == 0) {
        __OSThreadInit();
        return &sMain;
    }
    const int i = sForeignCount.fetch_add(1);
    if (i >= 16) {
        CRASH("too many foreign threads");
    }
    OSThread* t = &sForeign[i];
    clear(t, 16);
    native(t).thread = id;
    enter(id, t);
    return t;
}

void wait(SceUID sema) { sceKernelWaitSema(sema, 1, nullptr); }

int nativePriority(s32 p) {
    // The main thread of the game has 16; lower numbers go first in both systems
    int offset = (p - 16) * 2;
    return 160 + (offset < -30 ? -30 : offset > 30 ? 30 : offset);
}

void finish(OSThread* t) {
    const bool detached = t->attr & OS_THREAD_ATTR_DETACH;
    leave(native(t).thread);
    sActive--;
    OSWakeupThread(&t->queueJoin);
    t->state = detached ? 0 : OS_THREAD_STATE_MORIBUND;
    if (detached) {
        sceKernelDeleteSema(native(t).wake);
        sceKernelExitDeleteThread(0);
    }
    sceKernelExitThread(0);
}

int threadEntry(SceSize, void* arg) {
    OSThread* t = *static_cast<OSThread**>(arg);
    enter(sceKernelGetThreadId(), t);
    t->state = OS_THREAD_STATE_RUNNING;
    t->val = native(t).func(native(t).param);
    finish(t);
    return 0;
}

// The two unused queue pointers of OSMutex: a semaphore, made at the first contention, and the number of threads
// that hold or want the mutex
std::atomic<SceUID>& muSema(OSMutex* m) { return reinterpret_cast<std::atomic<SceUID>&>(m->queue.head); }
std::atomic<s32>& muUsers(OSMutex* m) { return reinterpret_cast<std::atomic<s32>&>(m->queue.tail); }

SceUID getSema(OSMutex* m) {
    SceUID id = muSema(m).load();
    if (id == 0) {
        const SceUID made = sceKernelCreateSema("os_mutex", 0, 0, 0x7fffffff, nullptr);
        if (muSema(m).compare_exchange_strong(id, made)) {
            return made;
        }
        sceKernelDeleteSema(made);
    }
    return id;
}

void lockAs(OSMutex* m, OSThread* self) {
    if (m->thread == self) {
        m->count++;
        return;
    }
    if (muUsers(m).fetch_add(1) > 0) {
        wait(getSema(m));
    }
    m->thread = self;
    m->count = 1;
}

void release(OSMutex* m) {
    m->count = 0;
    m->thread = nullptr;
    if (muUsers(m).fetch_sub(1) > 1) {
        sceKernelSignalSema(getSema(m), 1);
    }
}

void enqueue(OSThreadQueue* queue, OSThread* t) {
    t->queue = queue;
    t->link.next = nullptr;
    t->link.prev = queue->tail;
    (queue->tail ? queue->tail->link.next : queue->head) = t;
    queue->tail = t;
}
}  // namespace

void ClearCondMap() {}

extern "C" {

void __OSThreadInit(void) {
    if (sActive.load() != 0) {
        return;
    }
    clear(&sMain, 16);
    sMain.attr = OS_THREAD_ATTR_DETACH;
    sMain.stackBase = sMainStack + sizeof(sMainStack);
    sMain.stackEnd = sMainStack;
    *sMain.stackEnd = (u8)OS_THREAD_STACK_MAGIC;
    native(&sMain).thread = sceKernelGetThreadId();
    native(&sMain).started = true;
    sActive = 1;
    enter(native(&sMain).thread, &sMain);
}

void OSInitThreadQueue(OSThreadQueue* queue) {
    if (queue) {
        queue->head = queue->tail = nullptr;
    }
}

OSThread* OSGetCurrentThread(void) {
    const SceUID id = sceKernelGetThreadId();
    for (Entry& e : sTable) {
        if (e.id.load(std::memory_order_acquire) == id) {
            return e.thread;
        }
    }
    return adopt();
}

int OSCreateThread(OSThread* thread, void* (*func)(void*), void* param, void* stack, u32 stackSize, OSPriority priority,
                   u16 attr) {
    if (!thread || priority < OS_PRIORITY_MIN || priority > OS_PRIORITY_MAX) {
        return 0;
    }
    OSGetCurrentThread();
    clear(thread, priority);
    thread->state = OS_THREAD_STATE_READY;
    thread->attr = attr & 1u;
    thread->suspend = 1;
    thread->stackBase = (u8*)stack;
    thread->stackEnd = (u8*)((uintptr_t)stack - stackSize);
    *thread->stackEnd = (u8)OS_THREAD_STACK_MAGIC;
    native(thread).func = func;
    native(thread).param = param;
    sActive++;
    return 1;
}

s32 OSResumeThread(OSThread* thread) {
    if (!thread) {
        return 0;
    }
    const s32 prev = thread->suspend;
    if (thread->suspend > 0) {
        thread->suspend--;
    }
    if (prev > 0 && thread->suspend == 0) {
        Native& n = native(thread);
        if (!n.started) {
            n.started = true;
            // The stack of the game is made for PowerPC code and stays unused
            n.thread = sceKernelCreateThread("game", threadEntry, nativePriority(thread->base), 256 * 1024, 0,
                                             SCE_KERNEL_CPU_MASK_USER_ALL, nullptr);
            if (n.thread < 0) {
                CRASH("cannot create a thread: 0x%08x", n.thread);
            }
            sceKernelStartThread(n.thread, sizeof(thread), &thread);
        } else if (n.suspended) {
            n.suspended = false;
            sceKernelSignalSema(n.wake, 1);
        }
    }
    return prev;
}

s32 OSSuspendThread(OSThread* thread) {
    if (!thread) {
        return 0;
    }
    const s32 prev = thread->suspend++;
    // As on the PC, only a thread that suspends itself really stops
    if (prev == 0 && native(thread).started && thread == OSGetCurrentThread()) {
        native(thread).suspended = true;
        wait(native(thread).wake);
    }
    return prev;
}

void OSSleepThread(OSThreadQueue* queue) {
    if (!queue) {
        return;
    }
    OSThread* self = OSGetCurrentThread();
    {
        ListLock lock;
        self->state = OS_THREAD_STATE_WAITING;
        enqueue(queue, self);
    }
    wait(native(self).wake);
}

void OSWakeupThread(OSThreadQueue* queue) {
    if (!queue) {
        return;
    }
    ListLock lock;
    OSThread* t = queue->head;
    queue->head = queue->tail = nullptr;
    while (t) {
        OSThread* next = t->link.next;
        t->link.next = t->link.prev = nullptr;
        t->queue = nullptr;
        t->state = OS_THREAD_STATE_RUNNING;
        sceKernelSignalSema(native(t).wake, 1);
        t = next;
    }
}

void OSExitThread(void* val) {
    OSThread* self = OSGetCurrentThread();
    self->val = val;
    finish(self);
}

void OSCancelThread(OSThread*) { CRASH("OSCancelThread not implemented"); }

void OSDetachThread(OSThread* thread) {
    if (thread) {
        thread->attr |= OS_THREAD_ATTR_DETACH;
    }
}

BOOL OSJoinThread(OSThread* thread, void** val) {
    if (!thread || (thread->attr & OS_THREAD_ATTR_DETACH) || !native(thread).started) {
        return FALSE;
    }
    sceKernelWaitThreadEnd(native(thread).thread, nullptr, nullptr);
    sceKernelDeleteThread(native(thread).thread);
    sceKernelDeleteSema(native(thread).wake);
    native(thread).started = false;
    if (val) {
        *val = thread->val;
    }
    thread->state = 0;
    return TRUE;
}

void OSYieldThread(void) { sceKernelDelayThread(1); }
BOOL OSIsThreadSuspended(OSThread* thread) { return thread && thread->suspend > 0; }
BOOL OSIsThreadTerminated(OSThread* thread) {
    return !thread || thread->state == OS_THREAD_STATE_MORIBUND || thread->state == 0;
}
s32 OSCheckActiveThreads(void) { return sActive.load(); }

int OSSetThreadPriority(OSThread* thread, OSPriority priority) {
    if (!thread || priority < OS_PRIORITY_MIN || priority > OS_PRIORITY_MAX) {
        return 0;
    }
    thread->base = thread->priority = priority;
    if (native(thread).started) {
        sceKernelChangeThreadPriority(native(thread).thread, nativePriority(priority));
    }
    return 1;
}

s32 OSGetThreadPriority(OSThread* thread) { return thread ? thread->base : 16; }

OSSwitchThreadCallback OSSetSwitchThreadCallback(OSSwitchThreadCallback callback) {
    OSSwitchThreadCallback prev = sSwitchCallback;
    sSwitchCallback = callback;
    return prev;
}

s32 OSDisableScheduler(void) { return sSchedulerSuspend.fetch_add(1); }
s32 OSEnableScheduler(void) { return sSchedulerSuspend.fetch_sub(1); }
BOOL OSDisableInterrupts(void) { return FALSE; }
BOOL OSRestoreInterrupts(BOOL) { return FALSE; }
BOOL OSEnableInterrupts(void) { return FALSE; }
OSThread* OSSetIdleFunction(OSIdleFunction, void*, void*, u32) { return nullptr; }
OSThread* OSGetIdleFunction(void) { return nullptr; }

void OSSetThreadSpecific(s32 index, void* ptr) {
    if (index >= 0 && index < OS_THREAD_SPECIFIC_MAX) {
        OSGetCurrentThread()->specific[index] = ptr;
    }
}

void* OSGetThreadSpecific(s32 index) {
    return index >= 0 && index < OS_THREAD_SPECIFIC_MAX ? OSGetCurrentThread()->specific[index] : nullptr;
}

void OSClearStack(u8) {}
s32 __OSGetEffectivePriority(OSThread* thread) { return thread ? thread->base : 16; }
void __OSPromoteThread(OSThread* thread, s32 priority) {
    if (thread && priority < thread->priority) {
        thread->priority = priority;
    }
}
void __OSReschedule(void) {}
__OSInterruptHandler __OSSetInterruptHandler(__OSInterrupt, __OSInterruptHandler) { return nullptr; }
OSInterruptMask __OSUnmaskInterrupts(OSInterruptMask) { return 0; }
void OSSetCurrentThreadName(const char* name) { native(OSGetCurrentThread()).name = name; }

void OSInitMutex(OSMutex* mutex) {
    if (mutex) {
        muSema(mutex) = 0;
        muUsers(mutex) = 0;
        mutex->thread = nullptr;
        mutex->count = 0;
    }
}

void OSLockMutex(OSMutex* mutex) {
    if (mutex) {
        lockAs(mutex, OSGetCurrentThread());
    }
}

void OSUnlockMutex(OSMutex* mutex) {
    if (mutex && mutex->thread == OSGetCurrentThread() && --mutex->count == 0) {
        release(mutex);
    }
}

BOOL OSTryLockMutex(OSMutex* mutex) {
    if (!mutex) {
        return FALSE;
    }
    OSThread* self = OSGetCurrentThread();
    if (mutex->thread == self) {
        mutex->count++;
        return TRUE;
    }
    s32 none = 0;
    if (!muUsers(mutex).compare_exchange_strong(none, 1)) {
        return FALSE;
    }
    mutex->thread = self;
    mutex->count = 1;
    return TRUE;
}

void __OSUnlockAllMutex(OSThread*) {}
int __OSCheckDeadLock(OSThread*) { return 0; }
int __OSCheckMutexes(OSThread*) { return 1; }

void OSInitCond(OSCond* cond) {
    if (cond) {
        OSInitThreadQueue(&cond->queue);
    }
}

void OSWaitCond(OSCond* cond, OSMutex* mutex) {
    if (!cond || !mutex) {
        return;
    }
    OSThread* self = OSGetCurrentThread();
    const bool held = mutex->thread == self;
    const s32 count = mutex->count;
    {
        ListLock lock;
        self->state = OS_THREAD_STATE_WAITING;
        enqueue(&cond->queue, self);
    }
    if (held) {
        release(mutex);
    }
    wait(native(self).wake);
    if (held) {
        lockAs(mutex, self);
        mutex->count = count;
    }
}

void OSSignalCond(OSCond* cond) {
    if (cond) {
        OSWakeupThread(&cond->queue);
    }
}

// --- Message queues. Their lists of waiting threads are the ones of the original ---

void OSInitMessageQueue(OSMessageQueue* mq, OSMessage* messages, s32 count) {
    if (mq) {
        OSInitThreadQueue(&mq->queueSend);
        OSInitThreadQueue(&mq->queueReceive);
        mq->msgArray = messages;
        mq->msgCount = count;
        mq->firstIndex = mq->usedCount = 0;
    }
}

static int put(OSMessageQueue* mq, void* message, s32 flags, bool front) {
    if (!mq) {
        return FALSE;
    }
    for (;;) {
        {
            ListLock lock;
            if (mq->usedCount < mq->msgCount) {
                if (front) {
                    mq->firstIndex = (mq->firstIndex + mq->msgCount - 1) % mq->msgCount;
                }
                const s32 at = front ? mq->firstIndex : (mq->firstIndex + mq->usedCount) % mq->msgCount;
                static_cast<OSMessage*>(mq->msgArray)[at] = message;
                mq->usedCount++;
                break;
            }
            if (flags == OS_MESSAGE_NOBLOCK) {
                return FALSE;
            }
            OSThread* self = OSGetCurrentThread();
            self->state = OS_THREAD_STATE_WAITING;
            enqueue(&mq->queueSend, self);
        }
        wait(native(OSGetCurrentThread()).wake);
    }
    OSWakeupThread(&mq->queueReceive);
    return TRUE;
}

int OSSendMessage(OSMessageQueue* mq, void* message, s32 flags) { return put(mq, message, flags, false); }
int OSJamMessage(OSMessageQueue* mq, void* message, s32 flags) { return put(mq, message, flags, true); }

BOOL OSReceiveMessage(OSMessageQueue* mq, OSMessage* message, s32 flags) {
    if (!mq) {
        return FALSE;
    }
    for (;;) {
        {
            ListLock lock;
            if (mq->usedCount > 0) {
                if (message) {
                    *message = static_cast<OSMessage*>(mq->msgArray)[mq->firstIndex];
                }
                mq->firstIndex = (mq->firstIndex + 1) % mq->msgCount;
                mq->usedCount--;
                break;
            }
            if (flags == OS_MESSAGE_NOBLOCK) {
                return FALSE;
            }
            OSThread* self = OSGetCurrentThread();
            self->state = OS_THREAD_STATE_WAITING;
            enqueue(&mq->queueReceive, self);
        }
        wait(native(OSGetCurrentThread()).wake);
    }
    OSWakeupThread(&mq->queueSend);
    return TRUE;
}
}
