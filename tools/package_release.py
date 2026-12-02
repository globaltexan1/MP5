"""Make the GitHub release of Mario Party 5 PC: a portable folder and its zip, with no game data
(docs/RELEASE_PLAN.md).

    python tools/package_release.py [--no-zip]

From the developer's build (tools/build_native.py, which must be current) it writes

  build/release/Mario Party 5/          the folder a player unzips
      Mario Party 5.exe                 mp5-setup.exe: asks for the disc, builds the game here
      *.dll                             Dawn, DXC, SDL3, libpng, zlib
      README.txt, LICENSES/
      build-kit/                        what builds the game on the player's PC:
          build.cmd                     run by the setup screen (setup/setup_screen.cpp)
          kit/                          build_game.py (the driver), the two prep scripts, recipe.json
          python/ dotnet/ translator/   Python, the .NET runtime, WiiCompiled's translator
          llvm/                         clang + lld + the MinGW sysroot (x86-64 only)
          lib/                          the prebuilt runtime and libraries the game links with
          src/ include/ game/           headers and sources the translator and compiler read
          symbols/                      the decomp's symbol names (CC0)
  build/release/MarioParty5-PC-<version>.zip

The recipe (compile and link commands) is taken from the developer build's own ninja file, so the
game built on a player's PC is built exactly as the one tested here (its debug info left out at the link).
"""
import argparse, json, os, random, re, shlex, shutil, subprocess, sys, time, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
B = ROOT / "build" / "native" / "runtime"
TRANSLATION_GAME = ROOT / "build" / "native" / "translation" / "game"
REL_PACK = ROOT / "build" / "native" / "rel-pack"
WIICOMPILED = ROOT / "build" / "deps" / "Wiicompiled"
DOTNET = ROOT / "build" / "tools" / "dotnet"
TRANSLATOR_BIN = WIICOMPILED / "translator" / "src" / "Translator.Cli" / "bin" / "Release" / "net8.0"
DECOMP_CONFIG = ROOT / "lib" / "marioparty5" / "config" / "GP5E01_00"
DISC = ROOT / "extracted" / "Mario-Party-5"
OUT = ROOT / "build" / "release"
FOLDER = OUT / "Mario Party 5"
DLLS = ["webgpu_dawn.dll", "dxcompiler.dll", "dxil.dll", "SDL3.dll", "libpng16.dll", "libzlib1.dll"]
# Never in a release (docs/RELEASE_PLAN.md rules): the disc's files and anything made from them.
FORBIDDEN_EXT = {".dol", ".rel", ".iso", ".gcm", ".rvz", ".thp", ".tpl", ".bin", ".mp5state", ".raw"}
FORBIDDEN_DIRS = {"translation", "rel-pack", "rel-input", "game-data", "user", "update", "extracted", "work"}


def top_dir(rel):
    """The folder's own first-level folder, or the kit's (where a disc or a build would land)."""
    parts = rel.parts[:-1]
    if parts[:1] == ("build-kit",):
        parts = parts[1:]
    return parts[0] if parts else ""


def toolchain():
    clang = shutil.which("clang++") or shutil.which("clang")
    if not clang:
        sys.exit("clang is not on PATH")
    return Path(clang).resolve().parent.parent


def ninja_unescape(s):
    return re.sub(r"\$(.)", r"\1", s)


def ninja_build_statement(target):
    """The explicit inputs and variables of `build <target>: ...` in build.ninja."""
    text = (B / "build.ninja").read_text(encoding="utf-8").replace("$\r\n", "").replace("$\n", "")
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if line.startswith(f"build {target}:"):
            head = line.split(":", 1)[1]
            tokens = re.findall(r"(?:\$.|[^\s$])+", head)       # "$ " is a space inside a path
            tokens = [ninja_unescape(t) for t in tokens]
            inputs = []
            for t in tokens[1:]:
                if t in ("|", "||"):
                    break
                inputs.append(t)
            variables = {}
            for line2 in lines[i + 1:]:
                if not line2.startswith("  "):
                    break
                k, _, v = line2.strip().partition(" = ")
                variables[k] = v
            return inputs, variables
    sys.exit(f"no build statement for {target}")


