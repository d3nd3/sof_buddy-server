# server_demo SPEC — record, render, demomap playback, `.dm2` download

Status: normative design for the `server_demo` feature. Implemented in phases;
each phase lists its acceptance checks. Where this file and older README text
disagree, this file wins for playback/download behaviour.

## 1. Goals

1. **Record** every match server-side without touching gameplay or the stock
   network path by default (existing `.sbd` state recorder).
2. **Render** recordings in the browser viewer in `sofbuddy-tools`
   (`public/replay/`), from the same `.sbd` file, with no protocol code.
3. **Demomap playback**: an admin puts the server into demomap state; connected
   players watch a recording together in-game (stock SoF clients), can list
   demos, pick one, pause/play, fast-forward, rewind, change playback speed,
   switch POV, and chat as usual.
4. **Per-player `.dm2` download**: a player can download a stock client demo
   (`.dm2`, playable locally with `demomap <file>.dm2`) of one recorded
   player's stream. The file is generated for that player only.

Non-goals: freecam, first-person client prediction during demomap, editing,
multi-map demos, streaming a still-running demo (live relay).

## 2. Current state (verified 2026-12-11)

| Piece | State |
|---|---|
| `.sbd` recorder (state chunks 1–5) | Shipped, tested (`tools/tests/server_demo`) |
| Web renderer (`sofbuddy-tools/public/replay`) | Shipped, cross-tested vs C++ writer |
| Demomap in-game playback | **Missing** — this SPEC, phase 2 |
| Packet side-channel (chunk 6) | **Missing** — this SPEC, phase 3 |
| `.dm2` export + per-player download | **Missing** — this SPEC, phase 4 |

## 3. File format

`.sbd` v1 as in [`server_demo_format.h`](server_demo_format.h) and the feature
README is normative for chunks 1–5. This SPEC adds chunk 6:

### 3.1 `PACKET_FRAME` (type 6) — recorded network streams

Captured at the engine `Netchan_Transmit(netchan, length, data)` entry point
(Pre-hook), while recording with `_sofbuddy_svdemo_packets 1`:

```
u32 frame        game level framenum at capture
u32 time_ms      level time at capture
u8  slot         engine client slot 0-based
u8  flags        bit0: reliable bytes present in this chunk
                 bit1: reliable continues in the next chunk for this slot
u16 rel_len      reliable plaintext bytes following the unrel header fields
u16 unrel_len    unreliable plaintext payload bytes (the `data` argument)
rel[rel_len]     new reliable bytes queued since the previous transmit
unrel[unrel_len] unreliable datagram payload, verbatim
```

Capture rules (retail offsets verified against the working SoF++ nix POC on
the same retail spsv build; netchan_t: `message.cursize` +0x54,
`message_buf` +0x5C, `reliable_length` +0x404C; engine client stride 0xD2AC,
netchan offset in client_t 0x526C):

- Sample reliable bytes only when `reliable_length == 0` and
  `message.cursize > 0`: that is exactly the increment the engine is about to
  move into `reliable_buf`. (When `reliable_length != 0` the bytes stay
  queued in `message_buf` and are sampled on the transmit that sends them.)
  The hook runs *before* the original, so nothing is consumed yet.
- Unreliable bytes are the `length`/`data` arguments, copied verbatim.
- Slots are captured from engine state `cs_connected` upward (not
  `cs_free`/`cs_zombie`), so the connect burst (serverdata/configstrings/
  baselines, sent while the client is still priming) lands in the file.
  Filtering on `cs_spawned` only would miss exactly the messages a `.dm2`
  header needs; the SoF++ nix recorder has the same gap and synthesizes
  activation instead — we capture it.
- Chunk payloads are capped at 64 KiB like every chunk: an oversized reliable
  increment is split across consecutive chunks with bit1 set. Unreliable
  datagrams are single packets (≤ ~1400 B in practice) and never split;
  an oversized one is dropped and counted (log once).

Readers must skip unknown chunk types (existing rule) — a v1 reader ignores
type 6, so packet-enabled recordings stay readable by the web renderer.

### 3.1.1 Roster userinfo redaction

`ROSTER` chunk userinfo is redacted before hashing and storage:
`team_red_blue` and password-like keys (`password`, `passwd`, `pwd`, `pass`,
and keys containing `password`/`passwd`, ASCII case-insensitive) are replaced
with `[redacted]` while preserving key order, other userinfo fields and
malformed bytes. Recordings created before this rule can still contain the
original userinfo: do not publish them. Packet-enabled recordings (type 6)
contain raw server messages and need the same privacy care.

### 3.2 Demomap index (derived, never stored)

At demomap load the server scans the file once and builds, in memory:

