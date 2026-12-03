"""Drive a running mp5-native interactively: start it, press buttons, take screenshots, stop it.

    python -I tools/native_live.py start [--user-folder build/native-user] [extra mp5-native args]
    python -I tools/native_live.py press A [hold_seconds]          (BUTTON or BUTTON+BUTTON)
    python -I tools/native_live.py seq "A DOWN DOWN A" [gap_seconds]  (one tap each, gap between)
    python -I tools/native_live.py shot <name> [wait_seconds]      -> build/native-live/<name>.png
    python -I tools/native_live.py log [lines]                      (tail of the game's log)
    python -I tools/native_live.py profile                         (10 s of samples -> <user>/profile.txt)
    python -I tools/native_live.py stop

Several games at once: set MP5_LIVE_NAME=<name> for each (its own folder build/native-live/<name>).
A game that restarted itself (an online match starting) is found again by its user folder.

Presses go through MP5_INPUT_LIVE (native/src/input/pad_natives.cpp): a file the game polls.
Buttons: A B X Y Z L R START UP DOWN LEFT RIGHT (D-pad) SUP SDOWN SLEFT SRIGHT (stick).
"""
import ctypes, os, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_shot  # noqa: E402  (find_window, capture)

ROOT = Path(__file__).resolve().parent.parent
LIVE = ROOT / "build" / "native-live" / os.environ["MP5_LIVE_NAME"] if os.environ.get("MP5_LIVE_NAME")     else ROOT / "build" / "native-live"
INPUT = LIVE / "input.txt"
STATE_COMMANDS = LIVE / "state.txt"  # save_state.cpp: "save N" / "load N"
PID = LIVE / "pid.txt"
LOG = LIVE / "game.log"
EXE = ROOT / "build" / "native" / "runtime" / os.environ.get("MP5_LIVE_EXE", "mp5-native.exe")


def pid_alive(pid):
    handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
    if not handle:
        return False
    code = ctypes.c_ulong()
    ctypes.windll.kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
    ctypes.windll.kernel32.CloseHandle(handle)
    return code.value == 259  # STILL_ACTIVE


def restarted_pid():
    """The game restarted itself (new process, same user folder): find it by its command line."""
    folder_file = LIVE / "user-folder.txt"
    if not folder_file.exists():
        return None
    folder = folder_file.read_text().strip().lower()
    out = subprocess.run(["powershell", "-NoProfile", "-Command",
                          "Get-CimInstance Win32_Process -Filter \"Name='mp5-native.exe'\" | "
                          "ForEach-Object { \"$($_.ProcessId)|$($_.CommandLine)\" }"],
                         capture_output=True, text=True).stdout
    for line in out.splitlines():
        pid, _, command = line.partition("|")
        if folder in command.lower().replace("/", "\\"):
            PID.write_text(pid.strip())
            return int(pid)
    return None


def running_pid():
    if not PID.exists():
        return None
    pid = int(PID.read_text())
    if not pid_alive(pid):
        return restarted_pid()
    return pid


def old_running_pid():
    pid = int(PID.read_text())
    handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    code = ctypes.c_ulong()
    ctypes.windll.kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
    ctypes.windll.kernel32.CloseHandle(handle)
    return pid if code.value == 259 else None  # STILL_ACTIVE


def send(line):
    with open(INPUT, "a", encoding="ascii") as f:
        f.write(line + "\n")


def main():
    cmd, args = sys.argv[1], sys.argv[2:]
    LIVE.mkdir(parents=True, exist_ok=True)
    if cmd == "start":
        if running_pid():
            sys.exit("already running")
        user = "build/native-user"
        if args[:1] == ["--user-folder"]:
            user, args = args[1], args[2:]
        elif args[:1] == ["--ref-card"]:
            # a fresh folder holding a copy of the reference build's memory card, so that both
            # builds start from the same saves (tools/ref_live.py)
            import shutil
            user, args = "build/native-cmp-user", args[1:]
            card = ROOT / user / "USA" / "Card A"
            shutil.rmtree(card, ignore_errors=True)
            shutil.copytree(ROOT / "build" / "test-user" / "GC" / "USA" / "Card A", card)
        INPUT.write_text("")
        env = dict(os.environ, MP5_INPUT_LIVE=str(INPUT), MP5_STATE_COMMANDS=str(STATE_COMMANDS))
        env.setdefault("MP5_PROFILE", "10")         # `profile` command: 10 s of samples on request
        env.setdefault("MP5_PROFILE_DELAY", "-1")
        (LIVE / "user-folder.txt").write_text(str(ROOT / user))
        p = subprocess.Popen([str(EXE), "--disc", str(ROOT / "extracted" / "Mario-Party-5"),
                              "--user-folder", str(ROOT / user), "--watchdog", "30", *args],
                             cwd=EXE.parent, env=env, stdout=open(LOG, "w"), stderr=subprocess.STDOUT,
                             creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
        PID.write_text(str(p.pid))
        print("started", p.pid)
    elif cmd == "press":
        send(f"{float(args[1]) if len(args) > 1 else 0.12} {args[0]}")
    elif cmd == "seq":
        gap = float(args[1]) if len(args) > 1 else 0.5
        for b in args[0].split():
            send(f"0.12 {b}")
            time.sleep(gap)
    elif cmd == "shot":
        if len(args) > 1:
            time.sleep(float(args[1]))
        pid = running_pid()
        hwnd = native_shot.find_window(pid) if pid else None
        if not hwnd:
            sys.exit("game not running (see log)")
        out = LIVE / f"{args[0]}.png"
        native_shot.capture(hwnd, str(out))
        print(out)
    elif cmd == "log":
        n = int(args[0]) if args else 30
        print("".join(LOG.read_text(encoding="utf-8", errors="replace").splitlines(True)[-n:]))
    elif cmd == "profile":
        # Samples the running game for 10 s; then: python -I tools/profile_report.py <folder>/profile.txt
        folder = Path((LIVE / "user-folder.txt").read_text())
        (folder / "profile.txt").unlink(missing_ok=True)
        (folder / "profile.request").write_text("")
        for _ in range(200):
            time.sleep(0.25)
            if (folder / "profile.txt").exists():
                time.sleep(0.5)
                break
        print(folder / "profile.txt")
    elif cmd == "state":  # state save|load N: a save state, at the end of the next frame
        STATE_COMMANDS.write_text(f"{args[0]} {args[1]}\n")
        for _ in range(100):
            if not STATE_COMMANDS.exists():
                break
            time.sleep(0.05)
        time.sleep(0.5)
        print(LOG.read_text(errors="replace").count("state:"), "state messages in the log")
    elif cmd == "stop":
        pid = running_pid()
        if pid:
            subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True)
        print("stopped" if pid else "not running")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
