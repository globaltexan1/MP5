# Mario Party 5 — native runtime

Runs Mario Party 5 (GP5E01) without Dolphin: the game's PowerPC code (main.dol and all 127
RELs) is translated to C++ by WiiCompiled's translator and linked with this runtime, which
provides what the console did (memory, hardware registers, OS interrupts and threads, disc,
video, audio, controllers, memory card), drawing through aurora. Plan and status:
`docs/NATIVE_PLAN.md`.

## Build

```
python tools/build_native.py            # translate + build (build/native/)
build/native/runtime/mp5-native.exe --disc extracted/Mario-Party-5 --symbols lib/marioparty5/config/GP5E01_00/symbols.txt
```

Needs the .NET 8 SDK (`build/tools/dotnet`), `build/deps/Wiicompiled` with `patches/wiicompiled`
applied, clang (LLVM-MinGW), cmake and ninja. All runtime data goes in `user/` next to the
program (or `--user-folder`), never in the system's data folders.

## MP5-specific parts

- `os/rel_link.*` — native `OSLink`/`OSUnlink`: every REL lives at a fixed home from
  `0x81810000` (`tools/mp5_rel_pack.py` pre-links them and writes `rel_homes.inc`).
- `guest_memory.*` — the runtime memory after MEM1 is 17 MiB (tables + REL homes).
- Native addresses: `tools/remap_native_addresses.py` moved every `PPC_NATIVE_OVERRIDE` from
  Harvest Moon's addresses to MP5's by SDK name; OS scheduler variables in `os/guest_os.cpp`
  are MP5's (`RunQueue`, `RunQueueBits`, `OSExceptionTable`, ...).

## Provenance and licence

This runtime started as a copy of the GameCube runtime of **HMMMGC** (Harvest Moon: Magical
Melody, https://github.com/RodoLy/HMMMGC, `runtime/src` at `2734df6`), GPL-3.0, whose licence is
in `LICENSE` here. Harvest Moon-specific parts (farm grid, camera, mods, launcher, touch input,
options menu) were removed and the rest adapted to MP5. It builds on **WiiCompiled**
(https://github.com/patchzyy/Wiicompiled, GPL-3.0: translator and guest ABI headers) and
**aurora** (https://github.com/encounter/aurora, MIT). The MP5 decompilation
(mariopartyrd/marioparty5, CC0) supplies symbols and the SDK's structure layouts. This
directory is GPL-3.0.
