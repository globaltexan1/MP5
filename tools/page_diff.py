"""Which 4 KiB blocks of main.dol's fixed data ever differ between two runs (MP5_PAGE_HASH_LOG),
the first frame each one differs, and the symbols in those blocks.

    python -I tools/page_diff.py build/determinism/run_a/pages.bin build/determinism/run_b/pages.bin
"""

import bisect
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PAGES = 0x28C
SKIP = [(0x801C9D18, 0x60), (0x801EBD70, 0x5C00), (0x801F37B0, 0x9000), (0x801FC7B0, 0x1220),
        (0x801FDE90, 0x30), (0x801FDEC0, 0x400), (0x801FE2F0, 0x26800), (0x802279D8, 0x1400),
        (0x802545F8, 0x1200), (0x80256F48, 0xB0), (0x80288700, 0x94), (0x80288B68, 4), (0x80288BA0, 4)]


def symbols():
    out = []
    for line in open(ROOT / "lib/marioparty5/config/GP5E01_00/symbols.txt"):
        m = re.match(r"(\S+) = \.(\w+):0x([0-9A-Fa-f]+);(.*)", line)
        if m:
            size = re.search(r"size:0x([0-9A-Fa-f]+)", m.group(4))
            out.append((int(m.group(3), 16), m.group(1), int(size.group(1), 16) if size else 0))
    return sorted(out)


def main():
    a = Path(sys.argv[1]).read_bytes()
    b = Path(sys.argv[2]).read_bytes()
    frame_size = PAGES * 8
    frames = min(len(a), len(b)) // frame_size
    first = {}
    for f in range(frames):
        base = f * frame_size
        if a[base:base + frame_size] == b[base:base + frame_size]:
            continue
        for p in range(PAGES):
            o = base + p * 8
            if p not in first and a[o:o + 8] != b[o:o + 8]:
                first[p] = f + 1
    syms = symbols()
    for p in sorted(first):
        lo, hi = 0x80000000 + p * 4096, 0x80000000 + (p + 1) * 4096
        names = [f"{n}@{s:08X}+{z:X}" for s, n, z in syms if s < hi and s + max(z, 1) > lo]
        covered = all(any(s <= x < s + n for s, n in SKIP) for x in (lo, hi - 1))
        print(f"page 0x{lo:08X} first differs at frame {first[p]}{'  (skipped)' if covered else ''}: "
              f"{', '.join(names[:12])}{' ...' if len(names) > 12 else ''}")
    print("frames compared:", frames)


if __name__ == "__main__":
    main()
