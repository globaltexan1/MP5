"""Write a WiiCompiled translator project for MP5's main.dol (Phase 1 spike, docs/NATIVE_PLAN.md).

Writes <out>/project.yml and <out>/functions.txt (one "ADDRESS name" line per function in the
decomp's symbols.txt) and prints the DOL entry point.

    python tools/wiicompiled_project.py --out build/wiicompiled-spike/dol
"""
import argparse, json, re, struct, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOL = ROOT / "extracted" / "Mario-Party-5" / "sys" / "main.dol"
SYMBOLS = ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "symbols.txt"


def read_dol(path):
    data = path.read_bytes()
    offs = struct.unpack(">18I", data[0x00:0x48])
    addrs = struct.unpack(">18I", data[0x48:0x90])
    sizes = struct.unpack(">18I", data[0x90:0xD8])
    entry = struct.unpack(">I", data[0xE0:0xE4])[0]
    sections = [(a, o, s) for o, a, s in zip(offs, addrs, sizes) if s]
    def word(addr):
        for a, o, s in sections:
            if a <= addr < a + s:
                return struct.unpack(">I", data[o + addr - a:o + addr - a + 4])[0]
        raise KeyError(hex(addr))
    return entry, word


def symbol_functions(path):
    out = []
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-Fa-f]{8}); // type:function", line)
        if m:
            out.append((int(m.group(2), 16), m.group(1)))
    return sorted(out)


def small_data_bases(word, start, size):
    """Values that lis/ori (or lis/addi) pairs in __init_registers put in r2 and r13."""
    hi, regs = {}, {}
    for addr in range(start, start + size, 4):
        ins = word(addr)
        op, rd, ra, imm = ins >> 26, (ins >> 21) & 31, (ins >> 16) & 31, ins & 0xFFFF
        if op == 15 and ra == 0:                       # lis rd, imm
            hi[rd] = imm << 16
        elif op == 24 and rd == ra and ra in hi:      # ori ra, rs, imm (rs field is bits 6-10)
            pass
        if op == 24:                                   # ori: rA = rS | imm; rS=bits6-10, rA=bits11-15
            rs, ra2 = rd, ra
            if rs in hi:
                regs[ra2] = hi[rs] | imm
        elif op == 14 and ra in hi:                    # addi rd, ra, simm
            regs[rd] = (hi[ra] + (imm - 0x10000 if imm & 0x8000 else imm)) & 0xFFFFFFFF
    return regs.get(13), regs.get(2)


def main():
    global DOL
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--natives", type=Path, default=None, help="runtime sources with PPC_NATIVE_OVERRIDE markers")
    ap.add_argument("--rel", help="REL name (build/rel-input/<name>.rel) to add at --home")
    ap.add_argument("--home", type=lambda s: int(s, 0), help="fixed guest load address for --rel")
    ap.add_argument("--rel-pack", type=Path, help="dir from tools/mp5_rel_pack.py: all RELs at their homes")
    ap.add_argument("--dol", type=Path, default=DOL, help="the disc's sys/main.dol")
    ap.add_argument("--symbols", type=Path, default=SYMBOLS, help="the decomp's config/GP5E01_00/symbols.txt")
    a = ap.parse_args()
    DOL = a.dol.resolve()
    entry, word = read_dol(DOL)
    funcs = symbol_functions(a.symbols)
    rel_yaml = ""
    if a.rel:
        rel_path = ROOT / "build" / "rel-input" / f"{a.rel}.rel"
        data = rel_path.read_bytes()
        nsec, secoff = struct.unpack(">II", data[0x0C:0x14])
        text_off = next(off & ~1 for i in range(nsec)
                        for off, size in [struct.unpack(">II", data[secoff + i * 8:secoff + i * 8 + 8])]
                        if off & 1 and size)
        rel_syms = ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "rels" / a.rel / "symbols.txt"
        for line in rel_syms.read_text(encoding="utf-8").splitlines():
            m = re.match(r"(\S+) = \.text:0x([0-9A-Fa-f]{8}); // type:function", line)
            if m:
                funcs.append((a.home + text_off + int(m.group(2), 16), f"{a.rel}_{m.group(1)}"))
        funcs.sort()
        rel_yaml = f"  rel:\n    path: {json.dumps(rel_path.as_posix())}\n    load_address: 0x{a.home:08X}\n"
    elif a.rel_pack:
        pack = a.rel_pack.resolve()
        base = json.loads((pack / "homes.json").read_text(encoding="utf-8"))["pack_base"]
        for line in (pack / "functions_rel.txt").read_text(encoding="utf-8").splitlines():
            addr, name = line.split()
            funcs.append((int(addr, 16), name))
        funcs.sort()
        rel_yaml = f"  rel:\n    path: {json.dumps((pack / 'mp5_rels.rel').as_posix())}\n    load_address: 0x{base:08X}\n"
    init =next(addr for addr, name in funcs if name == "__init_registers")
    sda, sda2 = small_data_bases(word, init, 0x90)
    if not sda or not sda2:
        sys.exit("could not find r13/r2 in __init_registers")
    a.out.mkdir(parents=True, exist_ok=True)
    (a.out / "functions.txt").write_text("".join(f"{addr:08X} {name}\n" for addr, name in funcs), encoding="utf-8")
    natives = ""
    if a.natives:
        natives = f"  native_registration_root: {json.dumps(a.natives.resolve().as_posix())}\n"
    (a.out / "project.yml").write_text(f"""schema_version: 1
workspace_root: .
project:
  id: mario-party-5
  display_name: Mario Party 5
memory:
  base: 0x80000000
  size: 0x{0x03000000 if (a.rel or a.rel_pack) else 0x01800000:08X}
  sda_base: 0x{sda:08X}
  sda2_base: 0x{sda2:08X}
inputs:
  dol:
    path: {json.dumps(DOL.as_posix())}
{rel_yaml}translation:
  allow_unsupported_instructions: true
  function_map:
    path: functions.txt
runtime:
{natives}  native_abi_directories: []
output:
  root: game
  functions: functions
  runtime_config: RuntimeConfig.h
  data_initializer: data_sections_init.cpp
  base_manifest: base/base_manifest.json
""", encoding="utf-8")
    print(f"sda=0x{sda:08X} sda2=0x{sda2:08X} functions={len(funcs)}", file=sys.stderr)
    print(f"0x{entry:08X}")


if __name__ == "__main__":
    main()
