"""Links the objects and packs eboot.bin and the VPK."""
import re
import subprocess
import sys
from pathlib import Path

import mods

TITLE_ID = "DUSKLIGHT"
MODS = ("modern-movement",)  # Folders in the dependencies with the mods that come with the game
LIBS = """vitaGL mathneon SceCommonDialog_stub SceGxm_stub SceDisplay_stub
 SceAppMgr_stub SceCtrl_stub SceTouch_stub SceMotion_stub ScePower_stub SceKernelDmacMgr_stub SceSysmodule_stub SceAudio_stub SceRtc_stub
 SceAppUtil_stub SceLibKernel_stub SceIofilemgr_stub SceKernelThreadMgr_stub SceProcessmgr_stub SceKernelModulemgr_stub png16 z stdc++ m c gcov""".split()
VITAGL_FLAGS = ["NO_SPLASHSCREEN=1", "HAVE_UNFLIPPED_FBOS=1", "STORE_DEPTH_STENCIL=1", "LOG_ERRORS=1", "SINGLE_THREADED_GC=1", "HAVE_TIMING=1",
                "HAVE_ACCURATE_MSAA=1",  # Only the picture itself has several samples for each pixel
                "NO_RUNTIME_COMPILER=1"]  # The game has all its shaders as GXPs, and vita-shaderc for the rest


def vitagl(b):
    """vitaGL2, built with the flags of this port."""
    sys.path.insert(0, str(b.VITAGL / "tools"))
    import os
    os.environ["VITASDK"] = str(b.SDK)
    import importlib.util
    spec = importlib.util.spec_from_file_location("vgl_build", b.VITAGL / "tools/build.py")
    vgl = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(vgl)
    out = b.OUT / "vitagl"
    lib = out / "libvitaGL.a"
    newest = max(f.stat().st_mtime for f in (b.VITAGL / "source").rglob("*") if f.is_file())
    flags = out / "flags.txt"
    if lib.exists() and lib.stat().st_mtime > newest and flags.exists() and flags.read_text() == " ".join(VITAGL_FLAGS):
        return out
    if vgl.build(VITAGL_FLAGS, out=out)[1]:
        sys.exit("vitaGL2 failed")
    flags.write_text(" ".join(VITAGL_FLAGS))
    return out


def link(b, groups, pad=0):
    if not b.shaderc_library().exists():
        sys.exit(f"{b.shaderc_library()} is missing: run vita/build.py of vita-shaderc")
    vgl = vitagl(b)
    objs = []
    for g, files in groups.items():
        objs += [b.OUT / "obj" / g / (re.sub(r"[/\\:]", "_", b.rel(s)) + ".o") for s in files]
    rsp = b.OUT / "link.rsp"
    rsp.write_text("\n".join('"' + str(o).replace("\\", "/") + '"' for o in objs))
    functions, variables = mods.exports(b)
    tables = b.OUT / "mods.S"
    count = b.OUT / "gates.txt"
    tables.write_text(mods.gates(int(count.read_text()) if count.exists() else 64) + mods.export_table(functions, variables))
    elf = b.OUT / "dusklight.elf"
    padding = b.OUT / "pad.S"
    padding.write_text(f'.section .text.vita_pad,"ax"\n.global vita_pad\nvita_pad: .space {pad + 4}\n')
    # What a frame needs lies together, so that it needs fewer pages and cache lines. See tools/order.py
    order = b.OUT / "order.t"
    hot = (b.VITA / "hot.txt").read_text().splitlines() if (b.VITA / "hot.txt").exists() else []
    order.write_text(".text : {\n" + "\n".join(f"*(.text.hot.{x.split()[0]} .text.{x.split()[0]})" for x in hot) + "\n}\n")
    r = b.run([b.CXX, "-Wl,-q", padding, tables, *(["-Wl,--section-ordering-file," + str(order)] if hot else []), "-Wl,--undefined=vita_pad", "-Wl,--undefined=dusk_export_nids", *("-Wl,-u," + x for x in mods.KEEP), "-Wl,--gc-sections", "-Wl,--no-enum-size-warning", "-Wl,-z,nocopyreloc", "-Wl,-Map," + str(b.OUT / "dusklight.map"),
               "@" + str(rsp), "-L" + str(vgl), "-Wl,--whole-archive", "-lpthread", "-Wl,--no-whole-archive",
               b.shaderc_library(), "-Wl,--start-group", *("-l" + x for x in LIBS), "-Wl,--end-group", "-o", elf])
    (b.OUT / "link.log").write_text(r.stderr, encoding="utf-8")
    if r.returncode:
        undefined = {}
        for m in re.finditer(r"in function `([^']*)':.*?|undefined reference to `(.*)'", r.stderr):
            if m.group(2):
                undefined[m.group(2)] = undefined.get(m.group(2), 0) + 1
        for k, v in sorted(undefined.items()):
            print(f"{v:4} {k}")
        print(len(undefined), "undefined symbols")
        rest = [x for x in r.stderr.splitlines() if "undefined reference" not in x and "in function" not in x]
        print("\n".join(rest[:30]))
        sys.exit(1)
    symbols = mods.finish(b, elf, functions, variables)
    if not symbols:
        return link(b, groups, pad)
    # vita-elf-create crashes when what it appends to the code segment crosses a multiple of 64 KB
    if not pack(b, elf, (functions, variables, symbols)):
        if pad:
            sys.exit("vita-elf-create failed")
        link(b, groups, 16384)


