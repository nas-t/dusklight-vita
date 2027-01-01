#!/usr/bin/env python3
"""Builds Dusklight for the PS Vita without cmake.

  python platforms/vita/build.py             compile, link and pack
  python platforms/vita/build.py -c [text]   compile only (files whose path contains text)
  options: -j N   processes      -k   show every error instead of a summary
           --objs-only  no link

VITASDK names the SDK. Dependencies (headers and sources) are expected in
DUSK_VITA_DEPS (default: ../deps next to the checkout), the output goes to
DUSK_VITA_BUILD (default: ../build).
"""
import concurrent.futures as cf
import hashlib
import json
import os
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

VITA = Path(__file__).resolve().parent
ROOT = VITA.parent.parent
DEPS = Path(os.environ.get("DUSK_VITA_DEPS", ROOT.parent / "deps"))
# DUSK_VITA_PGO=generate builds a slow version that counts what runs (tools/pgo.py), into a directory of its own. What it
# counted is then used by every other build.
PGO = os.environ.get("DUSK_VITA_PGO", "use")
OUT = Path(os.environ.get("DUSK_VITA_BUILD", ROOT.parent / ("build_pgo" if PGO == "generate" else "build")))
COUNTS = Path(os.environ.get("DUSK_VITA_COUNTS", ROOT.parent / "counts"))
SDK = Path(os.environ.get("VITASDK", ROOT.parent.parent / "vitaRCT2/toolchain/vitasdk"))
VITAGL = Path(os.environ.get("DUSK_VITA_VITAGL", ROOT.parent / "vitaGL2"))
# The compiler for shaders that nobody has seen before
SHADERC = Path(os.environ.get("DUSK_VITA_SHADERC", ROOT.parent.parent / "OpenCg-Vita/vita-shaderc"))
AURORA = ROOT / "extern/aurora"
EXE = ".exe" if os.name == "nt" else ""

sys.path.insert(0, str(VITA))
import sources  # noqa: E402


def tool(name):
    return str(SDK / "bin" / (name + EXE))


def env():
    tmp = OUT / "tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    return dict(os.environ, TMP=str(tmp), TEMP=str(tmp), TMPDIR=str(tmp), VITASDK=str(SDK))


CC, CXX = tool("arm-vita-eabi-gcc"), tool("arm-vita-eabi-g++")

BASE = """-O2 -g1 -fno-short-enums -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -fsigned-char -ffunction-sections -fdata-sections
 -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -fno-math-errno -fno-trapping-math -ffp-contract=off
 -mno-unaligned-access
 -Wno-multichar -w -D__VITA__=1 -DTARGET_VITA=1 -D_GNU_SOURCE=1
 -U__INT32_TYPE__ -D__INT32_TYPE__=int""".split() + ["-U__UINT32_TYPE__", "-D__UINT32_TYPE__=unsigned int"]
BASE.remove("-mno-unaligned-access")
CXXF = "-std=gnu++23 -Wno-trigraphs -fno-threadsafe-statics".split()
CXXF.remove("-fno-threadsafe-statics")
CF = ["-std=gnu11"]

GAME_DEFS = ["TARGET_PC=1", "WIDESCREEN_SUPPORT=1", "AVOID_UB=1", "VERSION=0", "MTX_USE_PS=1", "PARTIAL_DEBUG=1",
             "DUSK_BUILDING_GAME=1", "DUSK_HAS_FUNCHOOK=0", "DUSK_HAS_PREPATCH=1", "DUSK_CODE_MODS=1", "AURORA=1", 'BOREALIS_BUILD_TYPE="Release"']
RELEASE = ["NDEBUG=1", "NDEBUG_DEFINED=1", "DEBUG_DEFINED=0"]
AURORA_DEFS = ["AURORA=1", "TARGET_PC=1", "MTX_USE_PS=1", "AURORA_ENABLE_GX=1", "NDEBUG=1", "FMT_HEADER_ONLY_OFF=1"]


def inc():
    return [VITA / "include", ROOT / "include", ROOT / "assets/GZ2E01", ROOT / "libs/JSystem/include",
            AURORA / "include/dolphin", AURORA / "include", ROOT / "sdk/include", ROOT / "src", ROOT / "extern",
            ROOT / "extern/borealis/include", ROOT / "libs/freeverb/include", OUT / "gen",
            DEPS / "fmt/include", DEPS / "xxhash", DEPS / "abseil", DEPS / "json/include", DEPS / "json/single_include",
            DEPS / "sdl3/include", DEPS / "imgui", DEPS / "cxxopts/include", DEPS / "picosha2", DEPS / "bcdec", DEPS / "miniz", DEPS / "rmlui/Include"]