def split_command(cmd):
    """A ninja command line as arguments (Windows quoting: "..." anywhere in an argument, \\" a quote)."""
    out, cur, quoted, has = [], [], False, False
    i = 0
    while i < len(cmd):
        c = cmd[i]
        if c == "\\" and cmd[i + 1:i + 2] == '"':
            cur.append('"')
            has = True
            i += 2
            continue
        if c == '"':
            quoted = not quoted
            has = True
        elif c in " \t" and not quoted:
            if has:
                out.append("".join(cur))
            cur, has = [], False
        else:
            cur.append(c)
            has = True
        i += 1
    if has:
        out.append("".join(cur))
    return out


def compile_template(cmd, kit_clang):
    args = split_command(cmd)
    if Path(args[0]).name.lower() in ("cmd.exe",):
        sys.exit("unexpected wrapped compile command")
    paths = [(TRANSLATION_GAME.as_posix(), "@GAME@"), (REL_PACK.as_posix(), "@RELPACK@"),
             ((ROOT / "native" / "src").as_posix(), "@KIT@/src"),
             ((WIICOMPILED / "runtime" / "include").as_posix(), "@KIT@/include/wiicompiled")]
    out = [f"@KIT@/llvm/bin/{Path(args[0]).name}"]
    i = 1
    while i < len(args):
        a = args[i]
        # -g stays: clang's code is not always the same without it (a few functions differ), and
        # the exe must be the one tested. The link drops the debug info (--strip-debug).
        if a == "-MD":
            i += 1
            continue
        if a in ("-MT", "-MF"):
            i += 2
            continue
        if a == "-o":
            out += ["-o", "@OUT@"]
            i += 2
            continue
        if a == "-c":
            out += ["-c", "@SOURCE@"]
            i += 2
            continue
        if a == "-isystem" or a == "-I":
            a = a + args[i + 1]
            i += 1
        if a.startswith("-I") or a.startswith("-isystem"):
            flag = "-I" if a.startswith("-I") else "-isystem"
            path = a[len(flag):]
            mapped = next((path.replace(src, dst, 1) for src, dst in paths if path.startswith(src)), None)
            if mapped is not None:
                out.append(flag + mapped)
            i += 1
            continue
        out.append(a)
        i += 1
    check_no_developer_paths(out)
    return out


def check_no_developer_paths(args):
    """The recipe runs on other PCs: only @KIT@-style places, no drive paths of this one."""
    for a in args:
        if re.search(r"[A-Za-z]:[/\\]", a) or "Project/" in a or "Project\\" in a:
            sys.exit(f"a developer path is left in the recipe: {a}")


def copy_tree(src, dst, skip=lambda p: False):
    for p in src.rglob("*"):
        if p.is_file() and not skip(p.relative_to(src)):
            t = dst / p.relative_to(src)
            t.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, t)


