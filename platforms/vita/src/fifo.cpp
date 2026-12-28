// The command stream of the graphics chip: the game writes it, a second thread (the only one that uses OpenGL)
// executes it. Same interface as Aurora's gx/fifo.cpp, with semaphores of the Vita and bigger batches.
#include "platform.hpp"
#include "render.hpp"

#include "helpers/batch.hpp"

#include "gx/command_processor.hpp"
#include "gx/fifo.hpp"

#include <arm_neon.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>

#include <psp2/kernel/threadmgr.h>

namespace vita {
unsigned frameWaits = 0;
}

namespace aurora::gx::fifo {
namespace detail {
uint8_t* sBufferData = nullptr;
uint32_t sBufferSize = 0;
uint32_t sBufferCapacity = 0;
bool sInDisplayList = false;
uint8_t* sDlBuffer = nullptr;
uint32_t sDlSize = 0;
uint32_t sDlWritePos = 0;
}  // namespace detail

namespace {
constexpr Module Log{"vita::fifo"};
constexpr uint32_t kBatch = 16 * 1024;  // Bytes after which the other thread gets to know about them

bool sFrameActive = false;
uint32_t sPublishedSize = 0;           // Game thread: part of the buffer that is published

// The game writes one frame while the other thread may still be busy with the one before
struct Stream {
    uint8_t* data = nullptr;
    uint32_t capacity = 0;
    std::atomic<uint32_t> published{0};  // Offsets in the data
    std::atomic<uint32_t> processed{0};
    std::atomic<bool> ended{false};      // Complete. The other thread takes it back.
    vita::Task endTask = nullptr;

