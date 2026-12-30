// The command stream of the graphics chip: the game writes it, a second thread (the only one that uses OpenGL)
// executes it. Same interface as Aurora's gx/fifo.cpp, with semaphores of the Vita and bigger batches.
#include "platform.hpp"
#include "render.hpp"

#include "helpers/batch.hpp"
#include "helpers/vita_jobs.h"

#include "gx/command_processor.hpp"
#include "gx/fifo.hpp"
#include "../../../extern/aurora/lib/dolphin/gx/__gx.h"

#include <arm_neon.h>
#include <algorithm>
#include <atomic>
#include <vector>
#include <bit>
#include <cstdlib>
#include <cstring>

#include <psp2/kernel/threadmgr.h>

void J3DPSCalcInverseTranspose(float (*src)[4], float (*dst)[3]);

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

// Matrices that a job writes into the stream
namespace {
struct MatrixChunk {
    float base[12];
    uint32_t count;
    struct Item {
        uint32_t offset;
        const float (*matrix)[4];
        uint16_t slot, flags;
    } items[64];
};
MatrixChunk* sChunk = nullptr;  // Being filled
const void* sChunkBase = nullptr;
uint32_t sChunkStart[16];       // Where the first matrix of a chunk is, by the number of its job
unsigned sOldestChunk = 0;      // All before are done

uint8_t* putXf(uint8_t* out, uint32_t addr, const float* rows, uint32_t stride, uint32_t columns, bool zero) {
    const uint32_t width = zero ? 4 : columns;
    out[0] = 0x10;
    out[1] = 0;
    out[2] = width * 3 - 1;
    out[3] = addr >> 8;
    out[4] = addr;
    out += 5;
    for (int r = 0; r < 3; r++, rows += stride, out += width * 4) {
        float32x4_t row = columns == 4 ? vld1q_f32(rows) : vcombine_f32(vld1_f32(rows), vld1_dup_f32(rows + 2));
        if (zero) row = vsetq_lane_f32(0.f, row, 3);
        const uint8x16_t bytes = vrev32q_u8(vreinterpretq_u8_f32(row));
        if (width == 4) {
            vst1q_u8(out, bytes);
        } else {  // Not a byte more: what follows belongs to the game thread
            vst1_u8(out, vget_low_u8(bytes));
            const uint32_t last = vgetq_lane_u32(vreinterpretq_u32_u8(bytes), 2);
            std::memcpy(out + 8, &last, 4);
        }
    }
    return out;
}

void writeMatrices(void* data) {
    const MatrixChunk& chunk = *static_cast<const MatrixChunk*>(data);
    for (uint32_t i = 0; i < chunk.count; i++) {
        const auto& item = chunk.items[i];
        Mtx m;
        MTXConcat(reinterpret_cast<const float(*)[4]>(chunk.base), item.matrix, m);
        uint8_t* out = putXf(detail::sBufferData + item.offset, item.slot * 12, m[0], 4, 4, false);
        float inverse[3][3];
        const bool uniform = item.flags & vita::MatrixUniform;
        if (!uniform) {
            J3DPSCalcInverseTranspose(m, inverse);
        }
        const float* normal = uniform ? m[0] : inverse[0];
        const uint32_t stride = uniform ? 4 : 3;
        if (item.flags & vita::MatrixToTexture) {
            out = putXf(out, (item.slot * 3 + 30) * 4, normal, stride, 3, true);
        }
        putXf(out, item.slot * 9 + 0x400, normal, stride, 3, false);
    }
}


// Up to here everything is in the stream
uint32_t completeSize() {
    using namespace vita::jobs;
    const unsigned next = counters[Matrices].submitted.load(std::memory_order_relaxed);
    while (sOldestChunk != next && !busy(Matrices, sOldestChunk)) {
        sOldestChunk++;
    }
    return sOldestChunk != next || sChunk ? sChunkStart[sOldestChunk % 16] : detail::sBufferSize;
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
    vita::finishMatrices();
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
    const uint32_t complete = completeSize();
    if (complete == sPublishedSize) {
        return;  // Later, with more
    }
    sPublishedSize = complete;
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
    vita::finishMatrices();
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
    vita::finishMatrices();
    waitIdle();
    sStreams[sWriting].processed.store(0);
    sStreams[sWriting].published.store(0);
    startStream();
}
}  // namespace aurora::gx::fifo