- header info (map, tick, counts), configstring snapshot, roster timeline;
- one index entry per distinct frame: `{frame, first_chunk_offset}` — frames
  are written tick-by-tick with all slots adjacent, so a frame's chunks are
  contiguous. Entry = 12 bytes; a 64 MiB / 8-client / 40-minute demo needs
  ~24k entries (~300 KB). Load refuses files over `_sofbuddy_svdemo_max_mb`
  in memory terms: the index scan is streaming (64 KiB reads), never a
  whole-file load.

## 4. Renderer contract (`sofbuddy-tools`)

- `svdemo.js` mirrors `server_demo_format.h`. The tools copy of the header
  used by its fixture test must be byte-identical to the server's header;
  `tools/tests/svdemo_viewer/run.sh` is the sync check (it compares parser
  output against the C++ writer). Drift found 2026-12-11 (missing
  `kEndIdle`) is fixed by copying the header, not by hand-editing the copy.
- Renderer must tolerate type-6 chunks (skip) and `END reason=6` ("idle").
- Acceptance: `tools/tests/svdemo_viewer/run.sh` green; a packet-enabled
  recording still renders (state chunks unchanged).

## 5. Demomap state (in-game playback, phase 2)

### 5.1 Entering / leaving

Server console: `svdemo_demomap <name>` (name = demo file base name in the
record dir, `.sbd` optional) or `svdemo_demomap <path.sbd>` (an explicit path
to a `.sbd` file anywhere the server can read, e.g. copied in from another
machine). `svdemo_pick` from players still resolves names only in the record
dir, never arbitrary paths. `svdemo_demomap` loads the `.sbd` state container
directly; packet chunks 6 are not required. `.dm2` is only the per-player
download/export format from section 6. `svdemo_demomap_stop` leaves demomap
state.
Refusals (fail closed, message on console):

- a recording is active, or the feature master is off;
- the file is missing, fails header/chunk validation, has no `END` chunk
  (still being written / truncated), or has zero client frames;
- the demo's map differs from the current map **and** issuing the map change
  fails. On map mismatch the server queues `map <demo.map_name>` through the
  engine command buffer and remembers the demo in the ARCHIVE cvar
  `_sofbuddy_svdemo_playing` (cleared by `svdemo_demomap_stop`). The cvar is
  engine-owned, so the intent survives the game-DLL reload that spsv performs
  on map change; on every `GameDllLoaded`, if the cvar is set and the current
  map matches, playback resumes from frame 0. A stale cvar (file deleted,
  other map loaded) is logged and ignored — never a pipeline stall or crash.

Manual/forced map change while playback is active: if the loaded map differs
from the demo header's map, the server stops demomap (`StopDemomap`, clearing
the resume cvar) instead of stamping the old recording onto the new map. For
an explicit `svdemo_pick` map switch, the pending intent waits while the live
map is still the originating map or has reached the target; loading any other
map clears it and the resume cvar.

### 5.2 Playback model

- One shared session playhead (frame + time), advanced once per server tick
  while playing: `playhead_time += 100 ms * speed` (speed continuous,
  clamped 0.1–8). Pause freezes it. At the last frame: stop (default) or
  rewind to the first frame if `_sofbuddy_svdemo_demomap_loop 1`.
- If a director is active (5.4), every viewer's camera uses that live
  spectator's chosen POV instead of its own; per-viewer POV choices are kept
  so releasing the director restores everyone's own camera.
- Each server tick, after stock `ClientEndServerFrame` (the same Post hook
  the recorder captures from, so stamped state is exactly what the engine is
  about to send), for the frame at the playhead:
  - every recorded slot: stamp its live edict `entity_state_t` from the
    recorded `es` (when present) and its `gclient_t.ps` from the recorded
    `ps`, preserving the live `ps.gun`/`ps.bod` pointers (offsets 108/124 —
    the recorded copies are zeroed on disk);
  - every connected viewer: stamp the camera fields of its `ps`
    (`pmove.origin/velocity`, `viewangles`, `viewoffset`, `fov`, HUD stats)
    from its chosen POV slot's recorded `ps` at this frame (nearest earlier
    frame if the POV slot is absent here). Also stamp `pmove.pm_type =
    PM_FREEZE (5)` so the client uses the stamped viewangles instead of its
    own predicted mouse angles (the game sets pm_type again on the next
    ClientThink). Viewers' own edicts keep their ghost bodies from the
    previous bullet.
- Viewers are normal connected clients in spectator/limbo. Chat, votes and
  menus are stock game paths and are not intercepted. The game DLL keeps
  ticking real frames (spectator fly-move) between stamps; the stamp wins
  every tick, which is what makes seek/pause/speed exact.
- Recorded `es.event` values are one-shot in the real game; on seek they may
  replay once. Accepted v1 artefact (see Limitations).

### 5.3 Configstring sanity

