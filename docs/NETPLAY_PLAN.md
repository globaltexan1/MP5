# Mario Party 5 PC: online play plan

Living plan for online multiplayer in the native build (`native/`). Read it at the start of every
netplay session, do one milestone task, and add to the log at the bottom.

## Goal
Friends and family play MP5 online across the country, 2 players first, then up to 4. A remote
player is just another controller: every PC runs the whole game and only controller inputs travel
("the Slippi way"). Background and sources: collected notes (not in the repo)
(the user's source pack) and the user's `CLAUDE.template.md`.

## Approach (agreed with the user 2026-12-01; change only after asking)
- **Model:** input-sync **lockstep** with a small input delay (2-5 frames, picked from the ping).
  Rollback (GekkoNet) only later and only if lockstep feels laggy in real play.
- **Players:** host = port 1, remotes = ports 2-4. The host sends its memory card and date; all PCs
  boot or resync from the same state.
- **Transport, in stages:** 1) two copies on one PC, 2) LAN / direct IP, 3) relay fallback,
  4) room codes + NAT hole punching. Library candidates: ENet (UDP), libjuice (ICE). Ask the user
  before downloading anything, opening ports, or running any public server.
- **UI:** an in-game Online menu, mocked up and approved first. Until then `--host` / `--join`.
- **The game keeps changing.** The user keeps playtesting and we keep fixing the game between
  netplay steps. Netplay compares a build id in its handshake, so a fix only means everyone updates.
  Keep netplay code separate (`native/src/netplay/`) and game-agnostic where cheap, so later Mario
  Party recomps can share it.

## Milestones
1. **Virtual clock** - the game's time (time base, decrementer, VI fields, disc, audio DMA) moves
   only with the game's own progress, never with the PC's clock; real time only paces it.
2. **Record / replay + per-frame RAM hash** - same inputs, same hashes every frame; a tool finds
   the first frame and address where two runs differ.
3. **Netplay-safe mode** - locks or syncs everything that changes game logic: fast board movement,
   fast-forward, save states, unlock-all, the PC menu's pause, the date, the memory card.
4. **Two copies on one PC** - lockstep over localhost.
5. **Two PCs on a LAN** - handshake: build id, disc hash, game-logic settings.
6. **Internet** - direct IP, then relay, then room codes + hole punching.
7. **Online menu** (mockup first), then 4 players, then rollback if needed.

## Determinism rules
1. Nothing the game logic reads may come from the wall clock, host timing or host randomness.
2. Same build for every player (`-ffp-contract=off`, no fast-math: already in CMakeLists.txt).
3. No host pointers in game memory.
4. Every player's game memory starts identical (same card, same date, same boot or a state sent by
   the host).
5. Network packets are applied on the game thread, between frames.
6. Never edit the hash tool, replay files or expected hashes to make a test pass.

## Where things are (found 2026-12-01)
- All guest time: `cpu_registers::time_base()` = `game_clock::elapsed_ticks()` + the boot date
  offset. Users: video_interface (fields), dsp_interface (audio DMA blocks, init), audio_interface
  (sample counter), dvd_interface (completion), decrementer, `OSGetTime` (frand seed when 0).
- Idle: `guest_os.cpp` `sleep_until_next_event` (no ready thread: sleeps until the next device
  event). Interrupt points: OSEnable/RestoreInterrupts natives, the idle loop, HuARDMACheck native.
- Input: the game reads pads once per frame (`HuPadRead`, main.c) through our `PADReadNative`
  (`input/pad_natives.cpp`, 0x8014CA3C): the single hook for remote players.
- Boot date: `console_boot.cpp` `seconds_since_2000()` (PC local time).
- Host-side writes into game memory to keep in mind: widescreen HUD tables and model scales
  (`graphics/widescreen.cpp`), fast board walk/climb timers (`game_fast_board.cpp`),
  `game_actions` (unlock all), texture natives (aurora IDs).

## Log
- 2026-12-01: plan written. Started milestone 1 (virtual clock) and the replay/hash tooling of
  milestone 2 needed to prove it.
