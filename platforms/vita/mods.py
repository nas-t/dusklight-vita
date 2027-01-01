"""What lets mods with program code work: hook points, the functions and data of the game they can use, and the names of all functions.

The code of a program cannot be changed on the Vita. So a function that mods can hook is marked with MOD_HOOK (include/helpers/mod_hook.h),
which leaves room at its start, and after linking a branch is put there to a gate of its own. A gate reads its slot: as long as that is
empty, it goes on in the function. Only functions that known mods need are marked."""
import bisect
import hashlib
import re
import struct
from pathlib import Path

GATE, BACK = 24, 16   # Bytes of a gate, and where in it the way back into the function is
LIBRARY, MODULE = 0x0D05C001, 0x0D05C002
LIBC = re.compile(r"/lib[cm]\.a\(")
# What the compiler has built into other functions everywhere, but known mods need on its own
KEEP = """_ZN20daAlinkHIO_wlMove_c01mE _ZN23daAlinkHIO_frontRoll_c01mE _ZN23daAlinkHIO_wlMoveNoP_c01mE _ZN9daAlink_c16procMoveTurnInitEi
 _ZN9daAlink_c17checkWolfSlowDashEv _ZN9daAlink_c21getDirectionFromAngleEs _ZN9daAlink_c25getStickAngleDistanceRateEv
 _ZNK9daAlink_c10checkSlopeEv _ZNK9daAlink_c14checkGrabAnimeEv""".split()
NOPS = bytes.fromhex("00bf00bf")
DESCRIPTION = f"""dusklight:
  attributes: 0
  version:
    major: 1
    minor: 0
  process_image: true
  main:
    start: _start
  nid: 0x{MODULE:08X}
  libraries:
    Dusklight:
      nid: 0x{LIBRARY:08X}
      syscall: false
      functions:
        - _start
      variables:
        - dusk_build_id
"""  # The rest of the library: see enter_exports()
# Objects whose global functions and data mods can use, in addition to what the game has of the C library
GROUPS = ("game", "jsystem", "nodebug", "dusk", "aurora", "vita")


def nid(name):
    return int.from_bytes(hashlib.sha1(name.encode()).digest()[:4], "little")


def exports(b):
    """What mods can use, as the program linked last had it. finish() sees if that is still right."""
    last = b.OUT / "exports.txt"
    listed = [x.split() for x in last.read_text().splitlines()] if last.exists() else []
    return [x for kind, x in listed if kind == "f"], [x for kind, x in listed if kind == "v"]


def export_table(functions, variables):
    """The tables of a module for the system, as part of the program. pack() of package.py enters them."""
    listed = functions + variables
    return "\n".join(['.section .rodata.dusk_exports,"a"', ".align 2", ".global dusk_export_nids", ".type dusk_export_nids, %object", "dusk_export_nids:",
                      *(f".word 0x{nid(x):08X}" for x in listed), ".global dusk_export_entries", ".type dusk_export_entries, %object", "dusk_export_entries:",
                      *(f".weak {x}\n.word {x}" for x in listed), ""])


def gates(count):
    return f""".syntax unified
.thumb
.section .text.dusk_gates,"ax"
.align 2
.global dusk_gates
.type dusk_gates, %object
dusk_gates:
.set slot, 0
.rept {count}
    ldr.w ip, 1f
    ldr.w ip, [ip]
    cmp.w ip, #0
    it ne
    bxne ip
    b.w .
    .align 2
1:  .word dusk_slots + slot
    .set slot, slot + 4
.endr
.section .rodata.dusk_mods,"a"
.align 2
.global dusk_gate_count
.type dusk_gate_count, %object
dusk_gate_count: .word {count}
.global dusk_build_id
.type dusk_build_id, %object
dusk_build_id: .space 16
.section .bss.dusk_slots,"aw",%nobits
.align 2
.global dusk_slots
.type dusk_slots, %object
dusk_slots: .space {4 * count}
"""


def branch(at, to):
    """b.w"""
    d = to - (at + 4)
    assert -(1 << 24) <= d < (1 << 24)
    s, i1, i2 = (d >> 24) & 1, (d >> 23) & 1, (d >> 22) & 1
    return struct.pack("<HH", 0xF000 | s << 10 | (d >> 12) & 0x3ff, 0x9000 | ((i1 ^ s ^ 1) << 13) | ((i2 ^ s ^ 1) << 11) | (d >> 1) & 0x7ff)


def sections_of(text):
    """Start, end and object file of each section in the map of the linker."""
    for m in re.finditer(r"^ \.\S+\s+0x([0-9a-f]+)\s+0x([0-9a-f]+) (\S.*)$", text, re.M):
        start, size = int(m[1], 16), int(m[2], 16)
        if start and size:
            yield start, start + size, m[3]


def name_hash(name):
    h = 0xcbf29ce484222325
    for c in name.encode():
        h = (h ^ c) * 0x100000001b3 & 0xffffffffffffffff
    return h