def pack(b, elf, exported):
    def run(*line):
        r = b.run(line)
        if r.returncode:
            sys.exit(f"{Path(str(line[0])).name}: {r.stdout}{r.stderr}")
        return r.stdout
    velf, eboot, sfo, vpk = (b.OUT / n for n in ("dusklight.velf", "eboot.bin", "param.sfo", "dusklight.vpk"))
    stripped = b.OUT / "dusklight.stripped.elf"
    run(b.tool("arm-vita-eabi-strip"), "-g", elf, "-o", stripped)
    (b.OUT / "exports.yml").write_text(mods.DESCRIPTION)
    r = b.run([b.tool("vita-elf-create"), "-e", b.OUT / "exports.yml", stripped, velf])
    if r.returncode:
        print("vita-elf-create:", r.returncode, r.stdout, r.stderr)
        return False
    mods.enter_exports(velf, *exported)
    # -at: 0x12800000 not needed; ATTRIBUTE2 12 asks for the extended memory budget
    run(b.tool("vita-make-fself"), "-c", velf, eboot)
    run(b.tool("vita-mksfoex"), "-s", f"TITLE_ID={TITLE_ID}", "-d", "ATTRIBUTE2=12", "-s", "APP_VER=01.00", "Dusklight", sfo)
    files = [(f, "sce_sys/" + str(f.relative_to(b.VITA / "sce_sys")).replace("\\", "/")) for f in sorted((b.VITA / "sce_sys").rglob("*")) if f.is_file()]
    files.append((b.OUT / "symbols.bin", "symbols.bin"))  # Names of functions for mods
    ours = b.VITA / "vsc.bin"  # Shaders of vita-shaderc from the PC
    if ours.exists():
        files.append((ours, "vsc.bin"))
    for name in MODS:
        mod = b.OUT / "app_mods" / f"{name}.dusk"
        mod.parent.mkdir(exist_ok=True)
        mod.unlink(missing_ok=True)
        run(sys.executable, b.VITA / "make_mod.py", b.DEPS / name, mod)
        files.append((mod, f"mods/{name}.dusk"))
    run(b.tool("vita-pack-vpk"), "-s", sfo, "-b", eboot, *(x for f, to in files for x in ("-a", f"{f}={to}")), vpk)
    print(vpk, vpk.stat().st_size)
    return True
