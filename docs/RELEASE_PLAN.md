# Mario Party 5 PC: GitHub release plan

Started 2026-12-02. User's words: a portable build where "when click the exe it asks you for the
rom and will build the game inside the folder ... and will no longer require the rom", and "whenever
an update is pushed, it should automatically overwrite or add to the portable folder so that nothing
new is needed to download from anywhere else". No separate launcher program.

## Rules (from the project; do not change without the user)
- Nothing from the game is ever in the repo or a release: no disc files, no translated code, no
  data blobs, no tables derived from the disc (`rel_homes.inc`), no textures from the game.
  The player's own disc makes all of that on their PC, in their portable folder.
- Portable: everything in the folder (`user/` for saves and settings, never AppData).
- UI in the game window (MP5's own style, mockup first), no external launcher.
- DolRecomp code (bans AI code) is not part of this build at all; the native build uses
  WiiCompiled (translator + guest ABI), the HMMMGC-derived runtime (GPL-3.0) and aurora (MIT).
  License check of each before the repo goes public; the project is then GPL-3.0.
- Commits/pushes only when the user says so. The repo is public (user, 2026-12-02):
  https://github.com/globaltexan1/MP5, its own history in `github/MP5` (this folder's git is the
  ModernGekko template's clone and is not published). `python -I tools/publish_repo.py` copies
  the published parts there and checks them; commit and push from github/MP5.

## What the player gets (release zip, no game content)
Made by `python tools/package_release.py` from the developer build (which must be current):
`build/release/Mario Party 5/` and `build/release/MarioParty5-PC-<version>.zip`.

```
Mario Party 5/
  Mario Party 5.exe        mp5-setup (runtime + no game, debug info stripped): select disc, build
  *.dll                    SDL3, Dawn (webgpu_dawn, dxcompiler, dxil), libpng, zlib
  README.txt, LICENSES/
  build-kit/
    build.cmd              run hidden by the setup screen: build.cmd "<the exe to replace>"
    kit/                   build_game.py (driver), mp5_rel_pack.py, wiicompiled_project.py,
                           recipe.json (compile/link commands taken from the dev build's ninja file)
    python/                the toolchain's relocatable Python 3.12, trimmed (18 MB)
    dotnet/                .NET 8 runtime only (host + Microsoft.NETCore.App, 71 MB)
    translator/            WiiCompiled's translator (framework-dependent, uses dotnet/)
    llvm/                  clang 22 + lld + MinGW sysroot, x86-64 only (314 MB unpacked)
    lib/                   libmp5_runtime.a + aurora, SDL, zstd, imgui ... (debug info stripped)
    src/ include/ game/    native/src (the translator reads its natives), guest ABI headers,
                           rel_homes.cpp
    symbols/               the decomp's symbols.txt files (CC0): function names for the translator
```
The packager refuses to finish if game data is in the folder: disc file types, a `game-data`,
`user`, `update`, `translation` or `rel-pack` folder, or 48-byte pieces of main.dol's code in
the exe or the libraries (the check finds 24 of 24 in the dev game exe, 0 in the release).

## Default settings of the release (user, 2026-12-02)
Full screen; everything else as the game itself: resolution 1x (640x528), 60 frames (not "match
monitor"), anisotropy 1x, MSAA off, the TV deflicker filter on ("Sharp picture" off), widescreen
off, HD textures off. Each player sets the rest in PC Settings. The defaults are in
`native/src/settings.h`; a player's `user/pc_settings.ini` holds every setting once written and
an update never touches `user/`, so what a player chose stays through every update.

## First run (clicking the exe)
1. The exe finds no game in the folder: it opens the setup screen in the game window.
2. "Select your Mario Party 5 disc" (file picker; .iso / .gcm / .rvz if we add a reader).
   It checks the disc is GP5E01 (USA) by hash, and says so if not.
3. It copies out, into `game-data/` in the folder:
   - the disc's files the game reads while playing (models, sound, text, movies), and
   - the game's code (main.dol, the RELs) for the translator.
   After this the disc image is never needed again (also not for updates).
4. It translates the code (translator) and packs the RELs, then compiles the translated code with
   the bundled clang (all CPU cores, progress bar in the window) and links it with the runtime
   library into `Mario Party 5.exe`. The running exe renames itself out of the way first
   (Windows allows renaming a running exe), writes the new one, starts it and exits.
5. The new exe finds the game in itself and starts it. Estimated 5-10 minutes on the user's PC;
   to be measured.

## Why link in the folder instead of a game DLL (decided 2026-12-02)
The translated code reads the runtime's memory tables on every guest memory access
(`MemoryInline::g_fullPageBias` and others). Across an exe/DLL boundary on Windows every such access
would go through an import pointer (slower), and save states / rollback need the code at fixed
addresses. Linking one exe in the folder keeps today's speed and behaviour exactly. The boundary
measured on today's build: the game needs ~80 runtime symbols (memory access, PPC helpers, GX FIFO,
the function registry, new/delete); the runtime needs one game symbol (`InitializeDataSections`)
plus the REL table (`rel_homes`, generated from the disc, so it moves to the game side).

## Updates tab and automatic updates (user, 2026-12-02)
User: a new Updates tab; "it will check for updates as soon as launch the game, and you can also
check for updates for yourself in that tab. If there's an update, it will automatically exit the
game and update the game folder."
- New tab in PC Settings, between Saves and Quit Game: this copy's version, last check, newest
  version on GitHub, "What's new" (the release notes), "Check for updates", "Check at launch" (On).
- At launch: checked in the background (GitHub Releases API, no account). If there is an update,
  the game closes itself and updates at once, before you play.
- "Check for updates" in the tab: when one is found the game closes and updates the same way.
- Never during an online match: it waits until the match ends (all players need one version).
- Updating screen (in the window, MP5 style): download, replace files (never `user/` or
  `game-data/`), relink or rebuild as needed, start the game again. If anything fails, the old
  files are put back and the game starts as it was.
- Mockups shown to the user 2026-12-02: first launch (select disc), building, Updates tab,
  updating. Waiting for the user's OK on them.

## Updates (automatic, everything from the GitHub release)
- At start (and in PC Settings > Updates) the game asks GitHub Releases for the newest version.
  Online, all players must run the same version: the lobby shows who is behind.
- An update downloads one zip of our files and overwrites/adds them in the folder: new runtime
  library, DLLs, translator, natives list. Never touches `user/` or `game-data/`.
- Then, per `version.json`:
  - runtime only changed (most updates: netplay, menus, fixes): relink only (~seconds to a minute);
  - natives list or translator changed: translate again from `game-data/` and recompile what
    changed (minutes);
  - nothing in the game build changed (only DLLs or text): nothing to rebuild.
- If `game-data/` is missing or damaged, the game asks for the disc again; nothing else is lost.

## Steps
1. Split the build: runtime as a static library + the game side (translated code, data blobs,
   REL table) compiled and linked separately; a stub game for the setup exe. Same exe as today
   for us. **Done 2026-12-02:** `native/CMakeLists.txt` builds `libmp5_runtime.a` (all of
   native/src, linked whole: `-Wl,--whole-archive`, CMake's WHOLE_ARCHIVE writes `--push-state`
   which MinGW lld rejects) and two exes: `mp5-native` (+ `native/game/rel_homes.cpp` + the
   translated game, as before) and `mp5-setup` (+ `native/game/no_game.cpp`: empty REL table,
   empty `InitializeDataSections`, `MP5_GAME_LINKED = false`; 76 MB, no disc strings in it, shows
   "not built yet" and exits). The REL table moved out of the runtime (`os/rel_homes.h`).
   Checked: 2 players, 40 ms lag, rollback on: identical 2998 frames; 127 RELs found.
2. Setup screen (mockup for the user first) and the disc reader / extractor in the runtime.
   **Done 2026-12-02** (mockups approved, then built): `native/src/setup/setup_screen.cpp`
   draws Welcome (select disc image / folder / quit), Building the game (disc checked, files
   copied with a bar, building) and Updating (downloaded, files replaced, building) with
   `pc_settings_menu::draw_status_screen`; failures show the reason + Try again / Quit.
   The disc's files go to `game-data/disc` (staged in `disc.part`, checked "GP5E01", read back);
   `mp5-native` with no `--disc` reads that folder. Updates tab in PC Settings (version, last
   checked, newest on GitHub, what's new, update now, check now, check at launch) and
   `native/src/update/` (WinHTTP, GitHub `releases/latest`, first `.zip` asset → `update/`).
   A READY download restarts the game with `--apply-update` (never during an online match);
   `tar.exe` unpacks it, replaced files go to `update/old` (removed by the next start, with
   retries while the old exe closes), `user/`, `game-data/`, `update/` are never touched.
   Tested in `build/portable-test` (the setup exe named "Mario Party 5.exe"): welcome, copy
   (953 MB, identical), no-kit failure, a stand-in build (`MP5_SETUP_BUILD_COMMAND`, a .cmd that
   writes progress and swaps the exe) → the game starts from game-data; Updates tab not set up /
   live 404 ("No release yet", octocat/Hello-World); apply of a hand-made zip (README replaced,
   new file added, the zip's user/ file skipped) → rebuilt → game started. Netplay 2 players:
   identical 2998 frames. Test hooks: `MP5_SETUP_DISC` (skips the picker),
   `MP5_SETUP_BUILD_COMMAND`, `MP5_UPDATE_REPO` (owner/name; `version::REPOSITORY` is empty
   until the repo exists).
   **The build kit's contract (step 3-4):** `build-kit/build.cmd`, run hidden from the folder,
   writes `progress <0..1> <text>` lines to `build/progress.txt`, exits 0 on success, and has
   replaced `Mario Party 5.exe` with the game-linked exe (move the running one to `update/old`
   first). Its output goes to `build/build.log`.
3. The build driver: `tools/build_kit/build_game.py`, run by `build-kit/build.cmd "<exe>"` with
   the kit's own Python. **Done 2026-12-02.** Packs the RELs (the disc's files/dll minus the 7
   empty stubs), writes the translator project, translates (reusing the shipped frozen shard
   boundaries), compiles on all cores but one (biggest first) and links with the recipe, strips
   the debug info with llvm-strip, moves the running exe to update/old and puts the game in its
   place, then deletes build/work (the translated code; each update rebuilds). Progress lines
   to build/progress.txt, everything else to build/build.log.
4. Package: `tools/package_release.py`. **Done 2026-12-02.** 483 MB unpacked, zip 143 MB.
   The recipe comes from `ninja -t commands mp5-native.exe` and the build.ninja link statement,
   with placeholders (@KIT@ @GAME@ @RELPACK@ @SOURCE@ @OUT@ @OBJECTS@) and the dev build's object
   order; it refuses drive paths of this PC.
   **Why the kit's exe is the tested exe (each one cost a rebuild to find):**
   - the translator's `base_common_shard_map.json` (72 function start addresses) is shipped:
     a fresh translation packs different shards, so a different link;
   - the game objects are linked in the dev build's order (`object_order`);
   - `-g` stays in the compile: clang's code differs without it in a few functions (4 here);
     the debug info goes after the link (llvm-strip, as done to the dev exe to compare).
   Result: .text, .rdata, .data, .pdata, .tls, .rsrc, .reloc byte-identical to the dev exe
   stripped the same way; only .buildid and the PE time stamp differ.
5. Clean-folder test. **Done 2026-12-02 on this PC** (`build/clean-test`, PATH cut to Windows'
   own folders): release folder + disc → copy (953 MB) → kit build 101-147 s (translate ~36 s,
   compile ~60 s on 23 threads, link <1 s) → the game starts full screen 2560x1440, drawn at
   640x528, 60 fps, title screen. An update (zip with a README and a user/pc_settings.ini)
   applied with the real kit: README replaced, the player's pc_settings.ini byte-identical
   (windowed, 3x, 16:9, 120 fps kept), the game started with it. Netplay: identical 2998
   frames. Still to do: a second PC (another CPU; the build is x86-64-v3, AVX2).
6. GitHub. **Done 2026-12-02:** public repo globaltexan1/MP5, release v0.1.0 with the zip;
   `version::REPOSITORY` points there. No CI: a release needs the developer build (its ninja
   file and the translator's shard map come from a build of the player's own kind), so releases
   are made on this PC.

## Publishing an update (each time the user asks for one)
Players get an update only from a new **release**; pushing code alone changes nothing for them.
1. Raise `version::TEXT` in `native/src/version.h` (e.g. 0.1.1); the tag is `v<that>`.
2. `python tools/build_native.py` (full, so the shard map and recipe match), test as usual.
3. `python tools/package_release.py` -> `build/release/MarioParty5-PC-<version>.zip`.
4. `python -I tools/publish_repo.py`, then in `github/MP5`: `git add -A -- . ":!lib"`,
   commit, `git push`.
5. `gh release create v<version> build/release/MarioParty5-PC-<version>.zip --repo
   globaltexan1/MP5 --title ... --notes ...` (the notes show in PC Settings > Updates).
6. Clean up this PC (user, 2026-12-02: no extra copies of updates kept): package_release.py
   already keeps only the newest zip in build/release and deletes the unpacked folder; delete any
   test installs made for this update (build/*-test folders such as portable-test, clean-test,
   github-test, job-test, each 1-2 GB) once the release is published.
Every player's game sees it at its next start (or "Check for updates"), downloads the zip,
closes, replaces its files (never user/ or game-data/), rebuilds with the new kit and starts.
It deletes the downloaded zip and update/new after replacing, and empties update/old at the
next start, so a player's folder holds one copy of the game.

## Open questions
- Disc formats to accept: .iso/.gcm first; .rvz needs a decoder (zstd/lzma) in the runtime.
- Release zip size: LLVM-MinGW is a few hundred MB; trim to clang + lld + needed headers.
- Signing / SmartScreen: an unsigned exe from GitHub gets a Windows warning the first time.