- 2026-12-01: **milestone 1 done (opt-in), milestone 2 tooling done.**
  - Virtual clock: `MP5_VIRTUAL_CLOCK=1` (`game_clock.{h,cpp}`: `is_virtual`, `spend`, `idle`).
    Game time moves by `spend()` for game work that can notice time - time-base reads
    (`read_special_register` TBL, `PPC_Mftb`: 8 ticks), interrupt checks
    (`take_pending_interrupts`: 40 ticks), device register reads (`hardware_registers::read`:
    8 ticks; needed: `__OSInitAudioSystem` polls the DSP at boot) - and jumps to the next device
    event when idle (`sleep_until_next_event` -> `game_clock::idle`, which returns the real-time
    wait; pacing anchor re-set after >100 ms lag, menu pause, speed change, state load).
    `HuARDMACheck` native waits for the next event instead of yielding when virtual.
  - Tools: `netplay/replay.{h,cpp}` from `PADReadNative`: `MP5_INPUT_RECORD`, `MP5_INPUT_REPLAY`,
    `MP5_HASH_LOG` (frame, time base, XXH3 of 24 MiB main memory), `MP5_DUMP_FRAME`/`MP5_DUMP_FILE`,
    `MP5_EXIT_AFTER_FRAMES`; `MP5_FIXED_DATE` (console_boot). `tools/determinism_check.py`
    (fresh copy of build/native-user's card + settings per run, record run A, replay run B,
    compare; `--real-clock`, `--script`, `--dump-at N` lists differing addresses).
  - Results: boot + 1,200 frames identical; **9,000 frames (boot -> file select -> menu ->
    Party Mode setup -> Toy Dream board, script build/determinism_board.txt) identical**; control
    with the real clock differs at frame 1. Play with the virtual clock: board/attract 240 shown,
    game 59.9, 0 late (same as real clock); during boot/intro loading 159 "late" frame groups vs 3
    with the real clock (game ~55 both) - check smoothness there by eye later.
  - Not yet: the virtual clock is off by default (env only); minigames, save-state load and the
    PC menu under replay not tested; ARAM/aurora-side state not hashed (only main memory).
  - Next: milestone 3 (netplay-safe mode: lock fast board/fast-forward/save states/unlock/menu
    pause, host date + card), then milestone 4 (two copies on one PC, lockstep over localhost).
- 2026-12-01: **milestone 3 done (netplay-safe mode).**
  - Measured what local settings do to game memory (`determinism_check.py --b-set key=value`,
    `--dump-at N` + symbol lookup): **16:9 changes game memory from frame 1** (statusPos tables,
    statusWork, DrawObjData/DrawObjNum, hiliteMtx, totalPolyCnt..., masuDispCnt, heap) = draw-side
    bookkeeping, but inside game memory. Decision: aspect ratio is a host setting in a session.
    **Purely local (verified identical over 8,000 frames):** sharp picture, HD textures, MSAA,
    resolution scale, V-Sync, volume.
  - `netplay/session.{h,cpp}`: `Settings{widescreen, fast_board_movement, boot_date}`,
    `begin()` (virtual clock on via `game_clock::use_virtual()`, host settings override the
    player's, fresh copy of the card into `<user>/Netplay/Session/USA/Card A`, which aurora uses as
    its user path), `active()`, `folder()`. Test start: `mp5-native --session
    widescreen=1,fast_board=0,date=<s>` (until the network exists).
  - Locked in a session: fast-forward (aurora_host), save/load state (message "Not in online
    play"), Unlock everything; menu rows show "Set by the host (online)" (Aspect ratio, Fast board
    movement) or "Not in online play" (Fast-forward speed, Unlock, Save/Load state); Memory card row
    shows "Online session copy". Boot date = session date (console_boot).
  - Test: both runs `--session widescreen=1,fast_board=0,date=880000000`, run B's own settings
    widescreen=0, fast_board_movement=1, hd_textures=1 → **identical for 8,000 frames** (boot →
    board); each run used its session card copy.
  - Open for milestone 4: the PC Settings menu pauses the game thread; in a session that stalls
    every player (others should see "Player N is in the menu"). Session card writes are thrown
    away at the next session (decide later whether the host keeps the result).
  - Next: milestone 4 - two copies on one PC, lockstep over localhost. Needs a UDP library: ENet
    (ask the user before downloading) or plain Winsock UDP for localhost first.
