"""Builds Mario Party 5 PC in a portable folder from the player's own disc (docs/RELEASE_PLAN.md).

The release's exe runs this through build-kit/build.cmd (setup/setup_screen.cpp), hidden, after
the disc's files are copied into game-data/disc. It does what tools/build_native.py does on the
developer's PC, with the kit's own tools and the recipe tools/package_release.py wrote from that
build, so the game built here is the one tested:

  1. the disc's RELs packed at their homes, the translator's project   (mp5_rel_pack.py, ...)
  2. the game's code translated to C++                                 (WiiCompiled's translator)
  3. compiled and linked with the kit's prebuilt runtime                (clang, lld)
  4. the exe that started this replaced with the game                   (the old one: update/old)

Progress goes to build/progress.txt as "progress <0..1> <text>" lines (shown by the setup
screen); everything the tools print goes to build/build.log (the setup screen sends it there).
Nothing here is written outside the folder.

    python -I build_game.py --folder <portable folder> --exe <the exe to replace>
"""
import argparse, concurrent.futures, json, os, shutil, subprocess, sys, threading, time
from pathlib import Path

KIT = Path(__file__).resolve().parent.parent           # build-kit/
EMPTY_RELS = {"m401Dll", "m416Dll", "m425Dll", "m435Dll", "m438Dll", "m444dll", "sampledll"}  # 148-byte stubs
ENTRY = "0x80003154"                                     # as tools/build_native.py


class Progress:
    """The bar: steps own a share of it; a long step without counts creeps on a timer."""

    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.value = 0.0
        self.text = ""
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("", encoding="utf-8")

    def set(self, value, text=None):
        with self.lock:
            self.value = max(self.value, min(value, 1.0))
            if text is not None:
                self.text = text
            with self.path.open("a", encoding="utf-8") as f:
                f.write(f"progress {self.value:.3f} {self.text}\n")

    def creep(self, start, end, seconds, text):
        """Moves from start toward end over about `seconds` until the returned stop() is called."""
        self.set(start, text)
        done = threading.Event()

        def run():
            t0 = time.time()
            while not done.wait(1.0):
                f = 1 - 0.5 ** ((time.time() - t0) / max(seconds / 2, 1))  # never quite reaches end
                self.set(start + (end - start) * f)

        threading.Thread(target=run, daemon=True).start()

        def stop():
            done.set()
            self.set(end)
        return stop


def log(*parts):
    print(*parts, flush=True)


def run(cmd, **kw):
    log("+", " ".join(str(c) for c in cmd))
    t = time.time()
    r = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace", **kw)
    if r.stdout:
        log(r.stdout.rstrip())
    log(f"  ({time.time() - t:.1f} s, exit {r.returncode})")
    if r.returncode != 0:
        raise SystemExit(f"failed: {Path(str(cmd[0])).name} (exit {r.returncode})")
    return r.stdout