def shaderc_library():
    return SHADERC / "build-vita/libvita_shaderc.a"


def flags_for(group, src):
    cxx = src.suffix != ".c"
    f = BASE + (CXXF if cxx else CF)
    defs = {"game": GAME_DEFS + RELEASE, "dusk": GAME_DEFS + RELEASE, "jsystem": GAME_DEFS + ["NDEBUG=1"],
            "nodebug": GAME_DEFS + ["NDEBUG=1"], "aurora": AURORA_DEFS, "vita": GAME_DEFS + RELEASE + ["AURORA_ENABLE_GX=1"],
            "dep": ["NDEBUG=1"]}[group]
    f += ["-D" + d for d in defs] + ["-I" + str(i).replace("\\", "/") for i in inc()]
    if group == "aurora":
        f += ["-I" + str(AURORA / "lib"), "-I" + str(AURORA / "include/dolphin")]
    if group == "jsystem":
        f += ["-I" + str(ROOT / "libs/freeverb/include/freeverb")]
    if group == "dep":
        f = [x for x in f if x != "-fno-delete-null-pointer-checks"]
        f += ["-I" + str(DEPS / "fmt/src")]
    if group in ("vita", "aurora") or any(x in str(src).replace("\\", "/") for x in ("/J3DGraph", "/freeverb/", "DuskDsp", "/JKernel/JKRHeap", "/d/d_bg_", "/c_bg_", "/c_m3d", "/c_math", "/c_node", "/c_tag", "/JGeometry", "/J3DGraphAnimator", "/f_pc/", "/m_Do_mtx", "/c_xyz", "/c_sxyz")):
        f = ["-O3" if x == "-O2" else x for x in f]
    if PGO == "generate" and group != "dep" and src.name != "pgo.cpp" and src.name != "x.cpp":
        f += ["-fprofile-arcs", "-fprofile-update=single", "-fprofile-info-section=gcov_info"]
    if group == "vita":
        f += ["-DDUSK_PGO"] if PGO == "generate" else []
        f += ["-I" + str(AURORA / "lib"), "-I" + str(VITAGL / "source")]
        f += ["-I" + str(SHADERC / "vita")]
    return f


def rel(p):
    for base, name in ((ROOT, ""), (DEPS, "deps/")):
        try:
            return name + str(Path(p).resolve().relative_to(base.resolve())).replace("\\", "/")
        except ValueError:
            pass
    return str(p)


def digest(x):
    return hashlib.sha1("\0".join(x).encode()).hexdigest()


_mtime = {}
_rsp, _rsp_lock = set(), threading.Lock()


def mtime(p):
    if p not in _mtime:
        try:
            _mtime[p] = os.stat(p).st_mtime_ns
        except OSError:
            _mtime[p] = 1 << 62
    return _mtime[p]


def deps_of(d):
    text = d.read_text(errors="replace").replace("\\\n", " ").replace("\\ ", "\0")
    m = re.match(r"^.*?:\s(.*)$", text, re.S)
    body = m.group(1).split("\n")[0] if m else ""
    return [x.replace("\0", " ") for x in body.split()]


def fresh(obj, dep, stamp, cmdhash):
    if not (obj.exists() and dep.exists() and stamp.exists()) or stamp.read_text() != cmdhash:
        return False
    t = os.stat(obj).st_mtime_ns
    return all(mtime(x) <= t for x in deps_of(dep))


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, errors="replace", env=ENV, **kw)


