// One log for the game, Borealis, Aurora and vitaGL: ux0:data/dusklight/log.txt and the console of the system.
#include "platform.hpp"

#include <borealis/log.hpp>

#include <aurora/lib/logging.hpp>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

namespace vita {
namespace {
constexpr const char* kNames[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"};
SceUID sFile = -1;
SceUID sLock = -1;
unsigned sWritten;
int sLevel = 2;

// Writing takes about 10 ms, so another thread does it
char sBuffers[2][64 * 1024];
unsigned sUsed[2], sCurrent;
SceUID sWriteLock = -1;

void put(const char* data, unsigned size) {
    if (sceIoWrite(sFile, data, size) < 0) {  // The file handle does not survive standby
        sFile = sceIoOpen(DATA_DIR "/log.txt", SCE_O_WRONLY | SCE_O_APPEND, 0666);
        sceIoWrite(sFile, data, size);
    }
}

void flushLog() {
    sceKernelLockMutex(sWriteLock, 1, nullptr);
    sceKernelLockMutex(sLock, 1, nullptr);
    const unsigned full = sCurrent;
    sCurrent ^= 1;
    sceKernelUnlockMutex(sLock, 1);
    if (sUsed[full]) {
        put(sBuffers[full], sUsed[full]);
        sUsed[full] = 0;
    }
    sceKernelUnlockMutex(sWriteLock, 1);
}

int logThread(SceSize, void*) {
    for (;;) {
        sceKernelDelayThread(200 * 1000);
        flushLog();
    }
}
}  // namespace

void logOpen() {
    sLock = sceKernelCreateMutex("log", 0, 0, nullptr);
    sceIoRename(DATA_DIR "/log.txt", DATA_DIR "/log.old.txt");
    sFile = sceIoOpen(DATA_DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    sWriteLock = sceKernelCreateMutex("log_file", 0, 0, nullptr);
    const SceUID thread = sceKernelCreateThread("log", logThread, 180, 16 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    sceKernelStartThread(thread, 0, nullptr);
}

void logLevel(int level) { sLevel = level; }

void logWrite(int level, const char* module, const char* text, size_t length) {
    char line[1200];
    const unsigned ms = (unsigned)(sceKernelGetProcessTimeWide() / 1000);
    int n = snprintf(line, sizeof(line), "%6u.%03u %-5s %s: %.*s\n", ms / 1000, ms % 1000, kNames[level], module,
                     (int)(length < 1000 ? length : 1000), text);
    if (n >= (int)sizeof(line)) {
        n = sizeof(line) - 1;
    }
    sceClibPrintf("%s", line);
    // A message in every frame must not fill the memory card
    if (sFile >= 0 && (sWritten < 4 * 1024 * 1024 || level >= 5)) {
        for (;;) {
            sceKernelLockMutex(sLock, 1, nullptr);
            const bool fits = sUsed[sCurrent] + n <= sizeof(sBuffers[0]);
            if (fits) {
                memcpy(sBuffers[sCurrent] + sUsed[sCurrent], line, n);
                sUsed[sCurrent] += n;
                sWritten += n;
            }
            sceKernelUnlockMutex(sLock, 1);
            if (fits) {
                break;
            }
            flushLog();
        }
        if (level >= 4) {  // Perhaps the last words
            flushLog();
        }
    }
}

void log(const char* format, ...) {
    char text[900];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    logWrite(2, "vita", text, n < (int)sizeof(text) ? n : sizeof(text) - 1);
}

[[noreturn]] void die() {
    if (sFile >= 0) {
        flushLog();
        sceIoSyncByFd(sFile, 0);
    }
    abort();
}
}  // namespace vita

namespace borealis::log::detail {
bool enabled(LogLevel level, std::string_view) noexcept { return (int)level >= vita::sLevel; }
void write(LogLevel level, std::string_view module, std::string_view text) {
    if ((int)level < vita::sLevel) {
        return;
    }
    // Every function that the PC version does not implement either reports this once per call
    if (text.find("is a stub") != std::string_view::npos) {
        return;
    }
    char name[64];
    snprintf(name, sizeof(name), "%.*s", (int)module.size(), module.data());
    vita::logWrite((int)level, name, text.data(), text.size());
}
void write_fatal(std::string_view module, std::string_view text) {
    char name[64];
    snprintf(name, sizeof(name), "%.*s", (int)module.size(), module.data());
    vita::logWrite(5, name, text.data(), text.size());
    vita::die();
}
}  // namespace borealis::log::detail

namespace borealis::log {
LogLevel level() { return (LogLevel)vita::sLevel; }
void set_level(LogLevel level) { vita::sLevel = (int)level; }
void flush() {}
const char* file_path() { return DATA_DIR "/log.txt"; }
}  // namespace borealis::log

namespace aurora {
void log_internal(AuroraLogLevel level, const char* module, const char* message, unsigned int len) noexcept {
    vita::logWrite((int)level + 1, module, message, len);
    if (level == LOG_FATAL) {
        vita::die();
    }
}
}  // namespace aurora

// Messages of vitaGL (LOG_ERRORS)
extern "C" void vgl_file_log(const char* format, ...) {
    char text[900];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    vita::logWrite(3, "vitaGL", text, n < (int)sizeof(text) ? n : sizeof(text) - 1);
}