- 2026-12-01: **milestone 4 done: two copies on one PC play one session over localhost.** User
  chose Windows' built-in sockets (Winsock, ws2_32) over ENet.
  - `netplay/netplay.{h,cpp}`: UDP, non-blocking. Handshake before boot: guest HELLO (build id =
    PE link stamp ^ image size, disc id) -> host refuses a different build/disc, else WELCOME
    (widescreen, fast board, date, player number, delay, card size) -> host's memory card in 1 KiB
    chunks, each acknowledged, empty chunk = end (guest unpacks to `<user>/Netplay/Received/USA/
    Card A`, then the session copies it) -> READY -> START (an INPUT also counts as START).
  - Lockstep in `PADReadNative` (`netplay::exchange`, before `replay::process_frame`): this PC's
    controller (port 1 locally) is scheduled for frame + delay (default 3); each INPUT packet
    repeats the last 8 frames; resend every 30 ms while waiting; never guess or skip. Every PC
    gives the game player p on port p (host 1, guest 2), ports 3-4 unplugged
    (PAD_ERR_NO_CONTROLLER), rumble mask = players. Rumble only for this PC's port
    (`local_controller_for_port`). Hash of main memory every 8 frames in the packets: a different
    hash logs "DESYNC ... at frame N". No packet for 10 s: "stopped answering", plays on alone.
    PC Settings menu: `keep_alive(true)` from aurora_host's paused-menu loop; the other PC logs
    "waiting for player N (in the PC Settings menu)". SDL_PumpEvents while waiting.
  - Options: `--host <port> [--delay N]`, `--join <address:port>`; host date = MP5_FIXED_DATE or
    the PC's (`console_boot::pc_date()`). `MP5_NETPLAY_BIND=127.0.0.1` listens on this PC only
    (no firewall question). `MP5_NETPLAY_TEST_DESYNC=<frame>` flips one byte (desync test).
  - Test tool `tools/netplay_local_test.py [--frames N] [--host-script f] [--guest-script f]
    [--guest-env K=V]` (guest starts with no card of its own). Results: 1,200 frames identical;
    **8,000 frames (boot -> Toy Dream board, both players pressing) identical, no desync, no
    waits**; forced desync at 500 reported by both at 504; host in the menu 6 s -> guest waited,
    still identical (2,400 frames). Linked pacing: 240 shown, game 59.9, slowest 5% 4.6 ms on both
    (boot/loading ~50-53 vs ~55 alone).
  - Not yet: 2 PCs (needs a Windows Firewall rule: ask the user), refusal of a different build seen
    only in code, a guest joining mid-game, more than 2 players, an on-screen "waiting" notice
    (the window shows the last frame while waiting), disconnect message on screen, minigames.
  - Next: milestone 5 - two PCs on a LAN (firewall rule for mp5-native.exe, the user's second PC
    or a friend's on the same network).
- 2026-12-01: **User decision:** only game-rule settings come from the host (fast board movement,
  date, card). **Aspect ratio and all display settings stay each player's own.** Online tab
  mockup approved with that change. To do: make mixed 16:9/4:3 safe - keep widescreen's writes out
  of rule-relevant game memory, make the desync hash skip draw-only memory (statusPos tables,
  DrawObjData/DrawObjNum, hiliteMtx, poly/tex counters, masuDispCnt, and the heap ranges found),
  then prove it with a mixed-aspect two-copy run over boards and minigames.
- 2026-12-01: **Aspect ratio per player + real Online tab.**
  - Mixed 16:9/4:3 (`determinism_check.py --b-set widescreen=0 --dump-at ...`, 20,000 frames: boot
    -> board turns -> a minigame's rules screen): every difference in main.dol's fixed data is
    display data (DrawObjData/Num, MTXBuf, hiliteMtx, Hu3DData, Hu3DTexAnimData, HuSprGrpData,
    statusPos* tables, statusWork, masuLight, masuDispCnt, draw counters); a few heap bytes too.
    GwPlayer/GwSystem/frand_seed never differed. `netplay/game_hash.{h,cpp}` `rules_hash()`:
    XXH3 of 0x80000000..0x8028BF00 minus those ranges; used by the lockstep desync check and by
    replay's hash log with `MP5_HASH_RULES=1`. Heap and REL .bss (minigame work at the REL homes)
    are NOT covered (a desync there shows once it reaches GwPlayer/GwSystem).
  - Session no longer sets the aspect ratio (Settings.widescreen removed, protocol version 2);
    menu row unlocked. Desync test switch now changes frand_seed (a real game change).
  - `netplay/lobby.{h,cpp}`: online.ini (name, code MP5-XXXX-XXXX, friend=CODE|name), discovery
    on UDP 52100-52107 (presence every 1 s to broadcast + 127.0.0.1 each port; seen for 3.5 s),
    lobby (JOIN_REQUEST / LOBBY_STATE / MEMBER_ALIVE / LEAVE / PING / PONG; 2 players), start ->
    restart options: host `--join - --host 52200 --delay 3`, guest `--host 0 --join <ip>:52200`;
    aurora_host `start_again(options)` from present_frame and the paused-menu loop. The service
    starts when the Online tab is first opened (firewall question only then).
  - Menu Online tab (real): Latest, Host a lobby, Friends (in a lobby - Join / Online (this
    network) / Offline, A twice removes), players on this network (Join / Add), Add a friend
    (typing, Enter/Esc), Your name (typing), Your friend code (A copies). Hosting: players, Start
    the match (A twice), Close, host's Fast board movement. Joined: players, status, Leave. In a
    session: "You play as Player N". Typing blocks controller input (keyboard plays the pad).
  - Verified on one PC (MP5_NETPLAY_BIND=127.0.0.1): guest found the host's lobby, joined, host
    saw "Guest PC joined"; Start the match -> both restarted, handshake, card sent, session with
    host 16:9 / guest 4:3. Ping showed 83 ms on one PC (lobby thread polled every 20 ms): now
    select() wakes on packets.
  - Not yet: typing with a controller (no on-screen keyboard), 3-4 players, internet friends
    (lobby server: hosting decided later), returning to normal play after a match (quit for now).
- 2026-12-01 (later): **mixed aspect proven.** Display-only list completed with
  `MP5_PAGE_HASH_LOG` (4 KiB blocks per frame; `MP5_FINE_PAGES=<pages>` for 64-byte pieces) +
  `tools/page_diff.py` / `tools/fine_diff.py` + dumps. Lesson: `--script` inputs are real-time, so
  each recording is a different playthrough; use `determinism_check.py --replay-inputs <bin>` so
  both runs (and later passes) see the same frames. Added BmpPtrBak, hiliteMtx, statusDispBackup,
  the hsfdraw block 0x80288700..0x80288794, masuLightNo. Results: replayed 20,000 frames (boot ->
  board turns -> minigame rules screen) 16:9 vs 4:3: rules hash **identical on every frame**;
  linked play host 16:9 / guest 4:3, 9,000 frames to the board: identical, no DESYNC. Lobby ping
  on one PC now 0 ms (select()). Not yet covered by a mixed test: an actual minigame, results.
- 2026-12-01: **User's first real 2-PC session worked (LAN).** User asked for: a "Host disconnected"
  message with Reset / Quit for the others, and smoother play (small hitches).
  - Disconnect: `netplay::leave()` sends BYE x3 from aurora_host `exit_if_window_closed` (also
    closes/leaves a lobby); a silent peer counts as gone after 6 s (was 10). `take_disconnect()` ->
    `pc_settings_menu::show_disconnect(title, text)`: modal dialog in the menu style (Online
    capsule, star, "Host disconnected" / "Player N disconnected", Reset the game / Quit the game; A
    or Enter; cannot be closed otherwise). Reset restarts with `--host 0 --join -` (no match:
    `pc_settings_menu::restart_options()`, also for Quit Game -> Reset in a session). Verified: host
    quit via its menu -> guest dialog at once (build/native-live/dc_guest.png) -> Reset -> normal game.
  - Hitches, found: with the virtual clock and smooth frames (frame rate above 60), every third
    game frame took two fields (20 of 60 frames ~31 ms, also solo). Game time per frame was exactly
    one field every frame; the real-time pacing clashed: aurora holds the producer until a group is
    shown (bursty: 3 frames then ~29 ms) while the virtual clock never got to pace (always slightly
    behind). Experiments: smaller spend() (TIME_BASE_READ_TICKS 8->1, INTERRUPT_CHECK_TICKS 40->2;
    kept, harmless), smooth frames as the only pacer (worse, game 56), unpaced producer (smooth, but
    no in-between frames). **Fix for now: `frame_interpolation::is_on()` is false under the virtual
    clock** -> online shows the game's 60 frames evenly. Solo keeps smooth frames. TODO: make
    interpolation follow the virtual clock's timeline so online can be smooth at 120/240 too.
  - Measuring tools: `<player>/Netplay/netplay.log` (per second: frames, stalls >2 ms with total
    and longest, slowest frame, round trip, frames ahead, delay; each stall >8 ms on its own line);
    INPUT packets carry frame + send time + echo (protocol 3); `MP5_FRAME_LOG=1` (per second: game
    frames, frames >20 ms, longest; details of the first long ones); `MP5_NETPLAY_TEST_LAG=
    <ms>,<jitter ms>,<loss %>` simulates a bad network on what this PC sends.
  - Results (two copies linked, 4,000 frames to the board): perfect network: 0 stalls, 38 of 40 s
    without a frame >20 ms on both (the rest = scene loads, also solo). Home Wi-Fi-like 5,30,1
    (round trip ~45 ms): 0 stalls, same smoothness. Long distance 30,60,2 (round trip ~80 ms):
    delay 3 -> ~70 stalls/40 s on the host; delay 5 -> 33/30 s; delay 6 -> host 14-20 frames >20 ms
    per second (host ran ~3 frames ahead and waited). Needs time sync (the PC ahead slows down
    smoothly, GGPO-style frame advantage; beware asymmetric delay skews rtt/2) + delay picked from
    measured ping: do with the internet milestone.
- 2026-12-01: User: don't prioritise 240 online. Game logic is 60 for everyone; shown frame rate is a per-player display setting (low-priority TODO: allow it online).
- 2026-12-01: **Lobby server live** (user chose Cloudflare Workers free plan, made the account,
  logged in Wrangler at the main PC). `server/lobby/` (src/index.js Worker + Durable Object "Lobby",
  in-memory presence, 60 s TTL; wrangler.toml; wrangler 4.170 in node_modules). Deployed with
  `npx wrangler deploy` from server/lobby: **https://mp5-lobby.mp5-lobby.workers.dev** (workers.dev
  subdomain "mp5-lobby" registered automatically). API: POST /v1/hello {game, code, name, build,
  lobby, players, addr, local, ask[]} -> {you, friends[], joins[]}; /v1/join {game, code, to};
  /v1/bye. Verified live hello/bye. User OK'd Google's public STUN for the game's own address.
  Next: game side (check-ins from lobby.cpp, STUN on the match socket, join via server, hole
  punching), then test across the internet with the user, then rollback.
- 2026-12-01: **Internet play (game side) done; verified through the live server on one PC.**
  - lobby.cpp: `run_internet` thread: WinHTTP POST /v1/hello every 15 s (2 s while hosting/joining;
    woken on host/join), ask = friend codes; answer parsed with `netplay/mini_json.h`; friends ->
    `g.internet` (Seen.internet = true, merged into the view; this network wins); "joins" -> the
    host sends presence packets to each joiner (opens its router). STUN binding request to
    stun.l.google.com:19302 from the lobby socket every 25 s (answer parsed in handle(), XOR-MAPPED-
    ADDRESS) -> `public_address` reported as addr; `local` = route-picked LAN IP:port (127.0.0.1
    with MP5_NETPLAY_BIND). join(): internet friend -> POST /v1/join -> host address -> JOIN_REQUEST
    there (hole punching from both sides). `stop()` -> POST /v1/bye on exit. Env: MP5_LOBBY_SERVER
    (<host> or off), MP5_LAN_DISCOVERY=0 (tests: server only).
  - The match reuses the lobby's UDP port (the opening through the routers): host `--host <lobby
    port> --peer <guest ip:port>` (sends START packets to its peers while waiting for HELLO), guest
    `--host 0 --join <host ip:port as seen> --bind <own lobby port>`; bind retries 5 s (the previous
    process may still hold the port). `take_restart` is one-shot (it ran twice -> a third game
    failed to bind).
  - Menu: internet friends "Online" / "In a lobby - Join"; "Online server" row (state).
  - Verified (one PC, loopback, LAN discovery off): guest found host via the server, joined,
    match started, both connected on ports 52100/52101, 60 fps, 0 stalls.
  - Not yet: two real networks (user + a friend), symmetric NAT / CGNAT (needs a relay).
- 2026-12-01: **Time sync + input delay from ping (protocol 4).**
  - Time sync (GGPO-style): each PC smooths its own frame advantage (frame - (their newest frame +
    half the round trip), EMA 0.05) and sends it in INPUT (int16, 1/100 frames). Ahead by
    (mine - theirs)/2 frames (one-way delays cancel, even when asymmetric). Ahead by > 0.5: the PC
    holds its clock back by min(2 ms, ahead x 16.7/30 ms) per frame via `game_clock::hold_back`
    (shifts the virtual clock's pacing anchor for good, so it is not caught up later). The PC behind
    does nothing. netplay.log: "ahead by X (sync Y, held back Z ms)".
  - Delay from ping: lobby `match_delay()` = ceil(worst member round trip / 2 / 16.7 ms) + 2, kept
    within 3..8 (LAN 3; 80 ms -> 5; 150 ms -> 7), passed as `--delay` when the host starts.
  - Results (two copies, guest sends with MP5_NETPLAY_TEST_LAG=30,60,2, round trip ~70-85 ms,
    4,000 frames to the board, identical): delay 5: host 4 waits > 8 ms in 67 s (2 at the start
    before sync settled, 2 later), guest 0; every second after the first two shows 0 stalls; both
    within ±0.5 frame (was 33 stalls / 30 s). Delay 3 under the same lag: host 129 waits > 8 ms, so
    the ping-picked delay is what matters; time sync keeps the PCs level.
  - dist/MP5-Online-Test refreshed with this build (protocol 4: both PCs must use it).
  - Not yet: delay changing during a match if the ping changes; a relay for CGNAT/symmetric NAT;
    test across two real networks (user + friend); rollback.
- 2026-12-01: **Quit/Leave match rows + load-hitch fix** (user: tested with a friend across networks:
  works, hitches only when loading between areas).
  - Online tab in a match: "Quit online match" (host) / "Leave match" (others), A twice: same path
    as Reset (BYE packets, restart into normal play with `--host 0 --join -`). Others get the
    disconnect dialog. Verified with a scripted guest (build/netplay_leave.txt): host logged
    "player 2 left the match" at once, guest restarted. Host quitting = the already-verified
    "Host disconnected" path. Later: a leaver becomes a CPU (GwPlayer[p].comF) instead of the
    dialog on the host.
  - Load hitches, cause: after a long load the slower PC's clock writes off the lost time
    (MAXIMUM_LAG reanchor), so it stays several frames behind; the faster PC then stalled most
    frames until the one-way sync (max 2 ms/frame) slowly held it back. Round-trip samples taken
    while a PC was loading also jumped to 200+ ms and skewed the sync.
  - Fix: time sync both ways (`game_clock::catch_up` pulls the pacing anchor earlier): each PC
    corrects half the gap, a slice per frame (gap/8, at most 4 ms ~25%). Round-trip samples above
    2x the average + 30 ms count 0.01 instead of 0.1.
  - Test switches: `MP5_NETPLAY_TEST_SLOW_LOADS=<factor>` (frames > 20 ms of own work take longer:
    a slower PC), `MP5_NETPLAY_ONE_WAY_SYNC=1` (old behaviour, for A/B).
  - A/B (guest lag 30,20,1 + slow loads 2, delay 5, 4,000 frames to the board, 2 runs each, all
    identical): host waits > 8 ms after loads: one-way 18 (453 ms) and 11 (237 ms); two-way 3
    (269 ms) and 7 (149 ms); guest 0 in all. The first wait at a load (the slower PC still loading)
    cannot be avoided in lockstep.
  - dist/MP5-Online-Test refreshed (both PCs must update; protocol unchanged at 4).
- 2026-12-01: **Up to 4 players (protocol 5).**
  - Star through the host: guests talk only to the host (the router openings the lobby made are
    host <-> guest), which forwards each new guest input to the other guests at once (in
    receive_all, not a frame later). netplay.cpp: `Link` per connection (address, player, timing,
    advantage, hash, card transfer), per-player `inputs`/`newest`/`end_frame`.
  - INPUT: sender, receiver, players, paused-player bits, blocks (player, end frame or 0, first,
    count, last 8 statuses), sender's hash, link timing. A guest sends its own block; the host
    sends every player's but the receiver's.
  - Handshake: the host takes HELLOs until `expected` guests are READY (`--players N`, else one per
    `--peer`, else 1; started from the lobby: also starts after 30 s with whoever is ready), sends
    the card to every guest at once, then START (players, the guest's final number 2-4).
  - A player who leaves (BYE or 6 s silent): the host ends their input at its newest complete frame
    and tells the guests that frame in every block, so every PC uses the same cut; after it their
    controller is idle (later: a CPU, GwPlayer[p].comF). Others see "Player N left the match"
    (bottom-left message, `netplay::last_message`). The host gone: guests get "Host disconnected".
    Only the host left alone gets its dialog ("Player N disconnected" / "Everyone left").
  - Time sync: a guest corrects half the gap to the host; the host holds back if ahead of any guest,
    catches up only if behind all of them.
  - Lobby: 4 members; delay = ceil(((worst + second ping) / 2) / 16.7) + 2, 3..8 (guest-to-guest
    input goes through the host). Online tab lists Players 2-4 (Open / name + ping).
  - Tests (`netplay_local_test.py --players N`, `--last-guest-script`, `--allow-short`): 2 players
    4,000 frames identical, 0 waits (regression); **4 players, delay 4, 4,000 frames boot -> board:
    all four identical** (a few short waits: four games on one CPU); 3 players with player 3 leaving
    via the menu at frame 1504: host and player 2 cut at the same frame, identical for 4,000;
    3 players with the host quitting: both guests log "the host left the match" and show the dialog.
  - Not yet: the lobby with 3-4 members tested by hand (3-4 game windows), 4 players across the
    internet, a guest joining a running match, CPU takeover.
- 2026-12-01: **3-4 players tested through the real lobby (4 game windows on one PC).**
  - Tooling: `MP5_LIVE_NAME=<name> python -I tools/native_live.py ...` drives one of several games
    (folder build/native-live/<name>); a game that restarted itself into a match is found again by
    its user folder. Test folders build/lobby-test/p1..p4 (online.ini name=Tester N), env
    MP5_NETPLAY_BIND=127.0.0.1 MP5_LOBBY_SERVER=off. Screenshots of overlapping windows grab what
    is on top: tile the windows first (SetWindowPos), or the shots lie.
  - Verified: all four see each other; host's lobby lists Players 2-4 with ping; each guest sees all
    four; Start -> all four restart and connect, 60 fps, 0 stalls, no desync; all on the same
    screen. Player 3 "Leave match" in the match -> the other three cut player 3 at the same frame
    (1567), play on with 0 stalls, host shows "Player 3 left the match". Host "Quit online match"
    with two guests left -> both show "Host disconnected" (Reset / Quit).
  - Fixed: match numbering followed connection order (Tester 4 became Player 2); now the host
    numbers guests by their place in the lobby (--peer order, matched by address). Leave/Quit row
    now shows "Press A"; help text says the others play on.
  - Desync check with 3 players: a forced change at frame 500 on the guests -> every PC logged
    DESYNC at 504.
  - Simulated internet, 4 players (each guest 30-50 ms each way + 1% loss, ~64 ms round trip,
    delay 7 as the lobby would pick): 4,000 frames boot -> board, all identical; waits > 8 ms:
    host 1, guests 5 / 0 / 5 in 67 s; sync within 0.1 frame.
  - Not yet: real players on different networks with 3-4 people.

## Rollback (started 2026-12-01, user: "lets begin work on rollback now" - moved ahead of CPU takeover / late join)
### Measured first (probe `MP5_ROLLBACK_PROBE=1`, save_state.cpp `probe_frame`, called each frame in aurora_host)
Board (Toy Dream, turns + walking), 4 KiB pages changed per frame vs the previous frame:
- State = 57.6 MB (main 24, runtime/REL 17, ARAM 16, arena, fiber stacks, hw regs).
- **~220 pages/frame (~0.9 MB), peaks ~370 (1.5 MB)** while playing; loads spike to ~2600 (10 MB).
- Where: main memory ~205-330, fiber stacks 5-7, arena ~3, hw regs 2-3, runtime ~1, ARAM 0
  (ARAM only during loads).
- Finding them by memcmp of the whole 57.6 MB against a shadow: **~4.6 ms per frame** (1 thread) -
  too slow as is. Copying the changed pages themselves is cheap (~1 MB).
### Design (proposed)
1. **Snapshot = changed pages since the last snapshot** in a ring of ~10 frames (undo log: keep the
   *old* contents of each page that changed, so rolling back N frames = put back N frames of old
   pages, newest first). ~1-1.5 MB per frame -> ~15 MB ring.
2. **Cheaper change finding** (goal < 1 ms): compare only main memory + stacks + arena + hw regs
   every frame (~25 MB, split over 4 threads); ARAM and runtime/REL change only through DMA / the
   REL loader -> mark those pages dirty there instead of scanning. Alternative if still slow:
   write-protect pages + fault handler (~220 faults/frame), or XXH3 per page.
3. Modules (audio/DSP/video/game_clock/gx_setup/...) already have save/load hooks; they are small
   and can be saved whole every frame. Aurora texture/TLUT IDs: replay recipes as save states do.
4. **Re-simulating:** run the game frames with drawing and sound skipped (aurora: drop the frame's
   commands; audio: don't push to the ring, but keep the DSP/AX state advancing). Must check the
   game never reads back GPU results (EFB copies / peeks) during logic - copies feed only drawing.
5. **Netplay:** predict remote input = last known; on a late input that differs, roll back to that
   frame, re-run to now (max ~8 frames) within one 16.7 ms frame. Desync check stays.
6. Order: (a) in-memory snapshot+restore of the last frame with a test (save at f, run, restore,
   re-run with same inputs -> same rules_hash), (b) make change finding < 1 ms, (c) silent
   re-simulation, (d) wire into netplay.cpp with predicted inputs, (e) real-network test.
### Step (a) done 2026-12-02: in-memory snapshot + restore + replay is exact
- `save_state::snapshot_in_memory()` / `restore_in_memory()` (Request SNAPSHOT/RESTORE on the
  service fiber; raw copies of the same sections a save state has, buffers reused). After a
  restore, execution comes back out of snapshot_in_memory a second time; host statics are not
  rolled back, so callers keep their state there.
- Self-test `netplay/rollback_test.{h,cpp}`: `MP5_ROLLBACK_TEST=<start>,<frames>[,<every>]` (needs
  `MP5_VIRTUAL_CLOCK=1`): snapshot, play N frames recording inputs + rules hash + full main-memory
  hash at each PADRead, restore, replay the recorded inputs, compare. Hooks: aurora_host
  present_frame (`frame_boundary`), pad_natives after replay::process_frame (`on_pad`).
- Result (to_board.sh run: title, menus, loads, board turns; 60-frame rollbacks every 240 frames):
  **24 of 24 PASS, 0 differing hashes** (full 24 MB main memory, not only rules data).
  Cost of a full copy: snapshot ~4 ms, restore ~14 ms (whole 58 MB) - fine for a test, far too
  slow per frame; step (b) makes both incremental (changed pages only).
- Not yet: frames re-run silently (replayed frames were drawn and heard normally); ARAM/audio
  continuity by ear after a restore.
### Step (b) done 2026-12-02: per-frame rollback ring, ~0.8 ms a frame
- `save_state::rollback_save(frame)` / `rollback_load(frame)` / `rollback_set_capacity(n)` /
  `rollback_stats()` (save_state.cpp, "Rollback ring"). Undo log: each frame's entry holds the OLD
  contents of the 4 KiB pages that changed since the previous save; a shadow (= newest save) with
  an XXH3 hash per page finds them (reads live memory only). Load = put back pages changed since
  the newest save, undo entries newest-first down to the frame, then that frame's stacks (copied
  whole, ~40 KB) and modules. A load comes back out of the rollback_save(frame) call that kept it.
- Scanned: main memory (24 MB), the changeable parts of the REL homes
  (`rel_link::for_each_changeable_range`: tables, module headers, data + BSS + relocation data;
  REL code is skipped - every link copies the pristine image back, so it never differs), locked
  cache, hw regs, fiber arena. **ARAM is not scanned**: the ARAM DMA (`run_aram_dma`, its only
  writer) marks pages (`audio_memory::mark_written/take_written`).
- Helpers: a 3-thread scan pool (ScanPool) + the game thread. Fixed a race (a late helper used a
  finished run's job -> crash): run() now waits until no helper is inside it.
- `host_fiber::commit_live_stacks()`: commits live stacks without decommitting all 1024 slots
  (that decommit made the full restore slow).
- Self-test `MP5_ROLLBACK_RING=<depth>,<every>[,<start>]` (+ `MP5_VIRTUAL_CLOCK=1`): saves every
  frame, every <every> frames loads frame-<depth> and replays with the recorded inputs, checking
  rules hash + full main memory hash at each input read. Note: live inputs arriving during a
  replay are dropped (test only), so scripted runs fall behind a little.
- Result (8 back every 60, title -> menus -> loads -> board play to frame 8340): **130 of 130
  PASS**. Save avg ~0.8 ms (max ~1.7 ms; loads up to 13 ms when ~2600 pages change), load of 8
  frames ~0.8-1.1 ms. Changed pages on the board ~215/frame.
- Further speed if needed: write-tracking for main memory (page protection) instead of hashing
  24 MB; fewer helper wakes.
- Next: step (c) re-run frames silently (no drawing / no sound output, DSP still advancing), then
  (d) predicted inputs in netplay.cpp.
### Step (c) done 2026-12-02: frames replay silently
- `aurora_host::set_resimulating(bool)` (game thread): finishes the open primitive, sends
  `AuroraSetDiscardDraws` into the GX stream, and sets `game_clock::set_resimulating`.
  While on:
  - game_clock: idle waits are zero; the state load does NOT re-anchor the PC's pacing (the
    replayed ticks are owed already, so after the replay the game is back on its old schedule).
  - present_frame: only widescreen::update_scene, fast_board::update (they write game memory,
    so they must run as on the first pass) and rollback_test; no aurora_end_frame / vsync /
    events / overlay. The aurora frame stays open into the next real frame.
  - audio_output::play drops the blocks (that audio was heard the first time).
  - aurora (patch `patches/aurora/0007-discard-draws-for-rollback.patch`): new stream command
    GX_AURORA_DISCARD_DRAWS (0x0060, u8): draw_prim / DRAW_INDEXED skip their vertex+index data,
    EFB copies (BP 0x52) are skipped so the last real copies stay; state changes still apply.
- Self-test replays are silent by default now (`MP5_ROLLBACK_RING_LOUD=1` = drawn, heard).
- Result (8 back every 60, to the board and turns): **140 of 140 PASS**; screenshots right after
  replays look normal (message-window portrait = EFB copy fine).
- **Cost:** load + 8 replayed frames ~23-25 ms on the board (~3 ms a frame: ~2.2 ms the game's
  own logic incl. its model animation/draw code, ~0.8 ms the ring save); 13-16 ms on menus.
  Dropping draws barely changed the time (game-thread GX cost is small) but keeps 9 frames of
  draws out of one aurora frame (buffer overflow risk) and saves GPU work.
  => one real frame (16.7 ms) fits a ~4-5 frame rollback on the board. Step (d) must cap the
  depth (fall back to waiting, like lockstep, beyond it) or spread a long replay over 2 frames.
- Ideas if more speed is needed: skip the game's draw processes during replays (Hu3DExec etc;
  touches display-only memory, so the full-memory check would need the rules-hash list), or save
  the ring only every other replayed frame.
### Step (d) done 2026-12-02: rollback in online matches, on by default
- `netplay.cpp`: remote inputs not yet arrived are guessed (their newest real input) for up to
  `rb.max` frames (default 6 = 100 ms; `MP5_NETPLAY_ROLLBACK=0` is lockstep, max 8). Each frame
  boundary (aurora_host present_frame, `netplay::frame_boundary`) saves the ring; when a real input
  differs from what the game got, it loads the newest boundary before that frame and replays
  silently up to the present. Waiting happens only beyond the guess window. Per-PC setting: it
  never changes the game, so it is not part of the host's session rules.
- Desync hashes are sent and checked only up to `confirmed_through()` (frames with real inputs only).
- **Bug found on the way (affected ordinary save states too):** `SectionHeader::name` was 24 chars,
  so `module:processor_interface` and `module:external_interface` were cut and never loaded. After a
  rollback the DSP interrupt bit could be stale -> the interrupt landed elsewhere -> ARQ queue /
  rnd_seed diverged (~1 run in 4). Now 48 chars, state VERSION 4 (old .mp5state files are refused),
  and a too-long module name is fatal at start.
- Also left out of the rules hash: RunQueue..IdleContext (0x80259298, 0x9F8), the registers saved
  where a thread was interrupted (differ for a frame after a replay, same game state).
- Debug aids: `MP5_NETPLAY_ROLLBACK_VERIFY=1` (netplay.log: state of every saved module, stacks,
  rules and main memory compared when a replay comes back to a frame; `gx_textures` always differs,
  host texture cache only), `MP5_NETPLAY_ROLLBACK_TRACE=1`, `MP5_INPUT_LOG`, `MP5_PAGE_HASH_LOG` +
  `MP5_FINE_PAGES` (test tool: `MP5_TEST_PAGE_HASHES=1`).
- Results (local, guest script changes input every 0.13 s, `MP5_NETPLAY_TEST_LAG`):
  2 players 10/10 identical 4000 frames; 4 players 5/5 (15 pairs); 3 players 1/1 with the default.

  | guest lag | mode | guest stalls | time stalled | 3000 frames took |
  |---|---|---|---|---|
  | ~40 ms | lockstep | 2761 | 12.6 s | 50 s |
  | ~40 ms | rollback 6 | 0 | 0 | 50 s |
  | ~80 ms | lockstep | 2378 | 62 s | 81 s (~37 fps) |
  | ~80 ms | rollback 6 | 11 | 0.14 s | 50 s |
- Input delay lowered 2026-12-02 (user: "Lower input delay first"): lobby `match_delay()` with
  rollback on = the lockstep need minus 3 frames, at least 2 (LAN 3 -> 2; 80 ms ping 5 -> 2;
  190 ms ping 8 -> 5). `netplay::rollback_window()` is the shared setting. Measured, 3000 frames, all
  identical: ~40 ms one-way at delay 2: 0 stalls; ~80 ms at delay 2: 8 stalls (93 ms); ~160 ms
  one-way (190 ms round trip) at delay 5: 2.1 s stalled vs 5.2 s for the old lockstep delay 8.
- Not done yet: 120/240 Hz interpolation is still off online; step (e) real-network test with the user.
