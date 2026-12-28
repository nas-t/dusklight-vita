// Files of SDL on top of the files of the Vita: saves and settings go through them.
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_video.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/rng.h>

struct SDL_IOStream {
    SceUID file;
    SDL_IOStatus status;
};

static thread_local char sError[256];

static bool check(int result, const char* what) {
    if (result < 0) {
        return SDL_SetError("%s: 0x%08x", what, result);
    }
    return true;
}

extern "C" {
const char* SDL_GetError() { return sError; }
bool SDL_SetError(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(sError, sizeof(sError), format, args);
    va_end(args);
    return false;
}

SDL_IOStream* SDL_IOFromFile(const char* path, const char* mode) {
    int flags = mode[0] == 'r' ? SCE_O_RDONLY : mode[0] == 'w' ? SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC : SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND;
    if (strchr(mode, '+')) flags = (flags & ~SCE_O_WRONLY) | SCE_O_RDWR;
    if (strchr(mode, 'x')) flags |= SCE_O_EXCL;
    const SceUID file = sceIoOpen(path, flags, 0666);
    if (!check(file, path)) {
        return nullptr;
    }
    return new SDL_IOStream{file, SDL_IO_STATUS_READY};
}
bool SDL_CloseIO(SDL_IOStream* stream) {
    const int result = sceIoClose(stream->file);
    delete stream;
    return check(result, "close");
}
size_t SDL_ReadIO(SDL_IOStream* stream, void* data, size_t size) {
    const int n = sceIoRead(stream->file, data, size);
    stream->status = n < 0 ? SDL_IO_STATUS_ERROR : static_cast<size_t>(n) < size ? SDL_IO_STATUS_EOF : SDL_IO_STATUS_READY;
    return check(n, "read") ? n : 0;
}
size_t SDL_WriteIO(SDL_IOStream* stream, const void* data, size_t size) {
    const int n = sceIoWrite(stream->file, data, size);
    stream->status = n < 0 ? SDL_IO_STATUS_ERROR : SDL_IO_STATUS_READY;
    return check(n, "write") ? n : 0;
}
Sint64 SDL_SeekIO(SDL_IOStream* stream, Sint64 offset, SDL_IOWhence whence) { return sceIoLseek(stream->file, offset, static_cast<SceIoSeekMode>(whence)); }
Sint64 SDL_GetIOSize(SDL_IOStream* stream) {
    SceIoStat stat;
    return check(sceIoGetstatByFd(stream->file, &stat), "size") ? stat.st_size : -1;
}
SDL_IOStatus SDL_GetIOStatus(SDL_IOStream* stream) { return stream->status; }
bool SDL_FlushIO(SDL_IOStream* stream) { return check(sceIoSyncByFd(stream->file, 0), "sync"); }

bool SDL_RemovePath(const char* path) {
    SceIoStat stat;
    if (sceIoGetstat(path, &stat) < 0) {
        return true;
    }
    return check(SCE_S_ISDIR(stat.st_mode) ? sceIoRmdir(path) : sceIoRemove(path), path);
}
bool SDL_RenamePath(const char* from, const char* to) {
    // sceIoRename does not replace a file. The old one stays under another name until the new one is there.
    const std::string old = std::string(to) + ".old";
    sceIoRemove(old.c_str());
    const bool had = sceIoRename(to, old.c_str()) >= 0;
    const int result = sceIoRename(from, to);
    if (result < 0) {
        if (had) sceIoRename(old.c_str(), to);
    } else if (had) {
        sceIoRemove(old.c_str());
    }
    return check(result, to);
}
bool SDL_CreateDirectory(const char* path) {
    std::string part;
    for (const char* p = path;; p++) {
        if ((*p == '/' || *p == 0) && !part.empty() && part.back() != ':') {
            sceIoMkdir(part.c_str(), 0777);
        }
        if (*p == 0) break;
        part += *p;
    }
    SceIoStat stat;
    return check(sceIoGetstat(path, &stat), path);
}
bool SDL_GetPathInfo(const char* path, SDL_PathInfo* info) {
    SceIoStat stat;
    if (!check(sceIoGetstat(path, &stat), path)) {
        return false;
    }
    if (info) {
        *info = {};
        info->type = SCE_S_ISDIR(stat.st_mode) ? SDL_PATHTYPE_DIRECTORY : SDL_PATHTYPE_FILE;
        info->size = stat.st_size;
    }
    return true;
}
Uint32 SDL_rand_bits() {
    Uint32 value = 0;
    sceKernelGetRandomNumber(&value, sizeof(value));
    return value;
}

// No window, keyboard and mouse
bool SDL_GetWindowSafeArea(SDL_Window*, SDL_Rect*) { return false; }
bool SDL_GetGamepadButton(SDL_Gamepad*, SDL_GamepadButton) { return false; }
const bool* SDL_GetKeyboardState(int* count) {
    static bool none;
    if (count) *count = 0;
    return &none;
}
SDL_MouseButtonFlags SDL_GetMouseState(float* x, float* y) {
    if (x) *x = 0;
    if (y) *y = 0;
    return 0;
}
}
