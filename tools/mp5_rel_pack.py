"""Pack all of MP5's RELs into one pre-linked image for the WiiCompiled translator (docs/NATIVE_PLAN.md).

WiiCompiled links one REL at a fixed address at build time. MP5 loads 127 RELs into its heap at
run time. Instead, every REL gets a fixed *home* in guest memory from 0x81810000 (64 KB aligned),
its relocations are applied here against that home, and the result is written as one synthetic
REL ("rel pack") whose sections sit at those homes. The translator takes the pack at load address
0x81800000 like any single REL. A native OSLink in the runtime later copies a REL's pristine image
to its home when the game links it (homes.json says where everything is).

    python tools/mp5_rel_pack.py --out build/rel-pack
writes  <out>/mp5_rels.rel      synthetic REL (no imports, BSS written out as zeroed data)
        <out>/homes.json        per REL: home, sections, bss, prolog/epilog/unresolved, span
        <out>/functions_rel.txt "ADDRESS name" for every REL function in the decomp symbols
"""
import argparse, json, re, struct, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REL_DIR = ROOT / "build" / "rel-input"
SYMS = ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "rels"
PACK_BASE = 0x81800000
FIRST_HOME = 0x81810000
HOME_ALIGN = 0x10000
PACK_LIMIT = 0x84000000  # keep homes below this (40 MB window covers up to 0x82800000; widen if needed)


def be32(b, o): return struct.unpack_from(">I", b, o)[0]
def put32(b, o, v): struct.pack_into(">I", b, o, v & 0xFFFFFFFF)
def align(v, a): return (v + a - 1) & ~(a - 1)


def parse_rel(data):
    nsec, sec_off = be32(data, 0x0C), be32(data, 0x10)
    h = dict(id=be32(data, 0), nsec=nsec, bss_size=be32(data, 0x20), rel_off=be32(data, 0x24),
             imp_off=be32(data, 0x28), imp_size=be32(data, 0x2C),
             prolog_sec=data[0x30], epilog_sec=data[0x31], unres_sec=data[0x32], bss_sec=data[0x33],
             prolog=be32(data, 0x34), epilog=be32(data, 0x38), unresolved=be32(data, 0x3C),
             bss_align=be32(data, 0x44) if be32(data, 0x1C) >= 2 else 0x20)
    h["sections"] = [(be32(data, sec_off + i * 8), be32(data, sec_off + i * 8 + 4)) for i in range(nsec)]
    return h


BRANCH_REACH = 0x2000000  # a bl/b reaches +-32 MB
VENEER_SIZE = 16


def veneer_code(target):
    """lis r12,target@ha; addi r12,r12,target@l; mtctr r12; bctr: a jump that keeps LR."""
    ha, lo = ((target + 0x8000) >> 16) & 0xFFFF, target & 0xFFFF
    return struct.pack(">IIII", 0x3D800000 | ha, 0x398C0000 | lo, 0x7D8903A6, 0x4E800420)