At demomap start, compare the recorded configstring snapshot against the
live `sv.configstrings` for the model/skin ranges. A mismatch (same map
name, different server config) is logged as a warning — playback continues,
but model/skin indexes may misresolve. Matching is the norm when the same
map is loaded by the same build.

### 5.4 Player controls

Available to any connected player while demomap state is active (session
controls are shared; by design there is one watch party). Typed in the
client console (direct form) or as say words (`.svdemo_*` handled by the
minigames ClientCommand seam, same pattern as stats/gamepark). Replies go
to that player only (`Buddy_ClientPrintf`). Chat is never consumed.

| Command | Effect |
|---|---|
| `svdemo_list` | List recordings in the record dir: name, map, date, duration |
| `svdemo_pick <name\|#>` | Session: load demo (map-change rules of 5.1 apply) |
| `svdemo_pause` / `svdemo_play` | Session: freeze / resume the playhead |
| `svdemo_ff <sec>` / `svdemo_rw <sec>` | Session: jump playhead ± seconds |
| `svdemo_goto <sec\|%>` | Session: seek to time (s) or percentage |
| `svdemo_speed <x>` | Session: playback rate 0.1–8 (no arg = show) |
| `svdemo_pov <slot\|name>` | Viewer: whose eyes to watch |
| `svdemo_pov_next` / `svdemo_pov_prev` | Viewer: cycle recorded slots present at playhead |
| `svdemo_now` | Viewer: demo, position, speed, POV |
| `svdemo_download [slot\|name]` | Viewer: generate `.dm2` export (section 6) |

Pressing `+use` (rising edge, like spectator chase-next) also cycles that
viewer's POV to the next recorded slot present at the playhead. The POV is
per-viewer; the usercmd button is left intact so score/minigame paths still
see it, and switching is skipped while a minigame menu owns `+use`.

Server console/rcon `svdemo_director [<status#>|off]` names one live spectator
(the 0-based `num` column from `status`) as director, clears the role, or
reports the current director. While set, all viewers see the director's chosen
POV; only the director may use `+use`, `svdemo_pov*` or the session controls,
and other viewers receive `the director has the camera`. If the director
leaves or is no longer a spectator, the role clears and every viewer returns
to their own POV.

Session commands outside demomap state are refused with a hint. `pick` by a
player is allowed only when `_sofbuddy_svdemo_demomap_anyplayer 1`; the
default is `0` (console-only), so a normal match cannot be map-switched or
view-hijacked by any connecting player. Opt in only on trusted servers.

## 6. `.dm2` export and per-player download (phases 3–4)

### 6.1 Source of truth

A flawless stock-client demo needs the recorded network stream (configstrings,
spawn baselines, Ghoul reliable chunks, per-frame playerstate/entity deltas)
— none of which exists in state-only recordings. Therefore:

- Export is built **only** from type-6 packet chunks. A recording without
  them gets a clear refusal: *"no network packets recorded; re-record with
  `_sofbuddy_svdemo_packets 1`"*. No degraded state-only export is shipped.
- Capture is opt-in (`_sofbuddy_svdemo_packets`, default 0) because
  recordings made with it on are larger (packet stream ≈ the real match
  traffic). The live smoke in section 8 passed on 2026-12-12 (record →
  demomap controls → export → one-shot download → OpenMerc playback to
  completion, exit 0); the default stays 0 for size, not correctness.

### 6.2 Export algorithm (pure function over one slot's packet frames)

Input: that slot's `PacketFrame` list in file order. Output: `.dm2` bytes or
a refusal error (never a partial file).

1. Concatenate reliable increments → logical reliable stream `R`. Parse
   complete messages from the start until `svc_serverdata` (id 14): retail
   queues a player configstring and allow-download stufftexts ahead of it in
   the first reliable increment, and those pre-signon bytes are discarded.
   Validate serverdata itself: i32 protocol, i32 spawncount, u8 attractloop,
   u8 deathmatch, string gamedir, i16 playernum, string levelname. Rewrite
   attractloop to 1 (demo playback disables client prediction; the stock
   recorder does the same). An opaque/unparseable prefix or any later parse
   failure = refusal (capture did not start cleanly enough to prove signon).
   Header-phase transmits (before the first `svc_frame`) are also
   de-interactivated: the live client's chunk-request stufftexts
   (`cmd configstrings|ghoulstrings|baselines ...`) are dropped — the
   recorded blocks already carry those chunks — and `cmd begin ...` is
   replaced with the stock terminator `precache <spawncount>; reset_predn`.
   A retail local demo server rejects the interactive forms on spawncount;
   without this step retail playback stalls in signon (verified). Transmits
   containing opaque messages (spawnbaseline) pass through verbatim.
2. Blocks: one per captured frame for this slot — reliable bytes captured in
   that frame first, then unreliable bytes, matching datagram order. Frame
   groups are formed from consecutive chunks with the same frame number.
