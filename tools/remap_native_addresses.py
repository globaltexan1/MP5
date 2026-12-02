"""Rewrite the guest addresses in native/src's PPC_NATIVE_OVERRIDE markers from Harvest Moon's
(G4AEE9, where the runtime came from) to Mario Party 5's (GP5E01), matching by SDK function name.

    python tools/remap_native_addresses.py [--apply]

Without --apply it only reports. A marker whose name MP5 lacks is commented out and listed.
Markers already at an MP5 address of the same name are left alone, so it can run more than once.
"""
import re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HM = ROOT / "build" / "deps" / "HMMMGC" / "config" / "G4AEE9" / "symbols.txt"
MP5 = ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "symbols.txt"
SRC = ROOT / "native" / "src"
MARK = re.compile(r"^(\s*)(PPC_NATIVE_OVERRIDE(?:_VOID)?)\(\s*([0-9A-Fa-f]{8})(\s*,\s*)(\w+)", re.M)


def table(path):
    by_addr, by_name = {}, {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-Fa-f]{8}); // type:function", line)
        if m:
            a = int(m.group(2), 16)
            by_addr[a] = m.group(1)
            by_name.setdefault(m.group(1), a)
    return by_addr, by_name


hm_addr, _ = table(HM)
mp5_addr, mp5_name = table(MP5)
apply = "--apply" in sys.argv
moved = kept = 0
missing = []
for f in sorted(SRC.rglob("*.c*")):
    text = f.read_text(encoding="utf-8")

    def repl(m):
        global moved, kept
        addr = int(m.group(3), 16)
        native = m.group(5)
        if mp5_addr.get(addr) and mp5_addr[addr] == hm_addr.get(addr):
            kept += 1
            return m.group(0)
        name = hm_addr.get(addr)
        if not name or name.startswith("fn_"):        # unnamed in Harvest Moon's map: use the native's name
            name = re.sub(r"Native$", "", native)
        if name in mp5_name:
            moved += 1
            return f"{m.group(1)}{m.group(2)}({mp5_name[name]:08X}{m.group(4)}{native}"
        missing.append((f.relative_to(SRC).as_posix(), f"{addr:08X}", name))
        return f"{m.group(1)}// MP5 has no {name}: {m.group(0).strip()}"

    new = MARK.sub(repl, text)
    if apply and new != text:
        f.write_text(new, encoding="utf-8")
print(f"moved {moved}, already MP5 {kept}, missing in MP5 {len(missing)}{'' if apply else ' (dry run)'}")
for row in missing:
    print("  missing:", *row)
