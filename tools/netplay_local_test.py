"""Two to four copies of the native game on this PC playing one online session over localhost.

    python -I tools/netplay_local_test.py [--frames 3000] [--players 2] [--host-script <file>]
                                          [--guest-script <file>] [--last-guest-script <file>] [--delay 3]

The host (player 1) and the guests (players 2-4: folders guest, guest3, guest4) each get a fresh
copy of build/native-user; a guest's own memory card is removed, so it must play on the card the
host sends. --guest-script/--guest-env/--guest-set apply to every guest; --last-guest-script
replaces the script of the last guest only (e.g. one who leaves). Both listen on
127.0.0.1 only (no firewall question). Each writes a per-frame memory hash (MP5_HASH_LOG); the
test passes when both games are identical on every frame. Results in build/netplay-test/.
"""

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "native" / "runtime" / "mp5-native.exe"
DISC = ROOT / "extracted" / "Mario-Party-5"
TEMPLATE = ROOT / "build" / "native-user"
OUT = ROOT / "build" / "netplay-test"
PORT = 52050


def fresh_user(name, keep_card):
    user = OUT / name
    shutil.rmtree(user, ignore_errors=True)
    user.mkdir(parents=True)
    shutil.copy2(TEMPLATE / "pc_settings.ini", user / "pc_settings.ini")
    if keep_card:
        shutil.copytree(TEMPLATE / "USA", user / "USA")
    else:
        (user / "USA" / "Card A").mkdir(parents=True)
    if (TEMPLATE / "Cache").exists():
        shutil.copytree(TEMPLATE / "Cache", user / "Cache")
    return user


def start(name, user, frames, extra, script, more_env=None, exe=None):
    env = dict(os.environ)
    env.update({"MP5_FRAME_LOG": "1", "MP5_HASH_RULES": "1", "MP5_HASH_LOG": str(user / "hashes.txt"), "MP5_INPUT_LOG": str(user / "inputs.txt"),
                **({"MP5_PAGE_HASH_LOG": str(user / "pages.bin")} if os.environ.get("MP5_TEST_PAGE_HASHES") else {}), "MP5_EXIT_AFTER_FRAMES": str(frames),
                "MP5_NETPLAY_BIND": "127.0.0.1", "MP5_GAME_REPORT": "0", "MP5_FIXED_DATE": "880000000"})
    for key in ("MP5_INPUT_LIVE", "MP5_INPUT_REPLAY", "MP5_INPUT_RECORD", "MP5_VIRTUAL_CLOCK"):
        env.pop(key, None)
    for kv in more_env or []:
        k, v = kv.split("=", 1)
        env[k] = v
    if script:
        env["MP5_INPUT_SCRIPT"] = str(Path(script).resolve())
    log = open(user / "game.log", "w")
    command = [str(exe or EXE), "--disc", str(DISC), "--user-folder", str(user), "--watchdog", "30"] + extra
    print(f"[{name}] {' '.join(extra)}", flush=True)
    return subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT, cwd=ROOT), log


def hashes(user):
    # With rollback a frame can be written again (its replay): the last line for a frame counts.
    words = (user / "hashes.txt").read_text().split()
    by_frame = {}
    for i in range(0, len(words) - 2, 3):
        by_frame[int(words[i])] = words[i + 2]
    return sorted(by_frame.items())


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--frames", type=int, default=3000)
    p.add_argument("--host-script")
    p.add_argument("--guest-script")
    p.add_argument("--delay", type=int, default=3)
    p.add_argument("--players", type=int, default=2)
    p.add_argument("--last-guest-script")
    p.add_argument("--allow-short", action="store_true", help="a game may end early (a player who leaves)")
    p.add_argument("--guest-env", action="append", help="KEY=VALUE for the guest only")
    p.add_argument("--guest-set", action="append", help="key=value in the guest's pc_settings.ini")
    p.add_argument("--guest-exe", help="another exe for the guests (e.g. one a release kit built)")
    args = p.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    names = ["host", "guest", "guest3", "guest4"][: max(2, min(4, args.players))]
    users = {name: fresh_user(name, keep_card=name == "host") for name in names}
    for name in names[1:]:
        for change in args.guest_set or []:  # the guest's own display settings (e.g. widescreen=0)
            ini = users[name] / "pc_settings.ini"
            key = change.split("=", 1)[0]
            lines = [l for l in ini.read_text().splitlines() if not l.startswith(key + "=")] + [change]
            ini.write_text("\n".join(lines) + "\n")
    procs = [start("host", users["host"], args.frames,
                   ["--host", str(PORT), "--delay", str(args.delay), "--players", str(len(names))], args.host_script)]
    for name in names[1:]:
        time.sleep(1.0)
        script = args.last_guest_script if name == names[-1] and args.last_guest_script else args.guest_script
        procs.append(start(name, users[name], args.frames, ["--join", f"127.0.0.1:{PORT}"], script, args.guest_env, args.guest_exe))
    codes = []
    for i, (proc, log) in enumerate(procs):
        try:
            codes.append(proc.wait(timeout=args.frames / 30 + 240 if i == 0 else 240))
        except subprocess.TimeoutExpired:
            proc.kill()
            codes.append("killed")
        log.close()
    print("exit codes", codes)
    for name in names:
        lines = [l for l in (users[name] / "game.log").read_text(errors="replace").splitlines() if "netplay" in l]
        for l in lines[:12]:
            print(f"  [{name}] {l}")
    try:
        all_hashes = {name: hashes(users[name]) for name in names}
    except FileNotFoundError as e:
        print("no hash log:", e)
        sys.exit(1)
    # The last frames may still hold a guess the exit came too early to correct (rollback): compare
    # only up to the frame before the last one asked for.
    # The last frame may still hold a guess when the game exits: compare up to the one before.
    all_hashes = {n: [h for h in v if h[0] < args.frames - 1] for n, v in all_hashes.items()}
    a = all_hashes["host"]
    ok = True
    for name in names[1:]:
        b = all_hashes[name]
        n = min(len(a), len(b))
        diff = next((i for i in range(n) if a[i] != b[i]), None)
        if diff is not None:
            print(f"{name}: FIRST DIFFERENCE at frame {a[diff][0]}: {a[diff][1]} vs {b[diff][1]}")
            ok = False
        else:
            print(f"host {len(a)} frames, {name} {len(b)} frames: identical for all {n}")
            ok &= n >= args.frames - 2 or args.allow_short
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