3. Block cap is 16 KiB (client demo reader buffer). A block over the cap is
   split only at message boundaries found by a conservative scanner over the
   reliable messages (serverdata/configstring/stufftext/print are
   fixed-layout; the bit-packed spawnbaseline is opaque and never split
   inside). If no safe boundary exists, export refuses. Mid-message splits
   are never emitted.
4. Terminator: i32 `-1`. Blocks are `{i32 length, bytes}` little-endian.
5. Output sanity cap: 512 MiB. Exceeding = refusal.

Host tests (`tools/tests/server_demo`) cover: serverdata rewrite, block
framing/terminator, split-chunk reassembly (bit1), pre-serverdata prefix
discard, header de-interactivation (chunk-request drop, precache terminator),
oversize/invalid streams refusing, state-only recordings refusing.

### 6.3 Per-player delivery

`svdemo_download [slot|name]` (defaults to the viewer's current POV):

1. Generate into `<FS_Userdir>/<export_dir>/<base>-<token>.dm2`, where
   `<base>` is the sanitized demo base name and `<token>` is 16 lowercase
   hex chars from `SystemFunction036` (RtlGenRandom). Create dirs with
   `FS_CreatePath`.
2. Verify servability before promising anything:
   `Buddy_FS_LoadFile(export_path)` must succeed and return the exact byte
   count written; otherwise delete the file and refuse with a log line.
3. Register a live capability `(path → expiry)` with the download gate and
   stufftext the downloading client only:
   `download <export_dir>/<base>-<token>.dm2`.
4. Gate = the `dl_unlock` predicate seam (clsv_pipe): while `dl_unlock` is
   installed, only predicate-approved paths bypass spsv's filter. The
   generated token path is the capability even when `dl_unlock` is not
   installed (engine `allow_download` and FS rules still apply; token
   entropy is the protection). After the first approved download the file
   is unlinked on the next server tick (the engine loads the whole file
   synchronously in its handler, so unlinking after allow is safe);
   unclaimed exports expire after 15 minutes and are swept on tick.
5. One export per player at a time; a new request replaces the old file.

Security: demo names pass the existing `SanitizeName`; export paths are
constructed, never user-supplied; the predicate compares exact strings;
no command ever deletes or overwrites a non-export file.

## 7. Cvars (all ARCHIVE, read live)

| Cvar | Default | Meaning |
|---|---:|---|
| `_sofbuddy_svdemo` | `1` | Master switch (existing) |
| `_sofbuddy_svdemo_packets` | `0` | Also capture type-6 packet chunks |
| `_sofbuddy_svdemo_demomap_loop` | `0` | Loop demomap playback at end |
| `_sofbuddy_svdemo_demomap_anyplayer` | `0` | Players may `svdemo_pick` (console-only default) |
| `_sofbuddy_svdemo_export_dir` | `sofbuddy-demos` | Download export directory (userdir-relative) |
| `_sofbuddy_svdemo_playing` | *(empty)* | Internal: demomap resume intent across map change |

Existing recording cvars (`_auto`, `_entities`, `_interval`, `_max_mb`,
`_dir`) are unchanged. `_playing` is written only by `svdemo_demomap` /
`svdemo_demomap_stop`; a stale value is logged and ignored (5.1).

## 8. Verification (acceptance per phase)

- Phase 1 (renderer sync): tools suite green; packet-enabled file renders.
- Phase 2 (demomap): host tests for index/playhead/seek math; live smoke —
  boot, manual record with a test client, `svdemo_demomap`, connect a second
  viewer, pause/ff/rw/speed/pov via console commands, chat both ways, quit
  clean. No page faults in log; gauges readable.
- Phase 3 (packet capture): recorded file size grows vs state-only; chunk 6
  round-trips through C++ reader and JS parser (skipped); slot/frame
  attribution spot-checked against live log.
- Phase 4 (export/download): host exporter tests; live — generate export in
  game, download it to a renamed client copy, `demomap <file>.dm2` plays to
  end without MSG errors (client log), second player cannot fetch the same
  capability path after first download, expired path refused by engine.
- Any phase touching the frame path must also re-run: `tools/tests/server_demo`,
  all cpu_optimizations suites if shared files changed, and a graceful-quit
  smoke (rc 0).

## 9. Limitations (accepted, documented)

- State playback (phase 2) shows player bodies/cameras and the static map;
  world-entity animation and effects that live game code would produce are
  not in the recording (only player edicts were captured). Phase 4 `.dm2`
  playback is network-faithful because it replays the real stream.
- Seek may replay a one-shot entity event once (5.2).
- No freecam; POV switching is between recorded slots only.
- One demomap session per server; switch with `svdemo_pick`/stop.
- Packet capture multiplies recording size; the `_max_mb` cap still applies
  (recording stops at cap with `kEndSizeCap`).


...[truncated 11083 chars]