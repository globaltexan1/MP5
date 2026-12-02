"""Name the host samples in an mp5-native log (the watchdog's "host sample" lines) with
llvm-symbolizer, and translate func_XXXXXXXX to MP5 symbol names.

    python tools/symbolize_native.py build/logs/native-run.log [--last N]
"""
import re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "native" / "runtime" / "mp5-native.exe"
SYMS = [ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00" / "symbols.txt",
        ROOT / "build" / "native" / "translation" / "functions.txt"]


def names():
    table = {}
    for line in SYMS[0].read_text(encoding="utf-8").splitlines():
        m = re.match(r"(\S+) = \.\w+:0x([0-9A-Fa-f]{8}); // type:function", line)
        if m:
            table[int(m.group(2), 16)] = m.group(1)
    if SYMS[1].exists():
        for line in SYMS[1].read_text(encoding="utf-8").splitlines():
            a, n = line.split()
            table.setdefault(int(a, 16), n)
    return table


def main():
    log = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace").splitlines()
    last = int(sys.argv[sys.argv.index("--last") + 1]) if "--last" in sys.argv else 1
    samples, cur = [], None
    for line in log:
        if "host sample:" in line:
            cur = []
            samples.append(cur)
        m = re.search(r"mp5-native\.exe\+0x([0-9A-Fa-f]+)", line)
        if m and cur is not None:
            cur.append(int(m.group(1), 16))
    table = names()
    for sample in samples[-last:]:
        query = "\n".join(f"0x{0x140000000 + off:x}" for off in sample)
        out = subprocess.run(["llvm-symbolizer", f"--obj={EXE}", "--functions=linkage", "--no-inlines"],
                             input=query, capture_output=True, text=True).stdout.strip().split("\n\n")
        print("== sample")
        for off, block in zip(sample, out):
            fn = block.split("\n")[0]
            m = re.match(r"func_([0-9A-Fa-f]{8})", fn)
            if m:
                fn += f"  [{table.get(int(m.group(1), 16), '?')}]"
            print(f"  +0x{off:X}  {fn}")


if __name__ == "__main__":
    main()
