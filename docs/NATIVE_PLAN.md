# Mario Party 5 PC: plan to run natively, away from Dolphin

Written 2026-11-29, revised the same day after going through every GameCube
and Wii entry on recomplauncher.com. Local only; nothing here is committed.

## Where we are

The game's code (DOL + 127 RELs) runs as native x86-64 code from DolRecomp.
Dolphin (inside ModernGekko) still provides GX graphics, DSP audio, OS timing
and interrupts, input, the window, netplay and save states.

Game-thread profile on the board (LTO module, 2026-11-29):

| Share | What |
|---|---|
| ~66% | Recompiled game code |
| ~5% | GX FIFO writes, emulated byte by byte |
| ~5% | Runtime address lookups and hooks (REL translation, SMC checks, mods) |
| ~4% | Dispatcher loop |
| ~9% | Idle |

Dolphin's video thread has not been profiled yet.

## Facts about MP5 that shape the plan

- **The engine is decompiled.** In `lib/marioparty5`, `game/` (the Hudson
  engine: processes, heap, HSF models, sprites, windows, data loading) is 83
  Matching + 3 Equivalent of 87 files. Boards and minigames are not: 39 of 547
  REL files. A full decomp port (like the MP4/MP6 ports) is years away, but the
  engine source tells us exactly what each hot function does.
- **Audio uses the AX DSP microcode.** MP5 has no `AX*` library functions;
  MusyX (`sal*`, `hw*`, `snd*`, 166 functions) drives the DSP directly. Dolphin's
  ucode table puts MP5 (CRC `0xe2136399`) on the **AX** ucode, so a native AX
  ucode for GameCube covers MP5.
- **SDK surface** the game calls: GX 175, OS 88, DVD 37, CARD 24, AR/ARQ 18,
  VI 14, PAD 13, DSP 10, plus 33 paired-single math functions (`PSMTX*`, `PSVEC*`).
- MP5 creates OS threads (`OSCreateThread`), unlike Harvest Moon (see below).

## Survey of the GameCube and Wii recomp catalog

recomplauncher.com lists **57 GameCube and 45 Wii** entries (data from
`pc-catalog-web.json`, READMEs read 2026-11-29). By stack:

| Stack | Entries | Notes |
|---|---:|---|
| **WiiCompiled** (patchzyy, GPL-3, 1,500★) translator + runtime + Aurora | 27 | The largest ecosystem. Includes GameCube games (Scooby-Doo ×2, Harvest Moon). |
| Decomp source ports on Aurora | 17 | Dusklight (TP), Animal Crossing, Melee, Strikers, **Mario Party 4** ×2, **Mario Party 6**, Paper Mario TTYD… |
| DolRecomp + ModernGekko (our stack) | 13 | WWE, MOH Frontline, F-Zero GX, Soulcalibur II, Wario World… |
| DolRecomp + GXRuntime | 3 | Eternal Darkness, Skies of Arcadia (migrating), Strikers demo |
| Other/own runtimes, unknown | ~40 | Wii Party (own runtime), Kirby Air Ride, GekkoAOT, Rust ports, many early WIPs |

The projects that matter most for us:

