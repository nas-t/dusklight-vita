// The DVD of the GameCube: reads the files of the game from its ISO image. NKit images work too, they keep the
// file table right. Files of mods take the place of files of the disc or come in addition.
#include "platform.hpp"

#include <aurora/dvd.h>
#include <dolphin/dvd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <strings.h>
#include <unordered_map>
#include <vector>

#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>

namespace aurora {
extern char g_gameName[4];
}

namespace {
struct Entry {
    u32 name;    // Offset in the string table
    u32 offset;  // Of the file, or the parent of a directory
    u32 next;    // Length of the file, or the entry after the directory
    bool dir;
};
std::string sPath;
SceUID sFile = -1;
std::vector<Entry> sEntries;
std::vector<char> sNames;
std::vector<u8> sDol;
DVDDiskID sDiskId;

u32 be32(const void* p) {
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

int readAt(void* out, u32 length, u64 offset) {
    u32 done = 0;
    int retries = 0;
    while (done < length) {
        const u32 part = std::min<u32>(length - done, 1024 * 1024);
        const int n = sceIoPread(sFile, (char*)out + done, part, (SceOff)(offset + done));
        if (n < 0) {  // Standby closes the files of an app
            if (++retries > 5) {
                vita::log("reading the disc image failed: 0x%08x at 0x%llx", n, offset + done);
                return -1;
            }
            sceKernelDelayThread(200000);
            sFile = sceIoOpen(sPath.c_str(), SCE_O_RDONLY, 0);
            continue;
        }
        if (n == 0) {
            break;
        }
        done += n;
    }
    return (int)done;
}

// Files of mods. The numbers of the disc's files stay, those for additional files and directories follow them and are
// never given to another path.
struct ModFile {
    void* userData = nullptr;
    u32 size = 0;
};
struct Extra {
    std::string name;
    s32 parent;
    bool dir;
    bool there;  // Otherwise from a mod that was switched off
    ModFile file;
};
AuroraOverlayCallbacks sModCallbacks;
std::unordered_map<s32, ModFile> sReplaced;
std::vector<Extra> sExtras;
std::mutex sModLock;  // For the two above. The game looks for files in several threads

s32 findExtra(s32 dir, const char* name, size_t length, bool gone = false) {
    for (size_t i = 0; i < sExtras.size(); i++) {
        const Extra& e = sExtras[i];
        if (e.parent == dir && (e.there || gone) && e.name.size() == length && strncasecmp(e.name.c_str(), name, length) == 0) {
            return s32(sEntries.size() + i);
        }
    }
    return -1;
}

const Extra* extra(s32 entry) {
    const size_t i = size_t(entry) - sEntries.size();
    return entry >= (s32)sEntries.size() && i < sExtras.size() && sExtras[i].there ? &sExtras[i] : nullptr;
}

bool isDir(s32 entry) {
    const Extra* e = extra(entry);
    return e ? e->dir : entry >= 0 && (u32)entry < sEntries.size() && sEntries[entry].dir;
}

int readFile(const DVDFileInfo* file, void* out, s32 length, s32 offset) {
    if (offset < 0 || (u32)offset >= file->length) {
        return offset == (s32)file->length ? 0 : DVD_RESULT_FATAL_ERROR;
    }
    if (void* handle = file->cb.userData) {
        if (sModCallbacks.seek(handle, offset, 0) != offset) {
            return DVD_RESULT_FATAL_ERROR;
        }
        int done = 0;
        while (done < length) {
            const int64_t n = sModCallbacks.read(handle, (uint8_t*)out + done, length - done);
            if (n < 0) {
                return DVD_RESULT_FATAL_ERROR;
            }
            if (n == 0) {
                break;
            }
            done += int(n);
        }
        return done;
    }
    // The disc has whole sectors: reads rounded up to 32 bytes go past the end of the file
    return readAt(out, length, (u64)file->startAddr + offset);
}

u32 sCurrentDir = 0;

s32 child(u32 dir, const char* name, size_t n) {
    if (dir < sEntries.size()) {
        const u32 end = sEntries[dir].next;
        for (u32 i = dir + 1; i < end; i = sEntries[i].dir ? sEntries[i].next : i + 1) {
            const char* other = &sNames[sEntries[i].name];
            if (strncasecmp(other, name, n) == 0 && other[n] == 0) {
                return (s32)i;
            }
        }
    }
    return findExtra(dir, name, n);
}

// With sModLock
s32 find(const char* path) {
    u32 dir = *path == '/' ? 0 : sCurrentDir;
    while (*path) {
        while (*path == '/') {
            path++;
        }
        const size_t n = strcspn(path, "/");
        if (n == 0) {
            break;
        }
        if (!isDir(dir)) {
            return -1;
        }
        const s32 i = child(dir, path, n);
        if (i < 0) {
            return -1;
        }
        dir = i;
        path += n;
    }
    return (s32)dir;
}

// Reads in the background, in their order
struct Request {
    DVDFileInfo* file;
    void* addr;
    s32 length;
    s32 offset;
};
Request sQueue[64];
std::atomic<u32> sHead, sTail;
SceUID sSignal = -1, sQueueLock = -1;

int worker(SceSize, void*) {
    for (;;) {
        sceKernelWaitSema(sSignal, 1, nullptr);
        const Request r = sQueue[sHead.load() % 64];
        const int n = readFile(r.file, r.addr, r.length, r.offset);
        sHead++;
        if (__atomic_load_n(&r.file->cb.state, __ATOMIC_ACQUIRE) == DVD_STATE_CANCELED) {
            continue;
        }
        r.file->cb.transferredSize = n < 0 ? 0 : n;
        __atomic_store_n(&r.file->cb.state, n < 0 ? DVD_STATE_FATAL_ERROR : DVD_STATE_END, __ATOMIC_RELEASE);
        if (r.file->callback) {
            r.file->callback(n, r.file);
        }
    }
    return 0;
}
}  // namespace

extern "C" {

bool aurora_dvd_open(const char* path) {
    sPath = path;
    sFile = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (sFile < 0) {
        return false;
    }
    u8 header[0x440];
    if (readAt(header, sizeof(header), 0) != sizeof(header) || be32(header + 0x1c) != 0xc2339f3d) {
        vita::log("%s is not a GameCube disc image", path);
        return false;
    }
    memcpy(&sDiskId, header, sizeof(sDiskId));
    memcpy(aurora::g_gameName, header, 4);
    const u32 dolAt = be32(header + 0x420), fstAt = be32(header + 0x424), fstSize = be32(header + 0x428);
    if (fstSize < 12 || fstSize > 8 * 1024 * 1024) {
        return false;
    }
    std::vector<u8> fst(fstSize);
    if (readAt(fst.data(), fstSize, fstAt) != (int)fstSize) {
        return false;
    }
    const u32 count = be32(fst.data() + 8);
    if (count == 0 || count * 12 >= fstSize) {
        return false;
    }
    sEntries.resize(count);
    sNames.assign(fst.begin() + count * 12, fst.end());
    sNames.push_back(0);
    for (u32 i = 0; i < count; i++) {
        const u8* p = fst.data() + i * 12;
        sEntries[i] = {std::min<u32>(be32(p) & 0xffffff, sNames.size() - 1), be32(p + 4), be32(p + 8), p[0] != 0};
        if (sEntries[i].dir && (sEntries[i].next > count || sEntries[i].next <= i)) {
            return false;
        }
    }
    u8 dol[0x100];
    readAt(dol, sizeof(dol), dolAt);
    u32 dolSize = 0x100;
    for (int i = 0; i < 18; i++) {
        dolSize = std::max(dolSize, be32(dol + i * 4) + be32(dol + 0x90 + i * 4));
    }
    if (dolSize < 16 * 1024 * 1024) {
        sDol.resize(dolSize);
        readAt(sDol.data(), dolSize, dolAt);
    }
    sSignal = sceKernelCreateSema("dvd", 0, 0, 64, nullptr);
    sQueueLock = sceKernelCreateMutex("dvd_queue", 0, 0, nullptr);
    const SceUID thread = sceKernelCreateThread("dvd", worker, 150, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_ALL, nullptr);
    sceKernelStartThread(thread, 0, nullptr);
    vita::log("disc image: %.6s, %u entries", (const char*)header, count);
    return true;
}

void aurora_dvd_close(void) {}
s32 aurora_dvd_base_entry_count() { return (s32)sEntries.size(); }
void DVDInit(void) {}
DVDDiskID* DVDGetCurrentDiskID(void) { return &sDiskId; }
BOOL DVDCheckDisk(void) { return TRUE; }
s32 DVDGetDriveStatus(void) { return DVD_STATE_END; }

const u8* DVDGetDOLLocation(s32* size) {
    *size = (s32)sDol.size();
    return sDol.empty() ? nullptr : sDol.data();
}

s32 DVDConvertPathToEntrynum(const char* path) {
    if (!path || sEntries.empty()) {
        return -1;
    }
    std::lock_guard lock(sModLock);
    return find(path);
}

void aurora_dvd_overlay_callbacks(const AuroraOverlayCallbacks* callbacks) { sModCallbacks = *callbacks; }

// Files that are open stay as they are
void aurora_dvd_overlay_files(const AuroraOverlayFile* files, size_t count, s32* entries) {
    std::lock_guard lock(sModLock);
    sReplaced.clear();
    for (Extra& e : sExtras) {
        e.there = false;
    }
    for (size_t f = 0; f < count; f++) {
        const ModFile file{files[f].userData, u32(files[f].size)};
        s32 entry = 0;
        for (const char* path = files[f].fileName; entry >= 0;) {
            path += strspn(path, "/");
            const size_t n = strcspn(path, "/");
            const bool last = path[n] == 0;
            if (n == 0) {
                entry = -1;
                break;
            }
            s32 next = child(entry, path, n);
            if (next < 0) {
                next = findExtra(entry, path, n, true);
                if (next < 0) {
                    next = s32(sEntries.size() + sExtras.size());
                    sExtras.push_back({std::string(path, n), entry, !last, true, {}});
                }
                Extra& e = sExtras[next - sEntries.size()];
                e.there = true;
                e.dir = !last;
            }
            entry = isDir(next) == last ? -1 : next;  // A file where others have a directory
            if (last) {
                break;
            }
            path += n;
        }
        if (entry < 0) {
            vita::log("mods: no place for %s", files[f].fileName);
        } else if ((u32)entry < sEntries.size()) {
            sReplaced[entry] = file;
        } else {
            sExtras[entry - sEntries.size()].file = file;
        }
        if (entries) {
            entries[f] = entry;
        }
    }
}

BOOL DVDConvertEntrynumToPath(s32 entry, char* path, u32 size) {
    std::lock_guard lock(sModLock);
    std::string end;
    while (const Extra* e = extra(entry)) {
        end = '/' + e->name + end;
        entry = e->parent;
    }
    if (entry < 0 || (u32)entry >= sEntries.size() || size == 0) {
        return FALSE;
    }
    std::string out;
    u32 dir = 0;
    while (dir != (u32)entry) {
        u32 i = dir + 1;
        while (i != (u32)entry && !(sEntries[i].dir && (u32)entry < sEntries[i].next)) {
            i = sEntries[i].dir ? sEntries[i].next : i + 1;
        }
        out += '/';
        out += &sNames[sEntries[i].name];
        dir = i;
    }
    out += end;
    if (out.empty()) {
        out = "/";
    }
    strncpy(path, out.c_str(), size - 1);
    path[size - 1] = 0;
    return out.size() < size;
}

BOOL DVDFastOpen(s32 entry, DVDFileInfo* file) {
    ModFile changed;
    {
        std::lock_guard lock(sModLock);
        const Extra* e = extra(entry);
        if (entry < 0 || isDir(entry) || (!e && (u32)entry >= sEntries.size())) {
            return FALSE;
        }
        const auto replaced = sReplaced.find(entry);
        changed = e ? e->file : replaced != sReplaced.end() ? replaced->second : ModFile();
    }
    memset(file, 0, sizeof(*file));
    if (changed.userData) {
        file->cb.userData = sModCallbacks.open(changed.userData);
        file->length = changed.size;
        return file->cb.userData != nullptr;
    }
    file->startAddr = sEntries[entry].offset;
    file->length = sEntries[entry].next;
    return TRUE;
}

BOOL DVDChangeDir(const char* path) {
    const s32 entry = DVDConvertPathToEntrynum(path);
    std::lock_guard lock(sModLock);
    if (!isDir(entry)) {
        return FALSE;
    }
    sCurrentDir = entry;
    return TRUE;
}

BOOL DVDLowReadDiskID(DVDDiskID* id, DVDLowCallback callback) {
    *id = sDiskId;
    if (callback) {
        callback(1);
    }
    return TRUE;
}

BOOL DVDFastOpenDir(s32 entry, DVDDir* dir) {
    std::lock_guard lock(sModLock);
    if (!isDir(entry)) {
        return FALSE;
    }
    dir->entryNum = entry;
    const bool added = (u32)entry >= sEntries.size();
    dir->location = added ? sEntries.size() : entry + 1;
    dir->next = added ? entry : sEntries[entry].next;
    return TRUE;
}

int DVDOpenDir(const char* path, DVDDir* dir) { return DVDFastOpenDir(DVDConvertPathToEntrynum(path), dir); }

int DVDReadDir(DVDDir* dir, DVDDirEntry* out) {
    u32 i = dir->location;
    if (i >= dir->next || i >= sEntries.size()) {  // After those of the disc come those of mods
        std::lock_guard lock(sModLock);
        i = std::max<u32>(i, sEntries.size());
        for (; i - sEntries.size() < sExtras.size(); i++) {
            Extra& e = sExtras[i - sEntries.size()];
            if (e.there && e.parent == (s32)dir->entryNum) {
                out->entryNum = i;
                out->isDir = e.dir;
                out->name = e.name.data();
                dir->location = i + 1;
                return TRUE;
            }
        }
        dir->location = i;
        return FALSE;
    }
    out->entryNum = i;
    out->isDir = sEntries[i].dir;
    out->name = &sNames[sEntries[i].name];
    dir->location = sEntries[i].dir ? sEntries[i].next : i + 1;
    return TRUE;
}

BOOL DVDCloseDir(DVDDir*) { return TRUE; }

BOOL DVDOpen(const char* path, DVDFileInfo* file) { return DVDFastOpen(DVDConvertPathToEntrynum(path), file); }

s32 DVDCancel(volatile DVDCommandBlock* block) {
    if (block->state == DVD_STATE_BUSY) {
        __atomic_store_n(const_cast<s32*>(&block->state), DVD_STATE_CANCELED, __ATOMIC_RELEASE);
        while (sHead.load() != sTail.load()) {  // The buffer may be freed after this call
            sceKernelDelayThread(500);
        }
    }
    return DVD_RESULT_GOOD;
}

BOOL DVDClose(DVDFileInfo* file) {
    DVDCancel(&file->cb);
    if (file->cb.userData) {
        sModCallbacks.close(file->cb.userData);
        file->cb.userData = nullptr;
    }
    return TRUE;
}

s32 DVDReadPrio(DVDFileInfo* file, void* addr, s32 length, s32 offset, s32) {
    const int n = readFile(file, addr, length, offset);
    file->cb.transferredSize = n < 0 ? 0 : n;
    file->cb.state = n < 0 ? DVD_STATE_FATAL_ERROR : DVD_STATE_END;
    return n;
}

BOOL DVDReadAsyncPrio(DVDFileInfo* file, void* addr, s32 length, s32 offset, DVDCallback callback, s32) {
    file->callback = callback;
    file->cb.addr = addr;
    file->cb.length = length;
    file->cb.offset = offset;
    file->cb.transferredSize = 0;
    file->cb.state = DVD_STATE_BUSY;
    sceKernelLockMutex(sQueueLock, 1, nullptr);
    while (sTail.load() - sHead.load() >= 64) {
        sceKernelDelayThread(500);
    }
    sQueue[sTail.load() % 64] = {file, addr, length, offset};
    sTail++;
    sceKernelUnlockMutex(sQueueLock, 1);
    sceKernelSignalSema(sSignal, 1);
    return TRUE;
}

s32 DVDGetCommandBlockStatus(const DVDCommandBlock* block) { return __atomic_load_n(&block->state, __ATOMIC_ACQUIRE); }
s32 DVDGetFileInfoStatus(const DVDFileInfo* file) { return DVDGetCommandBlockStatus(&file->cb); }
s32 DVDGetTransferredSize(DVDFileInfo* file) { return (s32)file->cb.transferredSize; }
}
