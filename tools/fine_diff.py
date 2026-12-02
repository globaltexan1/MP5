"""Like page_diff.py, for MP5_FINE_PAGES logs: each 64-byte piece of the listed pages that ever
differs, its first frame, and the symbols in it.

    python -I tools/fine_diff.py 801C9,801EB,... build/determinism/run_a/pages.bin build/determinism/run_b/pages.bin
"""
import bisect, re, sys
from pathlib import Path
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from page_diff import SKIP, symbols

pages = [int(x, 16) << 12 for x in sys.argv[1].split(",")]
a, b = Path(sys.argv[2]).read_bytes(), Path(sys.argv[3]).read_bytes()
per_frame = len(pages) * 64 * 8
first = {}
for f in range(min(len(a), len(b)) // per_frame):
    base = f * per_frame
    if a[base:base + per_frame] == b[base:base + per_frame]:
        continue
    for k in range(len(pages) * 64):
        o = base + k * 8
        if k not in first and a[o:o + 8] != b[o:o + 8]:
            first[k] = f + 1
syms = symbols()
starts = [s[0] for s in syms]
for k in sorted(first):
    lo = pages[k // 64] + (k % 64) * 64
    hi = lo + 64
    if all(any(s <= x < s + n for s, n in SKIP) for x in range(lo, hi, 4)):
        continue
    i = bisect.bisect_right(starts, lo) - 1
    names = [f"{n}@{s:08X}+{z:X}" for s, n, z in syms[max(i, 0):i + 12] if s < hi and s + max(z, 1) > lo]
    print(f"0x{lo:08X} frame {first[k]}: {', '.join(names)}")
