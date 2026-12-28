/**
 * f_op_actor_iter.cpp
 * Actor Process Iterator
 */

#include "f_op/f_op_actor_iter.h"
#include "SSystem/SComponent/c_list_iter.h"
#include "SSystem/SComponent/c_tag_iter.h"
#include "f_op/f_op_actor_tag.h"

int fopAcIt_Executor(fopAcIt_ExecutorFunc i_execFunc, void* i_data) {
    struct {
        fopAcIt_ExecutorFunc func;
        void* data;
    } userData;
    userData.func = i_execFunc;
    userData.data = i_data;

    return cLsIt_Method(&g_fopAcTg_Queue, (cNdIt_MethodFunc)cTgIt_MethodCall, &userData);
}

#ifdef __vita__
extern u32 g_fopAcTg_changes;
void* fpcSch_JudgeByID(void* i_proc, void* i_data);

static void* judge(fopAcIt_JudgeFunc i_judgeFunc, void* i_data);

// Searches by ID go through all actors, hundreds of times in a frame, and find the same until one comes or goes
void* fopAcIt_Judge(fopAcIt_JudgeFunc i_judgeFunc, void* i_data) {
    if (i_judgeFunc != (fopAcIt_JudgeFunc)fpcSch_JudgeByID) {
        return judge(i_judgeFunc, i_data);
    }
    static struct {
        u32 id, changes;
        void* actor;
    } known[256];
    const u32 id = *(const u32*)i_data;
    auto& entry = known[id & 255];
    if (entry.id != id || entry.changes != g_fopAcTg_changes + 1) {
        entry.actor = judge(i_judgeFunc, i_data);
        entry.id = id;
        entry.changes = g_fopAcTg_changes + 1;
    }
    return entry.actor;
}

static void* judge(fopAcIt_JudgeFunc i_judgeFunc, void* i_data) {
#else
void* fopAcIt_Judge(fopAcIt_JudgeFunc i_judgeFunc, void* i_data) {
#endif
    struct {
        fopAcIt_JudgeFunc func;
        void* data;
    } userData;
    userData.func = i_judgeFunc;
    userData.data = i_data;

    return cLsIt_Judge(&g_fopAcTg_Queue, (cNdIt_JudgeFunc)cTgIt_JudgeFilter, &userData);
}
