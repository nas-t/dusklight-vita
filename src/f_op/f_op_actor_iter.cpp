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
// From DuskOnVita, patch 32: --vita-fast-search, the actor queue's searches (fopAcM_SearchByID,
// fopAcM_SearchByName, fopAcM_Search). Same rule as fpcLyIt_AllJudge (f_pc_layer_iter.cpp): the
// queue's tags and tag data from one walk, handed to the judge from an array while no node list
// anywhere changed (twv_cls_generation); once a judge changed one, the loop goes on as cNdIt_Judge
// from the next node it had already read. verify: the original loop, and the kept array compared
// with a fresh walk.
#include "SSystem/SComponent/c_node.h"
#include "SSystem/SComponent/c_tag.h"
#include <string.h>
extern "C" int twv_vita_fast_actor_mode(int which);
extern "C" void twv_vita_fast_actor_count(int which, int fast, int mismatch);
extern "C" unsigned int twv_cls_generation;

namespace {
enum { TWV_FAST_SEARCH = 1 };

struct ActorQueueKeep {
    enum { MAX_TAGS = 1024 };
    create_tag_class* tags[MAX_TAGS];
    void* data[MAX_TAGS];
    int count;
};

ActorQueueKeep s_actorKeep;
ActorQueueKeep s_actorFresh;
unsigned int s_actorKeepGeneration;
bool s_actorKeepValid = false;

// cLsIt_Judge's order without judges: nothing when mSize is 0, else the head and its links.
static bool actor_collect(ActorQueueKeep* keep) {
    keep->count = 0;
    if (g_fopAcTg_Queue.mSize > 0) {
        for (node_class* node = g_fopAcTg_Queue.mpHead; node != NULL; node = node->mpNextNode) {
            if (keep->count >= ActorQueueKeep::MAX_TAGS) {
                return false;
            }
            keep->tags[keep->count] = (create_tag_class*)node;
            keep->data[keep->count] = ((create_tag_class*)node)->mpTagData;
            keep->count++;
        }
    }
    return true;
}

static const ActorQueueKeep* actor_kept(bool* walked) {
    *walked = false;
    if (!s_actorKeepValid || s_actorKeepGeneration != twv_cls_generation) {
        const unsigned int generation = twv_cls_generation;
        s_actorKeepValid = actor_collect(&s_actorKeep);
        s_actorKeepGeneration = generation;
        *walked = true;
    }
    return s_actorKeepValid ? &s_actorKeep : NULL;
}

// Every entry is read before the judge runs (a judge's own search may take the kept walk again,
// only once a list changed, and then this loop leaves the array at once).
static void* actor_fast(const ActorQueueKeep* keep, fopAcIt_JudgeFunc func, void* userData) {
    const unsigned int generation = twv_cls_generation;
    const int count = keep->count;
    for (int i = 0; i < count; i++) {
        void* const data = keep->data[i];
        node_class* node = i + 1 < count ? &keep->tags[i + 1]->mpNode : NULL;
        void* ret = func(data, userData);
        if (ret != NULL) {
            return ret;
        }
        if (twv_cls_generation != generation) {
            // cNdIt_Judge from the node it had already read as next, links read live.
            node_class* pNext = NODE_GET_NEXT(node);
            while (node) {
                ret = func(((create_tag_class*)node)->mpTagData, userData);
                if (ret != NULL) {
                    return ret;
                }
                node = pNext;
                pNext = NODE_GET_NEXT(pNext);
            }
            return NULL;
        }
    }
    return NULL;
}
}  // namespace
#endif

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

#ifdef __vita__
    const int fastMode = twv_vita_fast_actor_mode(TWV_FAST_SEARCH);
    if (fastMode == 1) {
        bool walked;
        const ActorQueueKeep* keep = actor_kept(&walked);
        if (keep != NULL) {
            twv_vita_fast_actor_count(TWV_FAST_SEARCH, walked ? 2 : 1, -1);
            return actor_fast(keep, i_judgeFunc, i_data);
        }
        twv_vita_fast_actor_count(TWV_FAST_SEARCH, 0, -1);
    } else if (fastMode == 2) {
        bool walked;
        const ActorQueueKeep* keep = actor_kept(&walked);
        int mismatch = -1;
        if (keep != NULL) {
            mismatch = !actor_collect(&s_actorFresh) || s_actorFresh.count != keep->count ||
                       memcmp(s_actorFresh.tags, keep->tags, sizeof(keep->tags[0]) * keep->count) != 0 ||
                       memcmp(s_actorFresh.data, keep->data, sizeof(keep->data[0]) * keep->count) != 0;
        }
        twv_vita_fast_actor_count(TWV_FAST_SEARCH, keep != NULL ? (walked ? 2 : 1) : 0, mismatch);
    } else {
        twv_vita_fast_actor_count(TWV_FAST_SEARCH, 0, -1);
    }
#endif

    return cLsIt_Judge(&g_fopAcTg_Queue, (cNdIt_JudgeFunc)cTgIt_JudgeFilter, &userData);
}
