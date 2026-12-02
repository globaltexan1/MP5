# Mario Party 5 PC

A native Windows version of **Mario Party 5** (GameCube, USA). No emulator: the game's own
PowerPC code is translated to C++ and built for your PC, from **your own disc**, on your PC.

**No game is included here.** You need your own Mario Party 5 (USA, `GP5E01`) disc image
(`.iso` or `.gcm`). Nothing from the game is in this repository or in the releases.

## Play

1. Download the newest `MarioParty5-PC-<version>.zip` from
   [Releases](https://github.com/globaltexan1/MP5/releases/latest) and extract it anywhere.
2. Open **`Mario Party 5.exe`** and choose your disc image.
3. The game's files are copied into the folder (`game-data/`) and the game is built there. This
   takes a few minutes (about 2 on a recent 8-core PC). After that the disc image is no longer
   needed.

Everything stays in that folder, so it is portable: your saves and settings are in `user/`.

- **Settings:** F1 (or Z + Start on a controller) opens PC Settings in the game: display,
  widescreen 16:9, resolution, frame rate up to 240, controls, save states, online play,
  updates. The game starts full screen and otherwise as the original game; change what you like.
- **Updates:** the game checks this page's newest release when it starts (and from
  PC Settings > Updates). A new version downloads, the game closes, updates its folder, builds
  itself again and starts. Your saves and settings in `user/` are never touched.
- **Online:** PC Settings > Online, 2 to 4 players.

Needs Windows 10/11 x64, a CPU with AVX2 (most since 2013), and a GPU with Direct3D 12 or
Vulkan (Direct3D 11 also works). Windows SmartScreen may warn the first time, as the exe is not
signed: "More info" > "Run anyway".

## How it works

| Part | What it does |
|---|---|
| [WiiCompiled](https://github.com/patchzyy/Wiicompiled)'s translator | translates `main.dol` and the 127 RELs (packed at fixed homes) to C++ |
| `native/` | the runtime: the GameCube hardware and OS, adapted from HMMMGC (GPL-3.0), plus native replacements of the game's SDK and our PC features |
| [aurora](https://github.com/patchzyy/aurora-wiicompiled) (WiiCompiled's, from [encounter/aurora](https://github.com/encounter/aurora)) | graphics (WebGPU via Dawn: D3D12 / Vulkan / D3D11), controllers, memory card |
| [Mario Party 5 decomp](https://github.com/mariopartyrd/marioparty5) | function names and boundaries (`lib/marioparty5`, CC0) |
| `tools/build_kit/` | the build kit in each release: translates, compiles (clang) and links the game in the player's folder |
| `server/lobby/` | the online lobby (a Cloudflare Worker) |

Plans and notes: [docs/NATIVE_PLAN.md](docs/NATIVE_PLAN.md), [docs/NETPLAY_PLAN.md](docs/NETPLAY_PLAN.md),
[docs/RELEASE_PLAN.md](docs/RELEASE_PLAN.md).

## Building from source (developers)

Windows, with Git, Python 3, CMake, Ninja, an LLVM-MinGW clang 22 on PATH, and the .NET 8 SDK
in `build/tools/dotnet`.

```sh
git clone --recurse-submodules https://github.com/globaltexan1/MP5.git && cd MP5
# WiiCompiled at the tested commit, with our patches
git clone --recurse-submodules https://github.com/patchzyy/Wiicompiled.git build/deps/Wiicompiled
git -C build/deps/Wiicompiled checkout 8ad99be && git -C build/deps/Wiicompiled submodule update
git -C build/deps/Wiicompiled apply "$PWD"/patches/wiicompiled/*.patch
git -C build/deps/Wiicompiled/aurora-main apply "$PWD"/patches/aurora/*.patch
build/tools/dotnet/dotnet.exe build -c Release build/deps/Wiicompiled/translator/src/Translator.Cli
# your disc, extracted (sys/ and files/) to extracted/Mario-Party-5, then:
python tools/build_native.py            # -> build/native/runtime/mp5-native.exe
python tools/package_release.py         # -> build/release/MarioParty5-PC-<version>.zip
```

`extracted/`, `build/` and `user/` hold the game's data and what is made from it: they are
ignored and must never be committed or shared.

## License

GPL-3.0 (see [LICENSE](LICENSE)); the runtime comes from HMMMGC and uses WiiCompiled (both
GPL-3.0). Each release's `LICENSES/` folder holds the licenses of what it ships (LLVM-MinGW,
Python, .NET, WiiCompiled, the decomp's symbols). Mario Party 5 is © Nintendo / Hudson Soft;
this project is not affiliated with them.
