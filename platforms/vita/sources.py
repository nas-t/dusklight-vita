"""Which files belong to the Vita build. The game lists come from files.cmake."""
import re
from pathlib import Path

# Parts of src/dusk that the Vita build replaces (platforms/vita/src) or leaves out:
# the RmlUi and Dear ImGui interfaces, native mods, network, launcher
SKIP = re.compile(r"src/dusk/(ui/|imgui/|mods/|livesplit|discord|iso_validate|data\.cpp|logging\.cpp|mouse\.cpp|commands"
                  r"|OSThread|OSMutex|main\.cpp|presentation|texture_replacements|hq_minimap|gamepad_color)")
# Of the mods: queues for items and the message flow, which the game itself uses, the loader, and the services it has on the Vita
KEEP = tuple(f"src/dusk/mods/{n}.cpp" for n in (
    "item_actor", "item_checks", "item_gives", "log_buffer", "loader/bundle_disk", "loader/bundle_zip", "loader/context", "loader/depgraph",
    "loader/loader", "loader/manifest", "loader/natives", "loader/packages", "svc/actor", "svc/camera", "svc/config", "svc/flow", "svc/game",
    "svc/hook", "svc/host", "svc/id_allocator", "svc/interp", "svc/item", "svc/log", "svc/overlay", "svc/registry", "svc/resource", "svc/save",
    "svc/stage", "svc/texture"))


def lists(root):
    text = re.sub(r"#.*", "", (root / "files.cmake").read_text())
    out = {}
    for m in re.finditer(r"(set|add_library)\((\w+)( STATIC)?([^)]*)\)", text):
        out[m.group(2)] = [x for x in m.group(4).split() if re.search(r"\.(c|cpp)$", x)]
    return out


def groups(root, vita, aurora, deps):
    l = lists(root)
    js = [f for k, v in l.items() if k.startswith("JSystem_") for f in v]
    dusk = [f for f in l["DUSK_FILES"] if f.startswith("src/dusk/") and (not SKIP.search(f) or f in KEEP)]
    nodebug = l["SSYSTEM_FILES"] + [f"src/dusk/audio/{n}.cpp" for n in
                                    ("DuskAudioSystem", "JASCriticalSection", "DuskDsp", "Adpcm", "DspStub")]
    game = [f for f in l["DOLZEL_FILES"] if f != "src/m_Do/m_Do_main.cpp"] + l["Z2AUDIOLIB_FILES"] + l["REL_FILES"] + l["DOLPHIN_FILES"] + \
        [f for f in l["DUSK_FILES"] if not f.startswith("src/dusk/")]
    al = aurora / "lib"
    au = sorted((al / "dolphin/gx").glob("*.cpp")) + sorted((al / "dolphin/gd").glob("*.cpp")) + \
        sorted((al / "dolphin/mtx").glob("*.c")) + sorted((al / "dolphin/thp").glob("*.cpp"))
    au += [al / "gx" / n for n in ("attr_fmt.cpp", "dl.cpp", "regs.cpp")]
    au += [al / "gx" / n for n in ("shader_info.cpp", "texture.cpp")]
    au += [al / "gfx" / n for n in ("texture_convert.cpp", "png_io.cpp", "dds_io.cpp")] + [al / "dolphin/AR.cpp",
           al / "dolphin/card.cpp", al / "time.cpp", al / "io.cpp"] + sorted((al / "card").glob("*.cpp"))
    au += [al / "dolphin/os" / n for n in ("OSAddress.cpp", "OSAlloc.cpp", "OSArena.cpp", "OSBootInfo.cpp", "OSCache.cpp",
                                           "OSInit.cpp", "OSMemory.cpp", "OSTime.cpp")]
    dep = [root / "extern/borealis/src/update/version.cpp", deps / "fmt/src/format.cc", deps / "miniz/miniz.c", deps / "xxhash/xxhash.c"]
    for d in ("base/internal", "base", "container/internal", "hash/internal", "numeric", "strings", "strings/internal"):
        dep += [f for f in sorted((deps / "abseil/absl" / d).glob("*.cc"))
                if not re.search(r"(test|benchmark|testing|mock|gentables|sampler|hash_generator|print_hash|poison"
                                 r"|cord|str_format|tracing_strong)", f.name)]
    return {
        "game": [root / f for f in game],
        "dusk": [root / f for f in dusk],
        "nodebug": [root / f for f in nodebug],
        "jsystem": [root / f for f in js] + sorted((root / "libs/freeverb").glob("*.cpp")),
        "aurora": au,
        "vita": sorted((vita / "src").glob("*.cpp")) + sorted((vita / "src").glob("*.c")),
        "dep": dep,
    }


def generate(root, out):
    d = out / "gen/borealis"
    d.mkdir(parents=True, exist_ok=True)
    text = (root / "extern/borealis/cmake/version.h.in").read_text()
    values = {"BOREALIS_APP_VERSION_CODE": "1", "BOREALIS_APP_DESCRIBE": "vita", "BOREALIS_APP_VERSION": "0.0.0.1",
              "BOREALIS_APP_SHORT_VERSION": "0.0.0", "BOREALIS_PLATFORM_NAME": "PS Vita"}
    text = re.sub(r"@(\w+)@", lambda m: values.get(m.group(1), "vita"), text)
    if not (d / "version.h").exists() or (d / "version.h").read_text() != text:
        (d / "version.h").write_text(text)
