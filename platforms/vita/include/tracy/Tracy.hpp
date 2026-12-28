#pragma once
// The Vita build has no Tracy client
#define ZoneScoped
#define ZoneScopedN(x)
#define ZoneScopedC(x)
#define ZoneScopedNC(x, y)
#define ZoneNamed(x, y)
#define ZoneNamedN(x, y, z)
#define ZoneText(x, y)
#define ZoneTextF(...)
#define ZoneName(x, y)
#define ZoneNameF(...)
#define ZoneValue(x)
#define ZoneColor(x)
#define FrameMark
#define FrameMarkNamed(x)
#define FrameMarkStart(x)
#define FrameMarkEnd(x)
#define TracyPlot(x, y)
#define TracyPlotConfig(...)
#define TracyMessage(x, y)
#define TracyMessageL(x)
#define TracyAlloc(x, y)
#define TracyFree(x)
#define TracyAllocN(x, y, z)
#define TracyFreeN(x, y)
#define TracyAllocNS(...)
#define TracyFreeNS(...)
#define TracyLockable(type, name) type name
#define LockableBase(type) type
#define LockMark(x)
#define TracyFiberEnter(x)
#define TracyFiberLeave
#define TracyIsConnected false
#define TracyNoop
namespace tracy { inline void SetThreadName(const char*) {} }