    bool done() const { return published.load() == processed.load() && !ended.load(); }
};
Stream sStreams[2];
int sWriting = 0;  // Game thread
int sReading = 0;  // Other thread
SceUID sGameThread = -1;
SceUID sWork = -1, sIdle = -1, sThread = -1;
std::atomic<bool> sWaiting{false};
std::atomic<bool> sSleeping{false};
SceKernelLwMutexWork sBufferLock __attribute__((aligned(8)));
std::atomic<DrawDoneCallback> sDrawDoneCallback{nullptr};
std::atomic<vita::Task> sTask{nullptr};

void wake() {
    if (sSleeping.exchange(false)) {
        sceKernelSignalSema(sWork, 1);
    }
}

void processTo(uint32_t target) {
    Stream& stream = sStreams[sReading];
    uint32_t at = stream.processed.load(std::memory_order_relaxed);
    while (at < target) {
        sceKernelLockLwMutex(&sBufferLock, 1, nullptr);  // The buffer may move when it grows
        const ProcessResult result = process(stream.data + at, target - at);
        sceKernelUnlockLwMutex(&sBufferLock, 1);
        if (result.drawDone) {
            if (const auto callback = sDrawDoneCallback.load()) {
                callback();
            }
        }
        if (result.bytesProcessed == 0) {
            Log.fatal("no progress at {} of {}", at, target);
        }
        at += result.bytesProcessed;
    }
    stream.processed.store(at);
}

int worker(SceSize, void*) {
    for (;;) {
        Stream& stream = sStreams[sReading];
        const bool ended = stream.ended.load();  // Before the size, which is final then
        const uint32_t target = stream.published.load();
        if (target != stream.processed.load(std::memory_order_relaxed)) {
            vita::Timed time(vita::Part::Gx);
            processTo(target);
            continue;
        }
        if (ended) {
            stream.endTask();
            stream.published.store(0);
            stream.processed.store(0);
            sReading ^= 1;
            stream.ended.store(false);
            if (sWaiting.exchange(false)) {
                sceKernelSignalSema(sIdle, 1);
            }
            continue;
        }
        if (const vita::Task task = sTask.load()) {
            task();
            sTask.store(nullptr);
            continue;
        }
        if (sWaiting.exchange(false)) {
            sceKernelSignalSema(sIdle, 1);
        }
        sSleeping.store(true);
        // Something may have come between the test and the flag
        if ((!stream.done() || sTask.load() || sWaiting.load()) && sSleeping.exchange(false)) {
            continue;
        }
        sceKernelWaitSema(sWork, 1, nullptr);
    }
    return 0;
}

template <typename F>
void waitUntil(F&& ready) {
    if (ready()) {
        return;
    }
    vita::Timed time(vita::Part::FifoWait);
    while (!ready()) {
        sWaiting.store(true);
        wake();
        if (ready() && sWaiting.exchange(false)) {
            return;
        }
        sceKernelWaitSema(sIdle, 1, nullptr);
    }
}

void waitIdle() {
    waitUntil([] { return sStreams[0].done() && sStreams[1].done() && !sTask.load(); });
}

void startStream() {
    detail::sBufferData = sStreams[sWriting].data;
    detail::sBufferCapacity = sStreams[sWriting].capacity;
    detail::sBufferSize = 0;
    sPublishedSize = 0;
}
}  // namespace

ProcessingMode processing_mode() noexcept { return ProcessingMode::Thread; }

void init() {
    for (auto& stream : sStreams) {
        stream.capacity = 3 * 1024 * 1024;
        stream.data = static_cast<uint8_t*>(malloc(stream.capacity));
    }
    startStream();
    sGameThread = sceKernelGetThreadId();
    sWork = sceKernelCreateSema("gx_work", 0, 0, 0x7fffffff, nullptr);
    sIdle = sceKernelCreateSema("gx_idle", 0, 0, 0x7fffffff, nullptr);
    sceKernelCreateLwMutex(&sBufferLock, "gx_buffer", 0, 0, nullptr);
    sThread = sceKernelCreateThread("gx", worker, 160, 512 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1, nullptr);
    sceKernelStartThread(sThread, 0, nullptr);
}

void shutdown() {}

void begin_frame() noexcept { sFrameActive = true; }

void end_frame() noexcept { sFrameActive = false; }

void write_data_grow(const void* data, uint32_t length) {
    const uint32_t needed = detail::sBufferSize + length;
    const uint32_t capacity = std::max(detail::sBufferCapacity + 1024 * 1024, needed);
    sceKernelLockLwMutex(&sBufferLock, 1, nullptr);
    auto* grown = static_cast<uint8_t*>(realloc(detail::sBufferData, capacity));
    if (!grown) {
        Log.fatal("no memory for {} bytes of commands", capacity);
    }
    detail::sBufferData = grown;
    detail::sBufferCapacity = capacity;
    sStreams[sWriting].data = grown;
    sStreams[sWriting].capacity = capacity;
    sceKernelUnlockLwMutex(&sBufferLock, 1);
    std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
    detail::sBufferSize = needed;
}

void publish() noexcept {
    if (!sFrameActive || detail::sInDisplayList || detail::sBufferSize == sPublishedSize) {
        return;
    }
    sPublishedSize = detail::sBufferSize;
    sStreams[sWriting].published.store(sPublishedSize);
    wake();
}

void finish_draw() noexcept {
    if (detail::sBufferSize - sPublishedSize >= kBatch) {
        publish();
    }
}

DrawDoneCallback set_draw_done_callback(DrawDoneCallback callback) noexcept { return sDrawDoneCallback.exchange(callback); }

void patch_u32(uint32_t offset, uint32_t val) {
    const auto out = bswap(val);
    std::memcpy(detail::sBufferData + offset, &out, sizeof(out));
}

void begin_display_list(uint8_t* buf, uint32_t size) {
    detail::sInDisplayList = true;
    detail::sDlBuffer = buf;
    detail::sDlSize = size;
    detail::sDlWritePos = 0;
}

uint32_t end_display_list() {
    detail::sInDisplayList = false;
    const uint32_t padded = (detail::sDlWritePos + 31) & ~31u;
    while (detail::sDlWritePos < padded && detail::sDlWritePos < detail::sDlSize) {
        detail::sDlBuffer[detail::sDlWritePos++] = 0;
    }
    detail::sDlBuffer = nullptr;
    detail::sDlSize = 0;
    detail::sDlWritePos = 0;
    return padded;
}

bool in_display_list() { return detail::sInDisplayList; }

void drain() {
    if (detail::sBufferSize == 0) {
        return;
    }
    sPublishedSize = detail::sBufferSize;
    sStreams[sWriting].published.store(sPublishedSize);
    waitIdle();
    // Nothing is in flight now: start again at the beginning
    sStreams[sWriting].processed.store(0);
    sStreams[sWriting].published.store(0);
    startStream();
}

const uint8_t* get_buffer_data() { return detail::sBufferData; }
uint32_t get_buffer_size() { return detail::sBufferSize; }
void clear_buffer() {
    waitIdle();
    sStreams[sWriting].processed.store(0);
    sStreams[sWriting].published.store(0);
    startStream();
}
}  // namespace aurora::gx::fifo

