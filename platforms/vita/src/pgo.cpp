// Only in builds with DUSK_VITA_PGO=generate: writes how often each part of the code ran, for the compiler.
#include "platform.hpp"
#ifdef DUSK_PGO
#include <cstdio>
#include <cstdlib>
#include <psp2/io/fcntl.h>
#include <vector>

struct gcov_info;
extern "C" {
extern const gcov_info* const __start_gcov_info[];
extern const gcov_info* const __stop_gcov_info[];
void __gcov_info_to_gcda(const gcov_info*, void (*filename)(const char*, void*), void (*dump)(const void*, unsigned, void*),
                         void* (*allocate)(unsigned, void*), void*);
void __gcov_filename_to_gcfn(const char*, void (*dump)(const void*, unsigned, void*), void*);
}

namespace {
std::vector<unsigned char> out;
SceUID file;
void flush() {
    sceIoWrite(file, out.data(), out.size());
    out.clear();
}
void dump(const void* data, unsigned size, void*) {
    const auto* p = static_cast<const unsigned char*>(data);
    out.insert(out.end(), p, p + size);
    if (out.size() > 1024 * 1024) flush();
}
void filename(const char* name, void*) { __gcov_filename_to_gcfn(name, dump, nullptr); }
void* allocate(unsigned size, void*) { return malloc(size); }
}  // namespace

namespace vita {
void dumpCounts() {
    out.reserve(1100 * 1024);
    file = sceIoOpen(DATA_DIR "/counts.part", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    for (auto* i = __start_gcov_info; i != __stop_gcov_info; i++) {
        const gcov_info* info = *i;
        asm("" : "+r"(info));
        __gcov_info_to_gcda(info, filename, dump, allocate, nullptr);
    }
    flush();
    sceIoClose(file);
    sceIoRemove(DATA_DIR "/counts.gcfn");
    sceIoRename(DATA_DIR "/counts.part", DATA_DIR "/counts.gcfn");
}
}  // namespace vita
#else
namespace vita {
void dumpCounts() {}
}  // namespace vita
#endif
