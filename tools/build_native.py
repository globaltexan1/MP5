"""Build Mario Party 5 native (docs/NATIVE_PLAN.md): pack the RELs, translate the game with
WiiCompiled's translator, then configure and build native/ with aurora.

    python tools/build_native.py [--skip-translate] [--config Release|RelWithDebInfo] [-j N]

Everything goes under build/native/ (translation/, runtime/); the program is
build/native/runtime/mp5-native.exe. Needs the .NET 8 SDK in build/tools/dotnet, the WiiCompiled
checkout in build/deps/Wiicompiled (with patches/wiicompiled applied), clang, cmake and ninja.
"""
import argparse, os, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "native"
TRANSLATION = BUILD / "translation"
RUNTIME_BUILD = BUILD / "runtime"
REL_PACK = BUILD / "rel-pack"
WIICOMPILED = ROOT / "build" / "deps" / "Wiicompiled"
DOTNET = ROOT / "build" / "tools" / "dotnet" / "dotnet.exe"
TRANSLATOR = WIICOMPILED / "translator" / "src" / "Translator.Cli" / "bin" / "Release" / "net8.0" / "Translator.Cli.dll"
NATIVE_SRC = ROOT / "native" / "src"


def run(cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    t = time.time()
    subprocess.run([str(c) for c in cmd], check=True, **kw)
    print(f"  ({time.time() - t:.1f} s)", flush=True)


def translator(*args):
    env = dict(os.environ, DOTNET_ROOT=str(DOTNET.parent), DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    run([DOTNET, TRANSLATOR, *args], env=env, cwd=TRANSLATION)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-translate", action="store_true")
    ap.add_argument("--config", default="RelWithDebInfo")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 8)
    a = ap.parse_args()

    if not a.skip_translate:
        run([sys.executable, "-I", ROOT / "tools" / "mp5_rel_pack.py", "--out", REL_PACK])
        run([sys.executable, "-I", ROOT / "tools" / "wiicompiled_project.py", "--out", TRANSLATION,
             "--rel-pack", REL_PACK, "--natives", NATIVE_SRC])
        game = TRANSLATION / "game"
        translator("translate-recursive", "0x80003154", "--project", "project.yml",
                   "--outdir", game / "functions", "--output-metadata", game / "generated" / "base_translation_output.json")
        translator("generate-data-init", "--project", "project.yml")
        translator("emit-build-shards", "--project", "project.yml",
                   "--base-metadata", game / "generated" / "base_translation_output.json",
                   "--base-functions-dir", game / "functions",
                   "--native-source-dir", NATIVE_SRC, "--out", game / "build_shards")

    run(["cmake", "-S", ROOT / "native", "-B", RUNTIME_BUILD, "-G", "Ninja", f"-DCMAKE_BUILD_TYPE={a.config}",
         "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
         f"-DWIICOMPILED_DIR={WIICOMPILED.as_posix()}", f"-DTRANSLATED_GAME_DIR={(TRANSLATION / 'game').as_posix()}",
         f"-DREL_PACK_DIR={REL_PACK.as_posix()}"])
    run(["cmake", "--build", RUNTIME_BUILD, "-j", str(a.j)])
    # The DLLs the program loads: Dawn (and the DXC compiler it loads for D3D12), SDL3, libpng, zlib.
    import shutil
    for dll in ["dawn_prebuilt-src/bin/webgpu_dawn.dll", "dawn_prebuilt-src/bin/dxcompiler.dll",
                "dawn_prebuilt-src/bin/dxil.dll", "sdl-build/SDL3.dll", "png-build/libpng16.dll",
                "zlib-build/libzlib1.dll"]:
        source = RUNTIME_BUILD / "_deps" / dll
        if source.exists():
            shutil.copy2(source, RUNTIME_BUILD / source.name)
    print(f"built {RUNTIME_BUILD / 'mp5-native.exe'}")


if __name__ == "__main__":
    main()