| Project | Why it matters |
|---|---|
| **RodoLy/HMMMGC** (Harvest Moon: Magical Melody, GPL-3) | **The exact move we want to make.** It began on ModernGekko and moved to WiiCompiled's translator + its own native GameCube runtime + Aurora. Its `docs/NATIVE_RUNTIME.md` lists, per SDK library, what the game calls and what WiiCompiled already replaces (GX 62/75 done, OS 19/65, VI 10/11…). It added the GameCube-only parts WiiCompiled lacks: CARD (`.gci` folders), AR/ARQ, EXI, SI, the GameCube AX parameter-block layout, 70 GX functions as natives into Aurora, and gather-pipe vertices batched into Aurora primitives. |
| **patchzyy/Wiicompiled** (Mario Kart Wii) | Translator in C# with IR/SSA, register residency, leaf inlining and interprocedural ABI analysis: the code-quality work I had planned for DolRecomp, already done. Runtime HLEs the SDK (GX→Aurora, OS threads on fibers, DVD, PAD, AX). **Builds with LLVM-MinGW, our toolchain** (MSVC not needed). Frame interpolation, F10 settings bar. Accepts AI-assisted code if the author can explain it. |
| **iirg4x/mp6-native-port** "Starlit Party" (MP6 decomp port, no licence: read only) | Same Hudson engine as MP5. Natively: HuPrc scheduler on coroutines, HSF deserializer, msm audio, decode-ahead loading. Uncapped ~1,400 fps with logic at 60. Its `NATIVE_MODERNIZATION.md` ranks engine fixes with measurements (heap allocator index: board start 608 → 26 ms; decompression on worker threads; music streamed instead of decoded up front; precise tick sleep). These apply to MP5's identical engine. |
| **zeranemesis/Marioparty4** "Party Board" fork (no licence: read only) | MP4 with 60–240 fps interpolation, adaptive widescreen HUD up to 48:9, **online for 2–4 players** (LAN, rooms, relay, full disc check). The model for MP5 online. |
| **mariopartyrd/partyboard** (MP4 port, **CC0**) | The upstream of the above. CC0, so its port layer (`src/port/`: OS, AR/ARQ, DVD, audio, settings UI) and `src/msm/` can be reused freely. |
| griches/EternalDarknessRecomp (DolRecomp + GXRuntime) | Proves the DolRecomp + GXRuntime + Aurora path on Windows (via clang-cl). |
| arelkair/wiiparty-recomp | A party game with 115 RELs at 60 fps on ~1.5 threads, own runtime. Reference for REL handling and minigame test coverage. |

## The choice of base

Two candidate bases for leaving Dolphin:

| | WiiCompiled (+ HMMMGC's GameCube layer) | GXRuntime (+ Eternal Darkness's host layer) |
|---|---|---|
| Recompiler | Its own translator (better code: register residency, inlining) | DolRecomp (keeps our patches and REL work) |
| Toolchain | LLVM-MinGW ✔ | clang-cl + Windows SDK (we have neither) |
| GameCube support | Via HMMMGC (CARD, ARAM, EXI, SI, GC AX) | Native target |
| Graphics | SDK GX calls → Aurora directly | gxcore decodes the FIFO, then Aurora |
| RELs | Parses RELs; MP5's 127 heap-loaded RELs untested | Untested; our ModernGekko REL work is DolRecomp-based |
| Maturity | 27 shipped projects, MKWii at 60 fps + interpolation | 3 projects; README still lists ~11 fps for Strikers |

**Recommendation: WiiCompiled + HMMMGC's layer is the front-runner**, decided
by a short spike (Phase 1) rather than on paper. The biggest unknown on either
side is MP5's 127 RELs.

## The plan

The current ModernGekko build stays the playable build and the reference
(frame hashes, RAM diffs) until the native build passes the same tests.

### Phase 0: measurement and tests (carries over to any base)
- Profile Dolphin's video and audio threads, not just the game thread.
- Save states and scripted runs for: board turn, 3–4 minigame types, menus, a
  cutscene, a full short party.
- Automatic frame-hash and RAM comparison against the reference build.

### Phase 1: spike to pick the base (a few days)
1. Run WiiCompiled's translator on MP5's `main.dol` with our symbols as the
   `function_map`; then on two RELs. Record what fails.
2. Check how its runtime loads RELs (`OSLink`) and whether code translated for
   a REL can run at the heap address MP5 picks at runtime.
3. Build its runtime + Aurora with our LLVM-MinGW.
4. Count MP5's SDK calls against WiiCompiled's natives, as HMMMGC did with
   `find_library_entry_points.py`.
5. Decide WiiCompiled or GXRuntime; write the decision here.

#### Phase 1 results (2026-11-29)

