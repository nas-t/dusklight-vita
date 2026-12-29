// Switches and counters of the shortcuts taken over from DuskOnVita (MIT, include/helpers/duskonvita/LICENSE).
// fast=0 in args.txt: the original code, fast=1: on (default), fast=2: both, and every difference is counted.
#include "helpers/batch.hpp"
#include "platform.hpp"

#include <cstdio>

extern "C" int twv_fast_joints_mode;  // J3DJoint.cpp

namespace vita {
int fastMode = 1;
static struct { unsigned calls, wrong; } s_counts[32];

void applyFast() {
    twv_fast_joints_mode = fastMode;
    vitaLeafCopies = fastMode != 0;
}

// Text for the log: which shortcut was compared how often, and how often it was wrong
void describeFast(char* text, unsigned size) {
    unsigned used = 0;
    text[0] = 0;
    for (unsigned i = 0; i < 32 && used < size; i++) {
        if (s_counts[i].calls) {
            used += snprintf(text + used, size - used, " %u: %u/%u", i, s_counts[i].wrong, s_counts[i].calls);
        }
    }
}
}  // namespace vita

extern "C" int twv_vita_fast_actor_mode(int) {
    return vita::fastMode;
}
extern "C" void twv_vita_fast_actor_count(int which, int, int mismatch) {
    if (vita::fastMode == 2 && mismatch >= 0) {
        vita::s_counts[which].calls++;
        vita::s_counts[which].wrong += mismatch != 0;
    }
}
extern "C" int twv_vita_fast_hud() {
    return vita::fastMode;
}
extern "C" void twv_vita_fast_hud_note(int what) {
    if (what >= 2) {
        twv_vita_fast_actor_count(31, 0, what == 3);
    }
}
