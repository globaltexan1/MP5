"""Run mp5-native, capture its window at the given seconds, then close it.

    python tools/native_shot.py <out_prefix> <t1,t2,...> [extra mp5-native args]
writes <out_prefix>-<t>s.png and <out_prefix>.log
"""
import ctypes, ctypes.wintypes as wt, subprocess, sys, time
from pathlib import Path
from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "native" / "runtime" / "mp5-native.exe"
u32 = ctypes.windll.user32
g32 = ctypes.windll.gdi32
u32.SetProcessDPIAware()


def find_window(pid):
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def cb(h, _):
        p = wt.DWORD()
        u32.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and u32.IsWindowVisible(h):
            found.append(h)
        return True
    u32.EnumWindows(cb, 0)
    return found[0] if found else None


def capture(hwnd, path):
    r = wt.RECT()
    u32.GetClientRect(hwnd, ctypes.byref(r))
    w, h = r.right, r.bottom
    hdc = u32.GetDC(hwnd)
    mem = g32.CreateCompatibleDC(hdc)
    bmp = g32.CreateCompatibleBitmap(hdc, w, h)
    g32.SelectObject(mem, bmp)
    u32.PrintWindow(hwnd, mem, 3)  # PW_CLIENTONLY | PW_RENDERFULLCONTENT
    class BMI(ctypes.Structure):
        _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG), ("biPlanes", wt.WORD),
                    ("biBitCount", wt.WORD), ("biCompression", wt.DWORD), ("biSizeImage", wt.DWORD),
                    ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD),
                    ("biClrImportant", wt.DWORD)]
    bmi = BMI(ctypes.sizeof(BMI), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
    buf = ctypes.create_string_buffer(w * h * 4)
    g32.GetDIBits(mem, bmp, 0, h, buf, ctypes.byref(bmi), 0)
    Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB").save(path)
    g32.DeleteObject(bmp); g32.DeleteDC(mem); u32.ReleaseDC(hwnd, hdc)


def main():
    prefix, times = sys.argv[1], [float(t) for t in sys.argv[2].split(",")]
    args = [str(EXE), "--disc", str(ROOT / "extracted" / "Mario-Party-5"),
            "--user-folder", str(ROOT / "build" / "native-user"), "--watchdog", "10", *sys.argv[3:]]
    log = open(prefix + ".log", "w")
    p = subprocess.Popen(args, cwd=EXE.parent, stdout=log, stderr=subprocess.STDOUT)
    start = time.time()
    for t in times:
        time.sleep(max(0, start + t - time.time()))
        hwnd = find_window(p.pid)
        if hwnd:
            capture(hwnd, f"{prefix}-{int(t)}s.png")
            print("shot", f"{prefix}-{int(t)}s.png")
        else:
            print("no window at", t)
    p.kill()


if __name__ == "__main__":
    main()