def finish(b, elf, functions, variables):
    """Connects functions and gates in the linked program. Returns where the symbols are, or None if it has to be linked again."""
    data = bytearray(elf.read_bytes())
    table, n = struct.unpack_from("<I", data, 28)[0], struct.unpack_from("<H", data, 44)[0]
    segments = [s for s in (struct.unpack_from("<8I", data, table + 32 * i) for i in range(n)) if s[0] == 1]

    def offset(address):
        return next((s[1] + address - s[2] for s in segments if s[2] <= address < s[2] + s[4]), None)

    # Symbols: kind, name, address, global or not
    headers = [struct.unpack_from("<10I", data, struct.unpack_from("<I", data, 32)[0] + 40 * i) for i in range(struct.unpack_from("<H", data, 48)[0])]
    table = next(h for h in headers if h[1] == 2)
    strings = headers[table[6]][4]
    raw = []
    for at in range(table[4], table[4] + table[5], 16):
        name, value, _, info, _, section = struct.unpack_from("<IIIBBH", data, at)
        if info & 15 in (1, 2) and 0 < section < 0xff00:
            raw.append((value, "code" if info & 15 == 2 else "data", data[strings + name:data.index(0, strings + name)].decode(), info >> 4))
    people = b.run([b.tool("arm-vita-eabi-c++filt")], input="\n".join(r[2] for r in raw)).stdout.splitlines()
    where = sorted(sections_of((b.OUT / "dusklight.map").read_text(errors="replace")))
    starts = [w[0] for w in where]

    def source(address):
        i = bisect.bisect_right(starts, address) - 1
        return where[i][2].replace("\\", "/") if i >= 0 and address < where[i][1] else ""

    symbols = [(*r, nice, source(r[0] & ~1)) for r, nice in zip(raw, people)]
    address = {s[2]: s[0] for s in symbols}
    ours = [s for s in symbols if any(f"/obj/{g}/" in s[5] for g in GROUPS)]

    # Global functions and data of the game, and what there is of the C library
    there, numbers = {}, {}
    for _, kind, name, binding, _, origin in symbols:
        if re.fullmatch(r"\w+", name) and not name.startswith("dusk_") and name != "main" and (
                LIBC.search(origin) and binding or any(f"/obj/{g}/" in origin for g in GROUPS) and (binding == 1 or kind == "data" and binding)):
            if numbers.setdefault(nid(name), name) == name:
                there[name] = "f" if kind == "code" else "v"
    if {x: "f" for x in functions} | {x: "v" for x in variables} != there:
        (b.OUT / "exports.txt").write_text("".join(f"{kind} {x}\n" for x, kind in sorted(there.items())))
        return None

    # Hook points
    targets = sorted({s[0] & ~1 for s in ours if s[1] == "code" and (o := offset(s[0] & ~1)) is not None and data[o:o + 4] == NOPS})
    gates_at = address["dusk_gates"]
    if len(targets) > struct.unpack_from("<I", data, offset(address["dusk_gate_count"]))[0]:
        (b.OUT / "gates.txt").write_text(str(len(targets) + 64))
        return None
    for i, a in enumerate(targets):
        gate, back = gates_at + i * GATE, gates_at + i * GATE + BACK
        data[offset(a):offset(a) + 4] = branch(a, gate)
        data[offset(back):offset(back) + 4] = branch(back, a + 4)
    build_id = hashlib.sha1(data).digest()[:16]
    at = offset(address["dusk_build_id"])
    data[at:at + 16] = build_id
    elf.write_bytes(data)

    # Names of functions, also of those that are not global: hash, address, flags. Read by src/mods.cpp
    found = {}
    for a, kind, name, _, nice, _ in ours:
        code = kind == "code"
        for text in {name, re.sub(r"\(.*", "", nice) if code and "(anonymous" not in nice else name}:
            found.setdefault(text, {})[a] = 1 if code else 2  # HOOK_SYMBOL_CODE, HOOK_SYMBOL_DATA
    written = segments[1][2]  # Moves apart from the code when the program is loaded
    rows = sorted((name_hash(k), min(v), v[min(v)] | (1 << 31 if len(v) > 1 else 0) | (1 << 30 if min(v) >= written else 0)) for k, v in found.items())
    out = b.OUT / "symbols.bin"
    out.write_bytes(build_id + struct.pack("<4I", len(rows), gates_at, address["dusk_slots"], 0) + b"".join(struct.pack("<QII", *r) for r in rows))
    print(f"{len(targets)} hook points, {len(functions)} functions and {len(variables)} variables for mods, {len(rows)} names")
    return address


def enter_exports(velf, functions, variables, link_address):
    """vita-elf-create wrote a library with one function and one variable. This puts the tables of the program in their place."""
    data = bytearray(velf.read_bytes())
    entry, table = struct.unpack_from("<II", data, 24)
    segments = [struct.unpack_from("<8I", data, table + 32 * i) for i in range(struct.unpack_from("<H", data, 44)[0])]
    base, start = segments[0][1], segments[0][2]
    at, end = struct.unpack_from("<II", data, base + (entry & 0x3fffffff) + 36)
    while struct.unpack_from("<I", data, base + at + 16)[0] != LIBRARY:
        at += data[base + at]
        assert at < end
    struct.pack_into("<HH", data, base + at + 6, len(functions), len(variables))
    wanted = {at + 24: link_address["dusk_export_nids"], at + 28: link_address["dusk_export_entries"]}
    for field, address in wanted.items():
        struct.pack_into("<I", data, base + field, address)
    p = next(x[1] for x in segments if x[0] == 0x60000000)
    while wanted:  # Those of the module come first
        kind, addend, offset = struct.unpack_from("<III", data, p)
        assert kind & 15 == 0, "another form of relocations"
        if offset in wanted and kind >> 16 & 15 == 0:
            struct.pack_into("<I", data, p + 4, wanted.pop(offset) - start)
        p += 12
    velf.write_bytes(data)