def size_mb(path):
    return sum(p.stat().st_size for p in path.rglob("*") if p.is_file()) / 2**20


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-zip", action="store_true")
    a = ap.parse_args()
    T = toolchain()
    strip = T / "bin" / "llvm-strip.exe"
    version = re.search(r'TEXT = "([^"]+)"', (ROOT / "native" / "src" / "version.h").read_text()).group(1)
    for f in ("mp5-native.exe", "mp5-setup.exe"):
        if not (B / f).exists():
            sys.exit(f"build first: python tools/build_native.py (no {B / f})")

    shutil.rmtree(FOLDER, ignore_errors=True)
    kit = FOLDER / "build-kit"
    (kit / "kit").mkdir(parents=True)

    # --- the recipe -----------------------------------------------------------------------------
    commands = subprocess.run(["ninja", "-C", str(B), "-t", "commands", "mp5-native.exe"], capture_output=True,
                              text=True, check=True).stdout.splitlines()
    def find(pred, what):
        c = next((c for c in commands if pred(c)), None)
        if c is None:
            sys.exit(f"no {what} command in the ninja file")
        return c
    recipe = {
        "version": version,
        "compile": {
            "translated_cpp": compile_template(find(lambda c: "translated_game.dir/" in c and ".cpp.obj -c" in c,
                                                    "translated C++"), T),
            "translated_asm": compile_template(find(lambda c: "data_sections_init_blobs_coff.S.obj -c" in c,
                                                    "data blob"), T),
            "rel_homes": compile_template(find(lambda c: "rel_homes.cpp.obj -c" in c, "rel_homes"), T),
        },
    }
    inputs, variables = ninja_build_statement("mp5-native.exe")
    link = ["@KIT@/llvm/bin/clang++.exe"]
    link += split_command(variables.get("FLAGS", ""))
    link += split_command(variables.get("LINK_FLAGS", ""))
    lib = kit / "lib"
    placed = False
    prebuilt = []
    order = []
    for item in inputs + split_command(variables.get("LINK_LIBRARIES", "")) + split_command(variables.get("LINK_PATH", "")):
        if "translated_game.dir/" in item or item.endswith("rel_homes.cpp.obj"):
            # The link order of the game's objects, by source name: the same order gives the same
            # exe (which copy of a shared inline function is kept, and the padding between them).
            order.append(Path(item).name.split(".")[0])
            if not placed:
                link.append("@OBJECTS@")
                placed = True
            continue
        if item.startswith("-"):
            link.append(item)
            continue
        source = B / item
        if not source.is_file():
            sys.exit(f"link input not found: {item}")
        prebuilt.append(item)
        link.append(item)          # relative: the driver links in build-kit/lib
    link += ["-o", "@OUT@"]
    for item in prebuilt:
        t = lib / item
        t.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(B / item, t)
        if t.suffix in (".a", ".obj", ".o") and not t.name.endswith(".dll.a"):
            subprocess.run([str(strip), "--strip-debug", str(t)], check=True)
    check_no_developer_paths(link)
    recipe["link"] = link
    # Then the debug info out, as llvm-strip does to the developer's exe (the code stays as linked).
    recipe["strip"] = ["@KIT@/llvm/bin/llvm-strip.exe", "--strip-debug", "@OUT@"]
    recipe["object_order"] = order
    recipe["translate_seconds"] = 90
    (kit / "kit" / "recipe.json").write_text(json.dumps(recipe, indent=1), encoding="utf-8")
    print(f"recipe: {len(prebuilt)} prebuilt link inputs ({size_mb(lib):.0f} MB)")

    # --- the driver, the prep scripts, sources and symbols ------------------------------------------
    # The translator's frozen shard boundaries (72 function start addresses, all in the decomp's
    # symbols): the same grouping of functions into files as the developer build, so the same exe.
    shutil.copy2(TRANSLATION_GAME / "build_shards" / "base_common_shard_map.json", kit / "kit")
    for f in ("build_kit/build_game.py", "mp5_rel_pack.py", "wiicompiled_project.py"):
        shutil.copy2(ROOT / "tools" / f, kit / "kit" / Path(f).name)
    (kit / "build.cmd").write_text(
        "@echo off\r\n"
        "rem Builds the game in this folder (run by Mario Party 5.exe: build.cmd \"<the exe>\").\r\n"
        "\"%~dp0python\\python.exe\" -I \"%~dp0kit\\build_game.py\" --folder \"%~dp0..\" --exe %1\r\n",
        encoding="utf-8")
    copy_tree(ROOT / "native" / "src", kit / "src", lambda p: p.suffix not in (".h", ".hpp", ".cpp", ".inc", ".S"))
    (kit / "game").mkdir()
    shutil.copy2(ROOT / "native" / "game" / "rel_homes.cpp", kit / "game")
    copy_tree(WIICOMPILED / "runtime" / "include", kit / "include" / "wiicompiled")
    copy_tree(DECOMP_CONFIG, kit / "symbols" / "GP5E01_00", lambda p: p.name != "symbols.txt")

    # --- Python, .NET, the translator, clang --------------------------------------------------------
    py_skip_dirs = {"test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip", "lib2to3", "site-packages",
                    "pydoc_data", "tcl", "venv", "__pycache__", "sqlite3", "curses", "dbm", "Scripts", "include",
                    "libs", "unittest", "xmlrpc", "wsgiref", "distutils"}
    py_skip_files = re.compile(r"(?i)(tcl|tk|_tkinter|libcrypto|libssl|_ssl|sqlite|_sqlite|_hashlib|pythonw)")
    copy_tree(T / "python", kit / "python",
              lambda p: any(part in py_skip_dirs for part in p.parts[:-1]) or bool(py_skip_files.search(p.name)))
    dotnet = kit / "dotnet"
    dotnet.mkdir()
    for f in ("dotnet.exe", "LICENSE.txt", "ThirdPartyNotices.txt"):
        shutil.copy2(DOTNET / f, dotnet / f)
    copy_tree(DOTNET / "host", dotnet / "host")
    copy_tree(DOTNET / "shared" / "Microsoft.NETCore.App", dotnet / "shared" / "Microsoft.NETCore.App")
    copy_tree(TRANSLATOR_BIN, kit / "translator", lambda p: p.suffix == ".pdb")
    llvm = kit / "llvm"
    for f in ("clang.exe", "clang++.exe", "clang-22.exe", "ld.lld.exe", "llvm-strip.exe", "libLLVM-22.dll", "libclang-cpp.dll",
              "libc++.dll", "libunwind.dll", "libwinpthread-1.dll", "x86_64-w64-windows-gnu.cfg",
              "mingw32-common.cfg"):
        src = T / "bin" / f
        if not src.exists():
            sys.exit(f"toolchain file missing: {src}")
        (llvm / "bin").mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, llvm / "bin" / f)
    copy_tree(T / "include", llvm / "include")
    clang_res = next((T / "lib" / "clang").iterdir())
    copy_tree(clang_res / "include", llvm / "lib" / "clang" / clang_res.name / "include")
    (llvm / "lib" / "clang" / clang_res.name / "lib" / "windows").mkdir(parents=True)
    shutil.copy2(clang_res / "lib" / "windows" / "libclang_rt.builtins-x86_64.a",
                 llvm / "lib" / "clang" / clang_res.name / "lib" / "windows")
    copy_tree(T / "x86_64-w64-mingw32" / "include", llvm / "x86_64-w64-mingw32" / "include")
    copy_tree(T / "x86_64-w64-mingw32" / "lib", llvm / "x86_64-w64-mingw32" / "lib")
    shutil.copy2(T / "LICENSE.TXT", llvm / "LICENSE.TXT")

    # --- the folder's own files ----------------------------------------------------------------------
    shutil.copy2(B / "mp5-setup.exe", FOLDER / "Mario Party 5.exe")
    subprocess.run([str(strip), "--strip-debug", str(FOLDER / "Mario Party 5.exe")], check=True)
    for dll in DLLS:
        shutil.copy2(B / dll, FOLDER / dll)
    lic = FOLDER / "LICENSES"
    lic.mkdir()
    for src, name in [(ROOT / "native" / "LICENSE", "Mario-Party-5-PC (GPL-3.0).txt"),
                      (WIICOMPILED / "LICENSE", "WiiCompiled (GPL-3.0).txt"),
                      (WIICOMPILED / "THIRD-PARTY-NOTICES.md", "WiiCompiled third-party notices.md"),
                      (ROOT / "lib" / "marioparty5" / "LICENSE", "marioparty5 decomp symbols (CC0).txt"),
                      (T / "LICENSE.TXT", "LLVM-MinGW.txt"),
                      (T / "python" / "LICENSE.txt", "Python.txt"),
                      (DOTNET / "LICENSE.txt", "dotNET.txt")]:
        if src.exists():
            shutil.copy2(src, lic / name)
    (FOLDER / "README.txt").write_text(f"""Mario Party 5 PC {version}

A native PC version of Mario Party 5 (GameCube, USA). No game is included: you need your own
Mario Party 5 (USA) disc image (.iso or .gcm).

First start: open "Mario Party 5.exe", choose your disc image. The game's files are copied into
this folder (game-data) and the game is built here, which takes a few minutes. After that the disc
image is no longer needed.

Everything stays in this folder: your saves and settings are in user/. Updates come from GitHub
by themselves (PC Settings > Updates; F1 or Z + Start opens the menu) and never change user/.

The settings start as the game itself is, in full screen. Change them in PC Settings.
""".replace("\n", "\r\n"), encoding="utf-8")

    # --- the rules: no game data in the release ----------------------------------------------------
    bad = [p for p in FOLDER.rglob("*") if p.is_file() and
           (p.suffix.lower() in FORBIDDEN_EXT or top_dir(p.relative_to(FOLDER)) in FORBIDDEN_DIRS)]
    if bad:
        sys.exit("game data in the release:\n" + "\n".join(str(p) for p in bad[:20]))
    dol = (DISC / "sys" / "main.dol").read_bytes() if (DISC / "sys" / "main.dol").exists() else b""
    if dol:
        # 48-byte pieces of the biggest code section, none mostly zero.
        texts = [(int.from_bytes(dol[4 * i:4 * i + 4], "big"), int.from_bytes(dol[0x90 + 4 * i:0x94 + 4 * i], "big"))
                 for i in range(7)]
        text_off, text_size = max(texts, key=lambda t: t[1])
        rng = random.Random(5)
        samples = []
        while len(samples) < 24:
            o = text_off + rng.randrange(0, text_size - 48)
            piece = dol[o:o + 48]
            if piece.count(0) <= 12 and len(set(piece)) >= 16:
                samples.append(piece)
        for p in [FOLDER / "Mario Party 5.exe", *(lib.rglob("*.a")), *(lib.rglob("*.obj"))]:
            data = p.read_bytes()
            hits = sum(1 for s in samples if s in data)
            if hits:
                sys.exit(f"{p} holds {hits} pieces of main.dol's code")
    print(f"checked: no game data ({sum(1 for _ in FOLDER.rglob('*'))} files)")
    for part in ("python", "dotnet", "translator", "llvm", "lib", "src", "include", "symbols"):
        print(f"  build-kit/{part}: {size_mb(kit / part):.0f} MB")
    print(f"folder: {size_mb(FOLDER):.0f} MB")

    if not a.no_zip:
        zip_path = OUT / f"MarioParty5-PC-{version}.zip"
        zip_path.unlink(missing_ok=True)
        t = time.time()
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for p in sorted(FOLDER.rglob("*")):
                if p.is_file():
                    z.write(p, Path("Mario Party 5") / p.relative_to(FOLDER))
        print(f"zip: {zip_path} {zip_path.stat().st_size / 2**20:.0f} MB ({time.time() - t:.0f} s)")
        # Only the newest release stays on this PC (user, 2026-12-02): earlier zips are on GitHub,
        # and the unpacked folder was only the zip's source.
        for old in OUT.glob("MarioParty5-PC-*.zip"):
            if old != zip_path:
                old.unlink()
                print(f"removed older {old.name}")
        shutil.rmtree(FOLDER, ignore_errors=True)


if __name__ == "__main__":
    main()
