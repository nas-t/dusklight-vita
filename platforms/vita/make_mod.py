"""Builds a mod with program code for the Vita.

python make_mod.py FOLDER [OUTPUT.dusk] [-I FOLDER] [-D NAME=VALUE]

The folder has the same content as that of a mod for a PC: mod.json (or mod.json.in), src/ with C++ files, and if it has them, res/,
overlay/ and textures/. The game has to be built before with build.py: a mod fits to the version of the game it was built with. If
OUTPUT.dusk exists, only the code for the Vita is added or replaced there, so that one file serves PC and Vita."""
import json
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
arguments, sys.argv = sys.argv[1:], sys.argv[:1]
import build as b
import mods

ENTRY = "lib/vita-armv7/mod.so"


def run(*line):
    r = b.run(line)
    if r.returncode:
        sys.exit(f"{Path(str(line[0])).name}: {r.stdout[-3000:]}{r.stderr[:12000]}")
    return r


def stubs(out, functions, variables):
    """Library that stands for what the mod takes from the game. The system connects both when the mod is loaded."""
    lists = "".join(f"        {title}:\n" + "".join(f"          {x}: 0x{mods.nid(x):08X}\n" for x in sorted(l))
                    for title, l in (("functions", functions), ("variables", variables)) if l)
    (out / "stubs.yml").write_text(f"version: 2\nfirmware: 3.60\nmodules:\n  dusklight:\n    nid: 0x{mods.MODULE:08X}\n    libraries:\n      Dusklight:\n"
                                   f"        kernel: false\n        nid: 0x{mods.LIBRARY:08X}\n{lists}")
    folder = out / "stubs"
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir()
    run(b.tool("vita-libs-gen-2"), f"-yml={out / 'stubs.yml'}", f"-output={folder}")
    objects = []
    for f in sorted(folder.glob("*.S")):
        objects.append(f.with_suffix(".o"))
        run(b.tool("arm-vita-eabi-as"), "--defsym", "GEN_WEAK_EXPORTS=0", f, "-o", objects[-1])
    return objects


def link(out, objects):
    have = dict(reversed(x.split()) for x in (b.OUT / "exports.txt").read_text().splitlines())
    elf = out / "mod.elf"
    wanted, libraries = set(), ["-lstdc++", "-lgcc"]
    while True:
        taken = stubs(out, [x for x in wanted if have[x] == "f"], [x for x in wanted if have[x] == "v"]) if wanted else []
        r = b.run([b.CXX, "-Wl,-q", "-nostdlib", "-Wl,--gc-sections", "-Wl,-e,module_start", "-Wl,-u,module_stop", "-Wl,--no-enum-size-warning",
                   "-Wl,--no-demangle", *objects, *taken, "-Wl,--start-group", *libraries, "-Wl,--end-group", "-o", elf])
        missing = set(re.findall(r"undefined reference to [`']([^'\s]+)'", r.stderr))
        more = {x for x in missing if x in have} - wanted
        if more:
            wanted |= more
        elif missing and "-lc" not in libraries:
            libraries += ["-lc", "-lm"]  # Only what does not share its state with the game is left now
        elif missing:
            names = subprocess.run([b.tool("arm-vita-eabi-c++filt")], input="\n".join(sorted(missing)), capture_output=True, text=True).stdout
            sys.exit("The game on the Vita does not have this, which the mod uses:\n" + names)
        elif r.returncode:
            sys.exit(r.stderr)
        else:
            print(f"{len(wanted)} functions and variables of the game")
            return elf


def main():
    folder, output, extra = None, None, []
    while arguments:
        a = arguments.pop(0)
        if a in ("-I", "-D"):
            extra.append(a + arguments.pop(0))
        elif folder is None:
            folder = Path(a).resolve()
        else:
            output = Path(a).resolve()
    if folder is None:
        sys.exit(__doc__)
    out = b.OUT / "mods" / folder.name
    out.mkdir(parents=True, exist_ok=True)
    (b.OUT / "rsp").mkdir(exist_ok=True)

    flags = [x for x in b.flags_for("game", Path("x.cpp")) if x != "-DDUSK_BUILDING_GAME=1"] + ["-DDUSK_MOD_FEATURE_GAME=1", *extra, f"-I{folder / 'src'}"]
    response = out / "flags.rsp"
    response.write_text("\n".join('"' + x.replace("\\", "/").replace('"', '\\"') + '"' for x in flags))
    objects = []
    for source in [*sorted((folder / "src").rglob("*.cpp")), b.ROOT / "sdk/src/game_feature.cpp", HERE / "sdk/mod_start.cpp"]:
        obj = out / (source.stem + ".o")
        dep, stamp = obj.with_suffix(".d"), obj.with_suffix(".cmd")
        line = [b.CXX, f"@{response}", *([] if source.name == "mod_start.cpp" else ["-include", b.ROOT / "include/dusk_pch.hpp"]), "-c", source, "-o", obj]
        h = b.digest([*flags, *map(str, line)])
        if not b.fresh(obj, dep, stamp, h):
            run(*line, "-MMD", "-MF", dep)
            stamp.write_text(h)
        objects.append(obj)
    elf = link(out, objects)

    cmake = folder / "CMakeLists.txt"
    version = re.search(r"project\([^)]*VERSION\s+([\d.]+)", cmake.read_text(encoding="utf-8")) if cmake.exists() else None
    text = next(f for f in (folder / "mod.json", folder / "mod.json.in") if f.exists()).read_text(encoding="utf-8")
    description = json.loads(re.sub(r"@\w+@", version[1] if version else "0", text))
    module = re.sub(r"\W", "_", description["id"])[:26]
    (out / "module.yml").write_text(f"{module}:\n  attributes: 0\n  version:\n    major: 1\n    minor: 0\n  main:\n    start: module_start\n    stop: module_stop\n")
    run(b.tool("vita-elf-create"), "-e", out / "module.yml", elf, out / "mod.velf")
    run(b.tool("vita-make-fself"), "-c", out / "mod.velf", out / "mod.so")

    output = output or out.with_suffix(".dusk")
    content = {}
    if output.exists():
        with zipfile.ZipFile(output) as z:
            content = {n: z.read(n) for n in z.namelist() if not n.endswith("/")}
    else:
        content["mod.json"] = json.dumps(description, indent=2, ensure_ascii=False).encode()
        for part in ("res", "overlay", "textures"):
            content.update({f.relative_to(folder).as_posix(): f.read_bytes() for f in sorted((folder / part).rglob("*")) if f.is_file()})
        if (folder / "LICENSE").exists():
            content["LICENSE"] = (folder / "LICENSE").read_bytes()
    content[ENTRY] = (out / "mod.so").read_bytes()
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in content.items():
            z.writestr(name, data)
    print(output, output.stat().st_size)


b.ENV = b.env()
main()
