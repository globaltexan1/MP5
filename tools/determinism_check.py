"""Runs the native game twice with the same inputs and compares a hash of game memory every frame.

Online play (docs/NETPLAY_PLAN.md) needs every PC to compute exactly the same game from the same
inputs. This tool checks that on one PC: run A records its inputs (whatever the input script or
nothing presses), run B replays them, and every frame's memory hash must match.

    python -I tools/determinism_check.py [--frames 1800] [--script build/native-shots/input.txt]
                                         [--real-clock] [--runs 2] [--dump-at N]

Each run gets a fresh copy of the test user folder's memory card and settings (build/native-user),
the same fixed date (MP5_FIXED_DATE), and the virtual clock (MP5_VIRTUAL_CLOCK=1) unless
--real-clock. Results in build/determinism/. Exit code 0 = all runs identical.

With --dump-at N both runs also write their memory at frame N; the differing addresses are listed
(use it with the first bad frame this tool reports).
"""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "native" / "runtime" / "mp5-native.exe"
DISC = ROOT / "extracted" / "Mario-Party-5"
TEMPLATE = ROOT / "build" / "native-user"
OUT = ROOT / "build" / "determinism"
FIXED_DATE = "880000000"  # 2027-11-21, any fixed value works


def apply_settings(ini: Path, changes):
    """Sets key=value lines in a pc_settings.ini copy (run B's local settings, e.g. widescreen=0)."""
    lines = ini.read_text().splitlines()
    for change in changes or []:
        key = change.split("=", 1)[0]
        lines = [l for l in lines if not l.startswith(key + "=")] + [change]
    ini.write_text("\n".join(lines) + "\n")


def fresh_user(name: str) -> Path:
    user = OUT / name
    shutil.rmtree(user, ignore_errors=True)
    user.mkdir(parents=True)
    shutil.copytree(TEMPLATE / "USA", user / "USA")
    shutil.copy2(TEMPLATE / "pc_settings.ini", user / "pc_settings.ini")
    if (TEMPLATE / "Cache").exists():  # shader cache: only speeds up the start
        shutil.copytree(TEMPLATE / "Cache", user / "Cache")
    return user


def run(name: str, frames: int, args, record=None, replay=None, script=None, settings=None) -> Path:
    user = fresh_user(name)
    apply_settings(user / "pc_settings.ini", settings)
    env = dict(os.environ)
    env.update({
        "MP5_FIXED_DATE": FIXED_DATE,
        "MP5_HASH_LOG": str(user / "hashes.txt"),
        "MP5_EXIT_AFTER_FRAMES": str(frames),
        "MP5_PAGE_HASH_LOG": str(user / "pages.bin"),
        "MP5_GAME_REPORT": "0",
    })
    if not args.real_clock:
        env["MP5_VIRTUAL_CLOCK"] = "1"
    if record:
        env["MP5_INPUT_RECORD"] = str(record)
    if replay:
        env["MP5_INPUT_REPLAY"] = str(replay)
    if script:
        env["MP5_INPUT_SCRIPT"] = str(Path(script).resolve())
    if args.dump_at:
        env["MP5_DUMP_FRAME"] = str(args.dump_at)
    for kv in args.extra_env or []:
        k, v = kv.split("=", 1)
        env[k] = v
    for key in ("MP5_INPUT_LIVE", "MP5_STATE_COMMANDS", "MP5_UNLOCK_ALL"):
        env.pop(key, None)
    log = open(user / "game.log", "w")
    print(f"[{name}] running {frames} frames ...", flush=True)
    command = [str(EXE), "--disc", str(DISC), "--user-folder", str(user), "--watchdog", "30"]
    if args.session is not None:
        command += ["--session", args.session or f"date={FIXED_DATE}"]
    code = subprocess.call(command,
                           env=env, stdout=log, stderr=subprocess.STDOUT, cwd=ROOT)
    log.close()
    if code != 0:
        print(f"[{name}] exited with code {code} (see {user / 'game.log'})")
    return user


def read_hashes(user: Path):
    lines = (user / "hashes.txt").read_text().split()
    return [(int(lines[i]), int(lines[i + 1]), lines[i + 2]) for i in range(0, len(lines) - 2, 3)]


def compare(a: Path, b: Path) -> bool:
    ha, hb = read_hashes(a), read_hashes(b)
    n = min(len(ha), len(hb))
    print(f"{a.name}: {len(ha)} frames, {b.name}: {len(hb)} frames")
    for i in range(n):
        fa, ta, xa = ha[i]
        fb, tb, xb = hb[i]
        if (ta, xa) != (tb, xb):
            what = "memory" if xa != xb else "time base"
            print(f"FIRST DIFFERENCE at frame {fa} ({what}): time {ta} vs {tb}, hash {xa} vs {xb}")
            return False
    if len(ha) != len(hb):
        print("runs have different lengths")
        return False
    print(f"identical for all {n} frames (last time base {ha[-1][1] if ha else 0})")
    return True


def diff_dumps(a: Path, b: Path, frame: int):
    da = (a / f"hashes.txt.frame{frame}.bin").read_bytes()
    db = (b / f"hashes.txt.frame{frame}.bin").read_bytes()
    ranges, start = [], None
    for i in range(len(da)):
        if da[i] != db[i]:
            if start is None:
                start = i
        elif start is not None:
            ranges.append((start, i))
            start = None
    if start is not None:
        ranges.append((start, len(da)))
    print(f"{len(ranges)} differing ranges at frame {frame}:")
    for s, e in ranges[:60]:
        print(f"  0x{0x80000000 + s:08X} .. 0x{0x80000000 + e:08X} ({e - s} bytes)")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--frames", type=int, default=1800)
    p.add_argument("--script")
    p.add_argument("--real-clock", action="store_true")
    p.add_argument("--runs", type=int, default=2)
    p.add_argument("--dump-at", help="frame[,frame...]")
    p.add_argument("--b-set", action="append", help="key=value in the replay runs' pc_settings.ini "
                   "(local settings that must not change the game, e.g. widescreen=0)")
    p.add_argument("--session", nargs="?", const="", help="run as an online session (netplay/session.h); "
                   "optional host settings, e.g. widescreen=1,fast_board=0,date=880000000")
    p.add_argument("--replay-inputs", help="an inputs.bin both runs replay (instead of recording run A)")
    p.add_argument("--extra-env", action="append", help="KEY=VALUE for every run")
    args = p.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    inputs = OUT / "inputs.bin"
    if args.replay_inputs:  # both runs replay a recording: the same moments in both
        inputs = Path(args.replay_inputs).resolve()
        users = [run("run_a", args.frames, args, replay=inputs)]
    else:
        users = [run("run_a", args.frames, args, record=inputs, script=args.script)]
    for k in range(1, args.runs):
        users.append(run(f"run_{chr(ord('a') + k)}", args.frames, args, replay=inputs, settings=args.b_set))
    ok = True
    for other in users[1:]:
        ok &= compare(users[0], other)
        if args.dump_at:
            for f in args.dump_at.split(","):
                diff_dumps(users[0], other, int(f))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