def fill(args, values):
    out = []
    for a in args:
        for key, value in values.items():
            a = a.replace(key, value)
        out.append(a)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--folder", type=Path, required=True)
    ap.add_argument("--exe", type=Path, required=True)
    ap.add_argument("--keep-work", action="store_true", help="keep build/work (the translated code)")
    a = ap.parse_args()
    folder = a.folder.resolve()
    disc = folder / "game-data" / "disc"
    work = folder / "build" / "work"
    progress = Progress(folder / "build" / "progress.txt")
    recipe = json.loads((KIT / "kit" / "recipe.json").read_text(encoding="utf-8"))
    python = sys.executable
    t_start = time.time()

    if not (disc / "sys" / "main.dol").exists():
        raise SystemExit(f"no disc files in {disc}")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    # 1. The RELs at their homes and the translator's project.
    progress.set(0.01, "Reading the game's code")
    rel_input = work / "rel-input"
    rel_input.mkdir()
    for rel in sorted((disc / "files" / "dll").glob("*.rel")):
        if rel.stem not in EMPTY_RELS:
            shutil.copy2(rel, rel_input / rel.name)
    symbols = KIT / "symbols" / "GP5E01_00"
    run([python, "-I", KIT / "kit" / "mp5_rel_pack.py", "--out", work / "rel-pack", "--rel-dir", rel_input,
         "--symbols", symbols])
    translation = work / "translation"
    run([python, "-I", KIT / "kit" / "wiicompiled_project.py", "--out", translation, "--rel-pack", work / "rel-pack",
         "--natives", KIT / "src", "--dol", disc / "sys" / "main.dol", "--symbols", symbols / "symbols.txt"])

    # 2. Translated to C++.
    env = dict(os.environ, DOTNET_ROOT=str(KIT / "dotnet"), DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1",
               DOTNET_gcServer="0")
    translator = KIT / "translator" / "Translator.Cli.exe"
    game = translation / "game"
    stop = progress.creep(0.03, 0.22, recipe.get("translate_seconds", 90), "Translating the game's code")
    run([translator, "translate-recursive", ENTRY, "--project", "project.yml", "--outdir", game / "functions",
         "--output-metadata", game / "generated" / "base_translation_output.json"], env=env, cwd=translation)
    run([translator, "generate-data-init", "--project", "project.yml"], env=env, cwd=translation)
    # The developer build's shard boundaries (package_release.py): the same files, the same exe.
    (game / "build_shards").mkdir(parents=True, exist_ok=True)
    shutil.copy2(KIT / "kit" / "base_common_shard_map.json", game / "build_shards")
    run([translator, "emit-build-shards", "--project", "project.yml",
         "--base-metadata", game / "generated" / "base_translation_output.json",
         "--base-functions-dir", game / "functions", "--native-source-dir", KIT / "src",
         "--out", game / "build_shards"], env=env, cwd=translation)
    stop()

    # 3. Compiled (as native/CMakeLists.txt's translated_game) and linked.
    blobs = (game / "data_sections_init_blobs.S").read_text(encoding="utf-8")
    blobs = blobs.replace('.section .rodata,"a",@progbits', '.section .rdata,"dr"')
    blobs = blobs.replace('.section .note.GNU-stack,"",@progbits', "")
    coff = work / "data_sections_init_blobs_coff.S"
    coff.write_text(blobs, encoding="utf-8")
    sources = []
    for d in ("base_common", "base_registration", "base_dispatch"):
        sources += [("translated_cpp", p) for p in sorted((game / "build_shards" / d).glob("*.cpp"))]
    sources += [("translated_cpp", game / "data_sections_init.cpp"), ("translated_asm", coff),
                ("rel_homes", KIT / "game" / "rel_homes.cpp")]
    objects_dir = work / "obj"
    objects_dir.mkdir()
    values = {"@KIT@": KIT.as_posix(), "@GAME@": game.as_posix(), "@RELPACK@": (work / "rel-pack").as_posix()}
    # Linked in the developer build's order (recipe), so the exe is the one tested.
    rank = {name: i for i, name in enumerate(recipe.get("object_order", []))}
    sources.sort(key=lambda ks: rank.get(ks[1].stem, len(rank)))
    jobs = []
    for i, (kind, source) in enumerate(sources):
        obj = objects_dir / f"{i:04d}_{source.stem}.obj"
        cmd = fill(recipe["compile"][kind], dict(values, **{"@SOURCE@": source.as_posix(), "@OUT@": obj.as_posix()}))
        jobs.append((source.stat().st_size + 20000, cmd, obj))
    total = sum(w for w, _, _ in jobs)
    done = [0]
    progress.set(0.22, f"Compiling the game's code (0 of {len(jobs)})")
    errors = []

    def compile_one(job):
        weight, cmd, obj = job
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        with progress.lock:
            done[0] += 1
            n = done[0]
        if r.returncode != 0:
            errors.append(f"{obj.name}: exit {r.returncode}\n{r.stdout}")
        return weight

    finished_weight = 0
    threads = max(1, (os.cpu_count() or 4) - 1)   # one core left so the PC stays usable
    log(f"compiling {len(jobs)} files on {threads} threads")
    t_compile = time.time()
    # Biggest first: the long ones do not end up alone at the end.
    with concurrent.futures.ThreadPoolExecutor(threads) as pool:
        for weight in pool.map(compile_one, sorted(jobs, key=lambda j: -j[0])):
            finished_weight += weight
            progress.set(0.22 + 0.70 * finished_weight / total,
                         f"Compiling the game's code ({done[0]} of {len(jobs)})")
    log(f"  compiled in {time.time() - t_compile:.0f} s")
    if errors:
        log("\n".join(errors[:5]))
        raise SystemExit(f"{len(errors)} files did not compile")

    progress.set(0.93, "Linking")
    built = work / "Mario Party 5.exe"
    link = []
    for arg in recipe["link"]:
        if arg == "@OBJECTS@":
            link += [o.as_posix() for _, _, o in jobs]
        else:
            link += fill([arg], dict(values, **{"@OUT@": built.as_posix()}))
    run(link, cwd=KIT / "lib")
    if "strip" in recipe:
        run(fill(recipe["strip"], dict(values, **{"@OUT@": built.as_posix()})))

    # 4. The game takes the place of the exe that started this (Windows lets a running exe be
    # renamed; setup_screen.cpp removes update/old at the next start).
    progress.set(0.98, "Putting the game in place")
    exe = a.exe.resolve()
    old = folder / "update" / "old"
    old.mkdir(parents=True, exist_ok=True)
    if exe.exists():
        # An update has already put the running exe there (it cannot be deleted while it runs):
        # a free name then. setup_screen.cpp empties update/old at the next start.
        target = old / exe.name
        n = 1
        while target.exists():
            try:
                target.unlink()
            except OSError:
                n += 1
                target = old / f"{exe.stem} ({n}){exe.suffix}"
        exe.rename(target)
    shutil.copy2(built, exe)
    if not a.keep_work:
        shutil.rmtree(work, ignore_errors=True)   # derived from the disc; rebuilt by each update
    log(f"built {exe} in {time.time() - t_start:.0f} s")
    progress.set(1.0, "Done")


if __name__ == "__main__":
    try:
        main()
    except SystemExit as e:
        if e.code not in (None, 0):
            print(f"error: {e.code}", flush=True)
            sys.exit(1)
