"""Which of MP5's SDK functions already have native replacements in WiiCompiled or HMMMGC.

Reads PPC_NATIVE_OVERRIDE(_VOID)(ADDR, Name...) markers in both runtimes, names each address with
that project's own map, and matches the names against MP5's symbols.txt by SDK library prefix.

    python tools/sdk_native_coverage.py
"""
import re, sys, collections
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEPS = ROOT / "build" / "deps"
MARK = re.compile(r"PPC_NATIVE_OVERRIDE(?:_VOID)?\(\s*(?:0x)?([0-9A-Fa-f]{8})\s*,\s*(\w+)")
LIBS = ["GX", "OS", "DVD", "CARD", "AR", "ARQ", "VI", "PAD", "DSP", "AI", "SI", "EXI", "PSMTX", "PSVEC", "C_MTX", "MTX"]


def markers(src):
    out = {}
    for f in src.rglob("*.c*"):
        for addr, name in MARK.findall(f.read_text(encoding="utf-8", errors="replace")):
            out[int(addr, 16)] = name
    return out


def names_from_symbols(path):
    t = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-Fa-f]{8}); // type:function", line)
        if m:
            t[int(m.group(2), 16)] = m.group(1)
    return t


def names_from_mkwii_map(path):
    t = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        p = line.split()
        if len(p) >= 2 and re.fullmatch(r"[0-9A-Fa-f]{8}", p[0]):
            n = p[-1].replace("::", "")       # GX::SetViewport -> GXSetViewport
            t[int(p[0], 16)] = n
    return t


def canon(name):
    return re.sub(r"Native$", "", name)


def lib_of(name):
    for lib in sorted(LIBS, key=len, reverse=True):
        if name.startswith(lib) and len(name) > len(lib) and (name[len(lib)].isupper() or name[len(lib)] == "_"):
            return lib
    return None


hm_names = names_from_symbols(DEPS / "HMMMGC" / "config" / "G4AEE9" / "symbols.txt")
wc_names = names_from_mkwii_map(DEPS / "Wiicompiled" / "projects" / "mkwii" / "MAP.txt")
have = collections.defaultdict(set)
for addr, mname in markers(DEPS / "HMMMGC" / "runtime" / "src").items():
    have[hm_names.get(addr, canon(mname))].add("HMMMGC")
for addr, mname in markers(DEPS / "Wiicompiled" / "runtime" / "src").items():
    n = wc_names.get(addr)
    if not n or n.startswith("0x"):
        n = canon(mname)
    have[n].add("WiiCompiled")

mp5 = names_from_symbols(ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "symbols.txt").values()
rows = collections.defaultdict(lambda: [0, 0, 0, []])
for n in mp5:
    lib = lib_of(n)
    if not lib:
        continue
    r = rows[lib]
    r[0] += 1
    src = have.get(n, set())
    if src:
        r[1] += 1
        if "HMMMGC" in src:
            r[2] += 1
    else:
        r[3].append(n)
print(f"{'lib':6} {'MP5':>4} {'native':>6} {'HMMMGC':>6}")
for lib, (tot, nat, hm, _) in sorted(rows.items(), key=lambda kv: -kv[1][0]):
    print(f"{lib:6} {tot:4} {nat:6} {hm:6}")
if "-v" in sys.argv:
    for lib, r in rows.items():
        print(lib, "missing:", " ".join(sorted(r[3])))