namespace vita {
void onGl(Task task, bool wait) {
    using namespace aurora::gx::fifo;
    waitIdle();
    sTask.store(task);
    wake();
    if (wait) {
        waitIdle();
    }
}

void endStream(Task task) {
    using namespace aurora::gx::fifo;
    Stream& stream = sStreams[sWriting];
    stream.published.store(aurora::gx::fifo::detail::sBufferSize);
    stream.endTask = task;
    stream.ended.store(true);
    wake();
    sWriting ^= 1;
    waitUntil([] { return !sStreams[sWriting].ended.load(); });
    startStream();
}

void waitForLastFrame() {
    using namespace aurora::gx::fifo;
    if (sStreams[sWriting ^ 1].ended.load() && sceKernelGetThreadId() == sGameThread) {
        frameWaits++;
        waitUntil([] { return !sStreams[sWriting ^ 1].ended.load(); });
    }
}
}  // namespace vita

void vitaWriteFifo(const void* data, uint32_t size) { aurora::gx::fifo::write_data(data, size); }

u8* vitaReserveFifo(uint32_t size) {
    using namespace aurora::gx::fifo;
    if (detail::sBufferSize + size > detail::sBufferCapacity) {  // Any bytes, to make it larger
        static const u8 nothing[4096] = {};
        for (uint32_t i = 0; i < size; i += sizeof(nothing)) {
            write_data(nothing, std::min<uint32_t>(sizeof(nothing), size - i));
        }
    } else {
        detail::sBufferSize += size;
    }
    return detail::sBufferData + detail::sBufferSize - size;
}

void vitaBeginLeaves(const batch::LeafTemplate& tpl) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f1);
    aurora::gx::fifo::write_u16(tpl.uniqueCount);
    aurora::gx::fifo::write_u16(tpl.vtxCount);
    aurora::gx::fifo::write_data(tpl.indices, tpl.vtxCount * 2);
}

void vitaEndLeaves() {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f1);
    aurora::gx::fifo::write_u32(0);
}

// Between two calls everything lies as far away as possible and changes no depth
void vitaDrawSky(bool sky) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f0);
    aurora::gx::fifo::write_u8(sky);
}

void vitaLoadXfRows(uint32_t addr, const float* rows, uint32_t stride, uint32_t columns, bool zero) {
    const uint32_t width = zero ? 4 : columns, count = width * 3, size = 5 + count * 4;
    using namespace aurora::gx::fifo;
    uint8_t local[5 + 12 * 4 + 4];
    // Straight into the stream if there is room for one float more, which the last row may write
    const bool direct = !detail::sInDisplayList && detail::sBufferCapacity - detail::sBufferSize >= size + 4;
    uint8_t* const out = direct ? detail::sBufferData + detail::sBufferSize : local;
    out[0] = 0x10;
    out[1] = 0;
    out[2] = count - 1;
    out[3] = addr >> 8;
    out[4] = addr;
    uint8_t* p = out + 5;
    for (int r = 0; r < 3; r++, rows += stride, p += width * 4) {
        float32x4_t row = columns == 4 ? vld1q_f32(rows) : vcombine_f32(vld1_f32(rows), vld1_dup_f32(rows + 2));
        if (zero) row = vsetq_lane_f32(0.f, row, 3);
        vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(row)));
    }
    if (direct) {
        detail::sBufferSize += size;
    } else {
        write_data(out, size);
    }
}