namespace vita {
bool matrixBaseChanged = true;

bool queueMatrix(const float (*base)[4], const float (*matrix)[4], unsigned slot, unsigned flags) {
    using namespace aurora::gx::fifo;
    const uint32_t size = 5 + 48 + (flags & MatrixToTexture ? 5 + 48 : 0) + 5 + 36;
    if (detail::sInDisplayList || detail::sBufferCapacity - detail::sBufferSize < size) {
        return false;
    }
    const bool sameBase = !matrixBaseChanged && base == sChunkBase;
    if (sChunk && (sChunk->count == std::size(sChunk->items) ||
                   (!sameBase && std::memcmp(sChunk->base, base, sizeof(sChunk->base)) != 0))) {
        sChunk = nullptr;
        jobs::submit(jobs::Matrices, writeMatrices);
    }
    if (!sChunk) {
        sChunk = static_cast<MatrixChunk*>(jobs::prepare(jobs::Matrices, sizeof(MatrixChunk), nullptr));
        if (!sChunk) {
            return false;
        }
        sChunkStart[jobs::counters[jobs::Matrices].submitted.load(std::memory_order_relaxed) % 16] = detail::sBufferSize;
        std::memcpy(sChunk->base, base, sizeof(sChunk->base));
        sChunk->count = 0;
    }
    sChunkBase = base;
    matrixBaseChanged = false;
    sChunk->items[sChunk->count++] = {detail::sBufferSize, matrix, static_cast<uint16_t>(slot), static_cast<uint16_t>(flags)};
    detail::sBufferSize += size;
    return true;
}

void finishMatrices() {
    using namespace aurora::gx::fifo;
    if (sceKernelGetThreadId() != sGameThread) {
        return;
    }
    if (sChunk) {
        sChunk = nullptr;
        jobs::submit(jobs::Matrices, writeMatrices);
    }
    jobs::wait(jobs::Matrices);
}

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
    finishMatrices();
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

bool vitaLeafCopies = true;
static std::vector<LeafCopy> sLeaves;

void vitaAddLeaf(const Mtx matrix, GXColor color) {
    color.a = 255;
    LeafCopy& copy = sLeaves.emplace_back();
    std::memcpy(copy.matrix, matrix, sizeof(Mtx));
    copy.color = color;
}

bool vitaDrawLeaves(const batch::LeafTemplate& tpl) {
    if (sLeaves.empty()) {
        return false;
    }
    if (__gx->dirtyState != 0) {  // As in GXBegin
        __GXSetDirtyState();
    }
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f3);
    aurora::gx::fifo::write_u16(tpl.uniqueCount);
    aurora::gx::fifo::write_u16(tpl.vtxCount);
    aurora::gx::fifo::write_u32(sLeaves.size());
    aurora::gx::fifo::write_data(tpl.indices, tpl.vtxCount * 2);
    aurora::gx::fifo::write_data(sLeaves.data(), sLeaves.size() * sizeof(LeafCopy));
    sLeaves.clear();
    return true;
}

void vitaEndLeaves() {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f1);
    aurora::gx::fifo::write_u32(0);
}

// Between two calls everything lies as far away as possible and changes no depth
void vitaOcclusion(uint32_t mode, float strength, float nearZ, float farZ, float scaleY) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f2);
    aurora::gx::fifo::write_u8(mode);
    for (float value : {strength, nearZ, farZ, scaleY}) {
        aurora::gx::fifo::write_f32(value);
    }
}

void vitaFocus(float blurX, float blurY, float start, bool inverse) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f8);
    for (float value : {blurX, blurY, start}) {
        aurora::gx::fifo::write_f32(value);
    }
    aurora::gx::fifo::write_u8(inverse);
}

void vitaBloom(const float* values, bool screen) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f7);
    for (int i = 0; i < 12; i++) {
        aurora::gx::fifo::write_f32(values[i]);
    }
    aurora::gx::fifo::write_u8(screen);
}

void vitaNoMoreDepths() {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f5);
}

void vitaMapPicture(bool keep) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f4);
    aurora::gx::fifo::write_u8(keep);
}

void vitaSlide(uint8_t what) {
    aurora::gx::fifo::write_u8(GX_AURORA);
    aurora::gx::fifo::write_u16(0x00f6);
    aurora::gx::fifo::write_u8(what);
}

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
