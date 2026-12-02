"""Benchmark mp5-native in the attract demo (a 3D board scene that plays the same way every time).

    python -I tools/native_bench.py <label> [mp5-native args...]
Waits 40 s, measures 15 s: whole-process CPU, NVIDIA GPU load / clock / power (nvidia-smi), then
reads the frames shown and the game's frames from the log (MP5_REPORT_SECONDS=5). Takes a screenshot.
Prints one line; appends it to build/bench/results.txt.
"""
import ctypes, ctypes.wintypes as wt, os, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_shot  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "native" / "runtime" / "mp5-native.exe"
OUT = ROOT / "build" / "bench"


def cpu_seconds(handle):
    c, e, k, u = wt.FILETIME(), wt.FILETIME(), wt.FILETIME(), wt.FILETIME()
    ctypes.windll.kernel32.GetProcessTimes(handle, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u))
    v = lambda f: (f.dwHighDateTime << 32 | f.dwLowDateTime) / 1e7
    return v(k) + v(u)


def main():
    label, extra = sys.argv[1], sys.argv[2:]
    OUT.mkdir(parents=True, exist_ok=True)
    log_path = OUT / f"{label}.log"
    env = dict(os.environ, MP5_REPORT_SECONDS="5")
    p = subprocess.Popen([str(EXE), "--disc", str(ROOT / "extracted" / "Mario-Party-5"),
                          "--user-folder", str(ROOT / "build" / "bench-user"), "--watchdog", "0", *extra],
                         cwd=EXE.parent, env=env, stdout=open(log_path, "w"), stderr=subprocess.STDOUT)
    handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, p.pid)
    time.sleep(40)
    c0, t0 = cpu_seconds(handle), time.time()
    gpu = []
    for _ in range(15):
        q = subprocess.run(["nvidia-smi", "--query-gpu=utilization.gpu,clocks.gr,power.draw",
                            "--format=csv,noheader,nounits"], capture_output=True, text=True).stdout.split(",")
        gpu.append([float(x) for x in q])
        time.sleep(1)
    cpu = (cpu_seconds(handle) - c0) / (time.time() - t0) * 100
    hwnd = native_shot.find_window(p.pid)
    if hwnd:
        native_shot.capture(hwnd, str(OUT / f"{label}.png"))
    p.kill()
    p.wait()
    lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
    fps = [l for l in lines if "frames a second shown" in l]
    api = next((l.split("graphics API: ")[1] for l in lines if "graphics API:" in l), "?")
    shown = game = "?"
    if fps:
        last = fps[-1]
        shown = last.split("graphics: ")[1].split(" frames")[0]
        if ", game " in last:
            game = last.split(", game ")[1].split(";")[0].split(" ")[0]
    avg = [sum(col) / len(col) for col in zip(*gpu)]
    line = (f"{label:28s} CPU {cpu:5.1f}% | GPU {avg[0]:4.0f}% at {avg[1]:5.0f} MHz, {avg[2]:4.0f} W | "
            f"shown {shown} game {game} | {api.split(',')[0]}")
    print(line)
    with open(OUT / "results.txt", "a", encoding="utf-8") as f:
        f.write(line + "\n")


if __name__ == "__main__":
    main()
