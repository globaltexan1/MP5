"""Name the hot spots in a profile written by MP5_PROFILE (native/src/profiler_windows.cpp).

    python -I tools/profile_report.py <profile.txt> [--top 40]
Per thread (busiest first): the share of samples per function, with MP5 names for translated code.
"""
import collections, re, subprocess, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import symbolize_native  # noqa: E402

EXE = symbolize_native.EXE
IMAGE_BASE = 0x140000000


def pe_exports(path):
    """(rva, name) of a system DLL's exports, sorted, to name samples inside it."""
    import struct
    data = Path(path).read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt = pe + 24
    export_rva = struct.unpack_from("<I", data, opt + 112)[0]
    sec_table = opt + struct.unpack_from("<H", data, pe + 20)[0]
    secs = [struct.unpack_from("<IIII", data, sec_table + i * 40 + 8) for i in range(nsec)]
    def off(rva):
        for vsize, vaddr, rsize, raddr in secs:
            if vaddr <= rva < vaddr + max(vsize, rsize):
                return rva - vaddr + raddr
        return None
    e = off(export_rva)
    n_names, funcs, names, ords = struct.unpack_from("<IIII", data, e + 24)
    out = []
    for i in range(n_names):
        name_rva = struct.unpack_from("<I", data, off(names) + 4 * i)[0]
        ordinal = struct.unpack_from("<H", data, off(ords) + 2 * i)[0]
        rva = struct.unpack_from("<I", data, off(funcs) + 4 * ordinal)[0]
        o = off(name_rva)
        out.append((rva, data[o:data.index(bytes(1), o)].decode()))
    return sorted(out)


SYSTEM_EXPORTS = {}


def system_label(mod, off):
    import bisect
    if mod not in SYSTEM_EXPORTS:
        try:
            SYSTEM_EXPORTS[mod] = pe_exports(Path("C:/Windows/System32") / mod)
        except Exception:
            SYSTEM_EXPORTS[mod] = []
    table = SYSTEM_EXPORTS[mod]
    i = bisect.bisect_right([r for r, _ in table], off) - 1
    return f"[{mod}] {table[i][1]}" if i >= 0 else f"[{mod}]"


def main():
    path = Path(sys.argv[1])
    top = int(sys.argv[sys.argv.index("--top") + 1]) if "--top" in sys.argv else 40
    threads, cur = [], None
    for line in path.read_text().splitlines():
        parts = line.split()
        if parts[0] == "thread":
            cur = {"id": parts[1], "total": int(parts[2]), "cpu": float(parts[3]) if len(parts) > 3 else -1, "hits": []}
            threads.append(cur)
        elif parts[0] != "rounds" and cur is not None:
            cur["hits"].append((parts[0], int(parts[1], 16), int(parts[2])))
    exe_offsets = sorted({off for t in threads for mod, off, _ in t["hits"] if mod.lower() == "mp5-native.exe"})
    query = "\n".join(f"0x{IMAGE_BASE + off:x}" for off in exe_offsets)
    out = subprocess.run(["llvm-symbolizer", f"--obj={EXE}", "--functions=linkage", "--no-inlines"],
                         input=query, capture_output=True, text=True).stdout.strip().split("\n\n")
    fn_of = {off: block.split("\n")[0] for off, block in zip(exe_offsets, out)}
    names = symbolize_native.names()
    def label(mod, off):
        if mod.lower() != "mp5-native.exe":
            return system_label(mod, off)
        fn = fn_of.get(off, "?")
        m = re.match(r"func_([0-9A-Fa-f]{8})", fn)
        if m:
            fn += f" [{names.get(int(m.group(1), 16), '?')}]"
        return fn
    threads.sort(key=lambda t: -t["cpu"])
    busy_total = None
    for t in threads:
        counts = collections.Counter()
        for mod, off, n in t["hits"]:
            counts[label(mod, off)] += n
        idle = sum(n for k, n in counts.items() if re.search(r"Wait|Delay|Sleep|NtRemoveIoCompletion|GetMessage|MsgWait", k))
        if t["cpu"] < 0.5:
            continue
        print(f"== thread {t['id']}: {t['cpu']:.1f}% of a core; {t['total']} samples ({100 * idle / max(1, t['total']):.0f}% waiting)")
        for name, n in counts.most_common(top):
            print(f"  {100 * n / t['total']:5.1f}%  {name}")
        print()


if __name__ == "__main__":
    main()
