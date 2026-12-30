// vitaGL can compile shaders in Cg with SceShaccCg, a library of Sony, through vitaShaRK. This game brings all its programs
// itself (shader_cg.cpp). So these functions take the place of both libraries, and nothing of them gets linked or loaded.
#include <stddef.h>

int shark_init(const char* path) { return 0; }
void shark_end(void) {}
void shark_set_allocators(void* (*allocate)(size_t), void (*release)(void*)) {}
void shark_install_log_cb(void* callback) {}
void shark_set_warnings_level(int level) {}
void shark_set_shader_association_path(const char* path) {}
void* shark_compile_shader_extended(const char* source, unsigned* size, int type, int opt, int math, int precision, int ints) { return NULL; }
const void* shark_get_internal_compile_output(void) { return NULL; }
void shark_clear_output(void) {}
const void* sceShaccCgGetFirstParameter(const void* program) { return NULL; }
const void* sceShaccCgGetNextParameter(const void* parameter) { return NULL; }
unsigned sceShaccCgGetParameterBufferIndex(const void* parameter) { return 0; }
int sceShaccCgGetParameterClass(const void* parameter) { return 0; }
const char* sceShaccCgGetParameterName(const void* parameter) { return ""; }
const char* sceShaccCgGetParameterUserType(const void* parameter) { return ""; }