def relocate(img, home, sec_addr, data, h, rel_name, far):
    """Apply one REL's relocations into img (bytes of this REL's span, img[0] == home).

    A REL24 branch whose target is out of a branch's reach (a REL homed more than 32 MB above
    main.dol calling into it) is left for a veneer: (img, offset, instruction, target, where)
    goes to `far`, and main() points the branch at a veneer that jumps to the target."""
    for i in range(h["imp_size"] // 8):
        module = be32(data, h["imp_off"] + i * 8)
        cur = be32(data, h["imp_off"] + i * 8 + 4)
        where = 0
        while True:
            delta, typ, ssec, addend = struct.unpack_from(">HBBI", data, cur)
            cur += 8
            if typ == 203:          # R_DOLPHIN_END
                break
            if typ == 202:          # R_DOLPHIN_SECTION
                where = sec_addr[ssec]
                continue
            where += delta
            if typ in (0, 201):     # R_PPC_NONE, R_DOLPHIN_NOP
                continue
            S = addend if module == 0 else sec_addr[ssec] + addend
            o = where - home
            w = be32(img, o) if typ not in (3, 4, 5, 6) else 0
            if typ == 1:            # ADDR32
                put32(img, o, S)
            elif typ == 2:          # ADDR24
                put32(img, o, (w & 0xFC000003) | (S & 0x03FFFFFC))
            elif typ in (3, 4, 5, 6):   # ADDR16, ADDR16_LO, ADDR16_HI, ADDR16_HA
                v = {3: S, 4: S, 5: S >> 16, 6: (S + 0x8000) >> 16}[typ]
                struct.pack_into(">H", img, o, v & 0xFFFF)
            elif typ in (7, 8, 9):  # ADDR14 (+ branch hints)
                put32(img, o, (w & 0xFFFF0003) | (S & 0xFFFC))
            elif typ == 10:         # REL24
                if not -BRANCH_REACH <= S - where < BRANCH_REACH:
                    far.append((img, o, w, S, where))
                    continue
                put32(img, o, (w & 0xFC000003) | ((S - where) & 0x03FFFFFC))
            elif typ in (11, 12, 13):   # REL14 (+ branch hints)
                put32(img, o, (w & 0xFFFF0003) | ((S - where) & 0xFFFC))
            else:
                sys.exit(f"{rel_name}: unsupported relocation type {typ}")


def rel_functions(name, text_sections, sec_addr):
    path = SYMS / name / "symbols.txt"
    out = []
    if not path.exists():
        return out
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"(\S+) = \.text:0x([0-9A-Fa-f]{8}); // type:function", line)
        if m:
            out.append((sec_addr[text_sections[0]] + int(m.group(2), 16), f"{name}_{m.group(1)}"))
    return out