| Check | Result |
|---|---|
| Translator build | WiiCompiled `8ad99be` + HMMMGC's `skip-calls-below-main-memory` patch (`patches/wiicompiled/0001-…`), .NET 8 SDK portable in `build/tools/dotnet` |
| `main.dol` | **All 6,161 functions translated in 6.4 s** with our 6,083 symbols as the function map. 18 functions hold instructions it can't translate, all low-level OS/TRK code (L2 cache, exception vectors, debugger, `mfspr` of HID/WPAR), which a native runtime replaces anyway. Output keeps registers in locals and reads memory through a flat mapping (no lookups). |
| RELs | WiiCompiled links **one REL at a fixed address at build time** (no runtime `OSLink`). MP5's 127 RELs total 12.9 MB with BSS and import only from the DOL and themselves, so each gets a **fixed home** from `0x81800000` (RAM window widened to 40 MB). `m505Dll` at `0x81800000` translated cleanly: 21 functions, 507 direct calls into the DOL resolved at build time. |
| SDK natives already written (WiiCompiled + HMMMGC, by name) | GX 118/156, VI 12/14, CARD 14/24, AI 6/15, PAD 5/13, OS 19/87, DVD 8/36, DSP 3/9; none yet for AR/ARQ, PSMTX/PSVEC. `tools/sdk_native_coverage.py -v` lists the missing ones. |
| Whole game | **DOL + all 127 RELs: 21,295 functions in 23 s**, none unsupported in any REL. `tools/mp5_rel_pack.py` pre-links every REL at its home (`0x81810000`–`0x82880000`, 16.5 MB) into one synthetic REL the translator loads as-is, so **no translator patch is needed**; `build/rel-pack/homes.json` is the table for the runtime's `OSLink`. RAM window 48 MB. Data initializer: 18.3 MB embedded. |
| Aurora on LLVM-MinGW | **Builds: 740 steps, 0 errors** (prebuilt Dawn package, vendored SDL3; DVD/CARD/THP/RmlUi off as WiiCompiled does). `build/aurora-test`. |

**Decision: WiiCompiled + HMMMGC's GameCube layer.** REL plan: translate every
REL at its home; a native `OSLink`/`OSUnlink` places the REL's sections and BSS
at the home instead of the heap buffer the game gave it (re-initialising data
from the relocated image on each load) and fills the module header with home
addresses, so the game's own overlay code keeps working. The REL pack makes a translator patch unnecessary.

### Phase 2: native bring-up
Order follows HMMMGC's: boot to the frame loop headless → graphics through
Aurora → input → audio → saves.
1. Hardware models for boot (PI, VI, DSP mailboxes, DVD, EXI, SI), logging the
   first access to each register to show what's missing.
2. OS: interrupts at the points the game re-enables them; threads on fibers
   (MP5 does create threads).
3. RELs: all 127 translated ahead of time, linked at load to the address the
   game chooses.
4. GX: the game's GX calls as natives into Aurora; gather-pipe vertices
   batched per primitive.
5. Audio: GameCube AX ucode natively (HMMMGC's layout, after Dolphin's AX HLE),
   streamed through SDL.
6. CARD as a `.gci` folder in `user/`; PAD through SDL3.

Done when MP5 plays a full party with no Dolphin code, and the scene tests match
the reference build.

### Phase 3: bring our features across
PC Settings menu (Aurora has ImGui and RmlUi built in; keep MP5's look), widescreen
and the HUD code, Gecko codes, save states, first-run setup from the disc,
portable `user/`.

### Phase 4: native engine work (MP6 port's lessons, done on MP5's engine)
Native overrides of hot engine and SDK functions, written from the decomp
source and checked against the original:
- Heap allocator free-block index (same addresses, no walk).
- Decompression on worker threads as soon as data is read.
- Music streamed instead of decoded whole; sound pools held in memory.
- `PSMTX*`/`PSVEC*` natively; precise tick sleep instead of spinning.
- Frame interpolation at 120/144 Hz (render-level, as WiiCompiled, MP4 and MP6 do).

### Phase 5: online
Our own lockstep input sync on MP5's pad read, after Party Board's model
(LAN, rooms, relay, full disc check). Dolphin netplay is gone after Phase 2,
so online is missing between Phase 2 and Phase 5 unless the ModernGekko build
is kept for online play in the meantime.

## Licences and reuse

- WiiCompiled, HMMMGC, GXRuntime, DolRecomp, Dolphin: GPL-3 (or compatible).
  We can use and modify their code; the MP5 package stays GPL-3.
- Aurora: MIT. partyboard and the MP5/MP6 decomps: CC0.
- mp6-native-port and the Marioparty4 fork have **no licence**: ideas and
  measurements only, no code.
- Upstream AI rules: DolRecomp bans AI-generated code (local patches only);
  WiiCompiled accepts AI-assisted PRs whose author can explain every line.