def compile_one(group, src, pch=None):
    obj = OUT / "obj" / group / (re.sub(r"[/\\:]", "_", rel(src)) + ".o")
    dep, stamp = obj.with_suffix(".d"), obj.with_suffix(".cmd")
    f = flags_for(group, src)
    if pch and src.suffix != ".c":
        f = f + ["-include", str(pch).replace("\\", "/"), "-Winvalid-pch"]
    # Response file: the command line gets too long for Windows
    h = digest(f)
    counts, extra = COUNTS / group / (re.sub(r"[/\\:]", "_", rel(src)) + ".gcda"), []
    if PGO == "use" and counts.exists():
        beside = obj.with_suffix(".gcda")  # Where the compiler looks
        if not beside.exists() or beside.read_bytes() != counts.read_bytes():
            beside.write_bytes(counts.read_bytes())
        extra = ["-fprofile-use", "-fprofile-correction", "-fprofile-partial-training", "-fno-profile-values", "-Wno-coverage-mismatch", "-Wno-missing-profile"]
        if obj.exists() and mtime(str(counts)) > os.stat(obj).st_mtime_ns:
            stamp.unlink(missing_ok=True)
    if fresh(obj, dep, stamp, h) and (not pch or mtime(str(pch) + ".gch") <= os.stat(obj).st_mtime_ns):
        return src, 0, "", False
    rsp = OUT / "rsp" / (h + ".rsp")
    with _rsp_lock:
        if h not in _rsp:
            rsp.write_text("\n".join('"' + x.replace("\\", "/").replace('"', '\\"') + '"' for x in f))
            _rsp.add(h)
    r = run([CXX if src.suffix != ".c" else CC, "@" + str(rsp), *extra, "-fmax-errors=12", "-MMD", "-MF", dep, "-c", src, "-o", obj])
    if r.returncode == 0:
        stamp.write_text(h)
    else:
        obj.unlink(missing_ok=True)
    return src, r.returncode, r.stderr, True


def build_pch(group):
    """The big game headers, precompiled once per flag set."""
    head = OUT / "pch" / group / "dusk_pch.hpp"
    head.parent.mkdir(parents=True, exist_ok=True)
    text = f'#include "{(ROOT / "include/dusk_pch.hpp").as_posix()}"\n'
    if not head.exists() or head.read_text() != text:
        head.write_text(text)
    gch, dep, stamp = Path(str(head) + ".gch"), head.with_suffix(".d"), head.with_suffix(".cmd")
    f = flags_for(group, Path("x.cpp"))
    h = digest(f)
    if fresh(gch, dep, stamp, h):
        return head
    print("precompiled header:", group, flush=True)
    r = run([CXX, *f, "-fmax-errors=30", "-MMD", "-MF", dep, "-x", "c++-header", head, "-o", gch])
    if r.returncode:
        print(r.stderr[:12000])
        sys.exit("precompiled header failed")
    stamp.write_text(h)
    _mtime.pop(str(gch), None)
    return head


def main():
    args = sys.argv[1:]
    jobs, only, verbose, link = os.cpu_count() - 2, None, False, True
    while args:
        a = args.pop(0)
        if a == "-j":
            jobs = int(args.pop(0))
        elif a == "-k":
            verbose = True
        elif a == "--objs-only":
            link = False
        elif a == "-c":
            link = False
            if args and not args[0].startswith("-"):
                only = args.pop(0)
        else:
            sys.exit(__doc__)
    for d in ("obj", "rsp", "gen"):
        (OUT / d).mkdir(parents=True, exist_ok=True)
    sources.generate(ROOT, OUT)
    groups = sources.groups(ROOT, VITA, AURORA, DEPS)
    todo = [(g, s) for g, l in groups.items() for s in l]
    for g in groups:
        (OUT / "obj" / g).mkdir(exist_ok=True)
    if only:
        todo = [(g, s) for g, s in todo if only in rel(s)]
    pch = {}
    for g in ("game", "dusk", "nodebug"):
        if any(x == g for x, _ in todo):
            pch[g] = build_pch(g)
    t0, failed, done = time.time(), [], 0
    # Big files first, so that the end does not wait for one of them
    todo.sort(key=lambda x: -os.path.getsize(x[1]))
    log = open(OUT / "compile.log", "w", encoding="utf-8")
    with cf.ThreadPoolExecutor(jobs) as pool:
        futs = [pool.submit(compile_one, g, s, pch.get(g)) for g, s in todo]
        for f in cf.as_completed(futs):
            src, code, err, ran = f.result()
            done += ran
            if err:
                log.write(f"==== {rel(src)}\n{err}\n")
            if code:
                failed.append((src, err))
    log.close()
    print(f"{done} of {len(todo)} files compiled in {time.time() - t0:.0f} s, {len(failed)} failed", flush=True)
    if failed:
        counts = {}
        for src, err in failed:
            for m in re.finditer(r"(?:error|fatal error): (.*)", err):
                counts.setdefault(m.group(1)[:150], set()).add(rel(src))
        for k, v in sorted(counts.items(), key=lambda x: -len(x[1]))[:60 if verbose else 25]:
            print(f"{len(v):5} {k}   [{sorted(v)[0]}]")
        sys.exit(1)
    if link:
        import package
        package.link(sys.modules[__name__], groups)


ENV = env()
if __name__ == "__main__":
    main()
