#ifndef HELPERS_MOD_HOOK_H
#define HELPERS_MOD_HOOK_H

// In front of a function that mods on the Vita can hook. Code cannot be changed there while the game runs, so the function needs
// room for a branch at its start (see platforms/vita/mods.py), and it must not be inlined. All others stay as fast as before.
#ifdef __vita__
#define MOD_HOOK __attribute__((noipa, patchable_function_entry(2)))
#else
#define MOD_HOOK
#endif

#endif