def main():
    global REL_DIR, SYMS
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, required=True)
    # The release's build kit (tools/build_kit/build_game.py) gives its own places.
    ap.add_argument("--rel-dir", type=Path, default=REL_DIR, help="the disc's files/dll (the .rel files)")
    ap.add_argument("--symbols", type=Path, default=SYMS.parent, help="the decomp's config/GP5E01_00")
    a = ap.parse_args()
    REL_DIR, SYMS = a.rel_dir, a.symbols / "rels"
    rels = sorted(REL_DIR.glob("*.rel"), key=lambda p: p.stem.lower())
    if not rels:
        sys.exit(f"no RELs in {REL_DIR}")

    home = FIRST_HOME
    pack_sections = [(0, 0)]                      # synthetic section 0: null
    homes, funcs, chunks, far = [], [], [], []
    for path in rels:
        data = path.read_bytes()
        h = parse_rel(data)
        bss_addr = home + align(len(data) + 0x20, h["bss_align"] or 0x20)
        span = bss_addr + h["bss_size"] - home
        sec_addr, sections, text = {}, [], []
        bss_cursor = bss_addr
        for i, (off, size) in enumerate(h["sections"]):
            if off & ~1:
                sec_addr[i] = home + (off & ~1)
            elif size:                            # BSS section
                sec_addr[i] = bss_cursor
                bss_cursor += size
            else:
                sec_addr[i] = 0
            if size:
                sections.append(dict(index=i, addr=sec_addr[i], size=size, exec=bool(off & 1), bss=not off & ~1))
                if off & 1:
                    text.append(i)
        img = bytearray(span)
        img[:len(data)] = data
        relocate(img, home, sec_addr, data, h, path.stem, far)
        chunks.append((home, img))
        for s in sections:
            pack_sections.append((s["addr"] - PACK_BASE, s["size"], s["exec"]))
        funcs += rel_functions(path.stem, text, sec_addr)
        def entry(sec, off): return sec_addr.get(sec, 0) + off if sec else 0
        homes.append(dict(name=path.stem, file_size=len(data), home=home, span=span, bss=bss_addr,
                          bss_size=h["bss_size"], sections=sections,
                          prolog=entry(h["prolog_sec"], h["prolog"]), epilog=entry(h["epilog_sec"], h["epilog"]),
                          unresolved=entry(h["unres_sec"], h["unresolved"])))
        home = align(home + span, HOME_ALIGN)
        if home > PACK_LIMIT:
            sys.exit("homes exceed the pack limit")

    # Veneers for the branches out of reach, in one code section after the last home: within
    # reach of every REL above 0x82000000, and each jumps to its target by absolute address.
    veneer_base = home
    veneers = {}
    for img, o, w, target, where in far:
        if target not in veneers:
            veneers[target] = veneer_base + VENEER_SIZE * len(veneers)
        delta = veneers[target] - where
        if not -BRANCH_REACH <= delta < BRANCH_REACH:
            sys.exit(f"veneer for 0x{target:08X} out of reach of 0x{where:08X}")
        put32(img, o, (w & 0xFC000003) | (delta & 0x03FFFFFC))
    veneer_bytes = b"".join(veneer_code(t) for t, _ in sorted(veneers.items(), key=lambda kv: kv[1]))
    if veneers:
        chunks.append((veneer_base, bytearray(veneer_bytes)))
        pack_sections.append((veneer_base - PACK_BASE, len(veneer_bytes), True))
        home = align(veneer_base + len(veneer_bytes), HOME_ALIGN)

    end = home
    header_size = 0x100 + 8 * len(pack_sections)
    if header_size > FIRST_HOME - PACK_BASE:
        sys.exit("section table does not fit before the first home")
    pack = bytearray(end - PACK_BASE)
    for h_addr, img in chunks:
        pack[h_addr - PACK_BASE:h_addr - PACK_BASE + len(img)] = img
    put32(pack, 0x00, 0x50)                       # module id (unused by the translator)
    put32(pack, 0x0C, len(pack_sections))
    put32(pack, 0x10, 0x100)
    put32(pack, 0x1C, 3)                          # version
    put32(pack, 0x20, 0)                          # bss size: BSS is written out as data
    put32(pack, 0x28, 0x4C)                       # import table: empty
    put32(pack, 0x2C, 0)
    put32(pack, 0x44, 0x20)
    for i, s in enumerate(pack_sections):
        off, size = s[0], s[1]
        exec_flag = 1 if len(s) > 2 and s[2] else 0
        put32(pack, 0x100 + i * 8, off | exec_flag if size else 0)
        put32(pack, 0x104 + i * 8, size)

    a.out.mkdir(parents=True, exist_ok=True)
    (a.out / "mp5_rels.rel").write_bytes(pack)
    (a.out / "homes.json").write_text(json.dumps(dict(pack_base=PACK_BASE, end=end, rels=homes), indent=1), encoding="utf-8")
    (a.out / "functions_rel.txt").write_text("".join(f"{x:08X} {n}\n" for x, n in sorted(funcs)), encoding="utf-8")
    # The runtime's table (native/src/os/rel_link.cpp includes it): each REL is recognised by an
    # FNV-1a hash of its unlinked header (0x0C-0x4C) and section table, which OSLink sees as is.
    def fnv(b):
        h = 0xCBF29CE484222325
        for x in b:
            h = ((h ^ x) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
        return h
    lines = ["// Written by tools/mp5_rel_pack.py from the player's disc. Do not edit.",
             f"// {len(homes)} RELs; homes 0x{FIRST_HOME:08X}-0x{end:08X}.",
             "#define MP5_REL_HOMES_END 0x%08Xu" % end]
    for path, r in zip(rels, homes):
        data = path.read_bytes()
        h = parse_rel(data)
        sec_off = be32(data, 0x10)
        key = fnv(data[0x0C:0x4C] + data[sec_off:sec_off + 8 * h["nsec"]])
        secs = ", ".join(f"0x{s['addr']:08X}u" if s["size"] else "0u"
                         for s in [next((x for x in r["sections"] if x["index"] == i), {"size": 0})
                                   for i in range(h["nsec"])])
        lines.append(f'MP5_REL("{r["name"]}", 0x{key:016X}ull, 0x{r["home"]:08X}u, 0x{r["span"]:08X}u, '
                     f'0x{r["bss"]:08X}u, {h["nsec"]}, {{{secs}}})')
    (a.out / "rel_homes.inc").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"{len(homes)} RELs, homes 0x{FIRST_HOME:08X}-0x{end:08X} ({(end - PACK_BASE) / 2**20:.1f} MB), "
          f"{len(pack_sections) - 1} sections, {len(funcs)} named functions, "
          f"{len(veneers)} veneers for {len(far)} far branches")


if __name__ == "__main__":
    main()
