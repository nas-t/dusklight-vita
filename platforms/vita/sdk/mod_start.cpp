// Start and end of a mod on the Vita. make_mod.py links this file to every mod.
extern "C" {
extern char mod_meta[], mod_ctx[];
int mod_initialize(void*);
int mod_update(void*);
int mod_shutdown(void*);

extern void (*__preinit_array_start[])();
extern void (*__preinit_array_end[])();
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
void* __dso_handle = nullptr;

// Destructors of static objects run when the mod ends, not when the game does
static struct End {
    void (*function)(void*);
    void* object;
} ends[256];
static int endCount;

int __cxa_atexit(void (*function)(void*), void* object, void*) {
    if (endCount == 256) {
        return -1;
    }
    ends[endCount++] = {function, object};
    return 0;
}

static void* lookup(const char* name) {
    const struct {
        const char* name;
        void* address;
    } symbols[] = {{"mod_meta", mod_meta}, {"mod_ctx", mod_ctx}, {"mod_initialize", reinterpret_cast<void*>(mod_initialize)},
                   {"mod_update", reinterpret_cast<void*>(mod_update)}, {"mod_shutdown", reinterpret_cast<void*>(mod_shutdown)}};
    for (const auto& symbol : symbols) {
        if (__builtin_strcmp(symbol.name, name) == 0) {
            return symbol.address;
        }
    }
    return nullptr;
}

// Receives a pointer to ModStart of src/mods.cpp
int module_start(unsigned size, void* const* arguments) {
    if (size != sizeof(void*)) {
        return 1;  // Not started by the game
    }
    for (auto f = __preinit_array_start; f < __preinit_array_end; f++) {
        (*f)();
    }
    for (auto f = __init_array_start; f < __init_array_end; f++) {
        (*f)();
    }
    *static_cast<void* (**)(const char*)>(arguments[0]) = lookup;
    return 0;
}

int module_stop(unsigned, const void*) {
    while (endCount > 0) {
        endCount--;
        ends[endCount].function(ends[endCount].object);
    }
    return 0;
}
}
