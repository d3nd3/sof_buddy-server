# sof_buddy-server

**[LICENSE](LICENSE)** (MIT) · **[DISCLAIMER.md](DISCLAIMER.md)** (not legal advice;
does not cover third-party code under `third_party/` or any game assets).

Prefer pictures? Start with **[HUMANS.md](HUMANS.md)**.

A server-side mod for **Soldier of Fortune 1**. It ships as a `gamex86.dll`
shim that loads the stock game DLL beside it and hosts a data-driven detour
system, so behaviour changes and instrumentation can be added without touching
the original binary.

It runs on the **game server** — dedicated or listen-server host — not on
players' clients. Nothing here has to be installed by the people connecting to
you.

Everything an admin interacts with is a **cvar**. That is what the rest of this
document is mostly about.

---

## Install

1. In your SoF `base` folder, rename the original `gamex86.dll` to
   **`oldgamex86.dll`**.
2. Drop this project's built **`gamex86.dll`** into `base` beside it.
3. Start the server as usual.

Diagnostics go to the server console via `gi.dprintf` (and `User/sof.log` with
`logfile 1`). Routine feature chatter is off by default (opt-in, e.g.
`_sofbuddy_clamp_notify_ms`).

---

## Cvars

### How to set them

| Where | How | Use for |
|---|---|---|
| **Command line** | `+set _sofbuddy_hashmap 1` | Anything marked **load-time** below — these are read once and never again |
| **Server config** | `set _sofbuddy_cmdpark 1` / `set _sofbuddy_cmdpark_reserve_ms 5` | Normal tuning; put it in the config your server already runs at startup |
| **Live console / rcon** | `_sofbuddy_tickpace 0` | Anything marked **live** — takes effect on the next frame, no restart |

Two properties in the tables below matter:

- **`ARCHIVE`** — the engine writes the value into your config when it saves.
- **`NOSET`** — the engine refuses `set` from the console. Every output cvar is
  `NOSET`: they are readouts, not settings, and writing to them is meaningless.

> **A cvar only exists if its feature is compiled in.** Features are selected at
> **build** time from `src/features/features.yaml`, not at runtime. If a cvar
> below does not exist on your server, its feature was built out.

### Stability tiers and branches

Every feature has a `tier` in `src/features/features.yaml`. The branch selects
which tiers are compiled:

| Branch | Profile | Feature set |
|---|---|---|
| `master` | `stable` | stable only |
| `unstable` | `unstable` | stable + unstable |
| `experimental` | `experimental` | stable + unstable + experimental |

The code is shared; only the profile changes. `SOF_BUDDY_PROFILE=...` or
`./scripts/build.sh --profile ...` overrides the branch default.

| Tier | Meaning | Features |
|---|---|---|
| stable | Production-safe, well-scoped | `stufftext`, `print_guard`, `sv_tracktime`, `clsv_pipe`, `minigames`, `profiles`, `skinteam_quiet`, `mod_loader` |
| unstable | Behaviour-changing, still moving | `cpu_optimizations`, `reliable_defer`, `ctf_spawn`, `server_demo`, `telemetry` |
| experimental | Deep engine/gameplay changes with unpredictable side effects | — (none currently) |

`unstable` features are deliberately **disabled on master**; `experimental`
features are also **disabled on unstable**. The `cpu_optimizations` bundle
overrides the tick loop, command drain, allocator and socket paths; it is the
usual suspect for movement glitches. Plan:
[`src/features/cpu_optimizations/README.md`](src/features/cpu_optimizations/README.md)

Each feature's description lives in `src/features/<name>/SUMMARY.md`. Print
every build with its full feature list and descriptions:

```bash
./scripts/list-features.sh
```

---

### Feature switches

**Settings** (you set these):

| Cvar | Default | When read | Flags | What it does |
|---|:---:|:---:|:---:|---|
| `_sofbuddy_cpuopt` | `1` | live | `ARCHIVE` | Master off-switch for every `cpu_optimizations` module. Hashmap/zpool only honour it at `GameDllLoaded` |
| `_sofbuddy_cmdpark_strict` | `0` | live | `ARCHIVE` | Tick first: park inter-tick inserts, move every pre-frame queue aside, run everything post-tick. Highclamp / lowclamp violations log one console line. Off by default with `_sofbuddy_cmdpark` |
| `_sofbuddy_strict_exit` | `0` | live | `ARCHIVE` | Quit on a strict violation instead of logging and continuing |
| `_sofbuddy_tickpace` | `1` | live | `ARCHIVE` | Tick pacing: settle + optional spin onto the 100 ms boundary |
| `_sofbuddy_cmdpark` | `0` | live | `ARCHIVE` | Park every `cmd_text` insert in the reserve window; drip after the tick. Opt-in because it changes command ordering/timing |
| `_sofbuddy_hashmap` | `1` | **load-time** | `ARCHIVE` | Replace the engine's cvar/command/alias linked lists with hash maps. Read once at game-DLL load; `+set 0` to skip |
| `_sofbuddy_cbuf_insert` | `1` | live | `ARCHIVE` | Shift the command buffer in place instead of round-tripping it through the zone allocator |
| `_sofbuddy_zpool` | `0` | **load-time** | `ARCHIVE` | Recycle zone allocations. Read once at game-DLL load; `+set 1` to opt in |
| `_sofbuddy_custom_respawn` | `1` | live | — | CTF spawn selection: pick the team spawn farthest from the nearest living enemy, avoiding teammates |
| `_sofbuddy_stufftext` | `1` | live | `ARCHIVE` | Server console command `stufftext`: send `svc_stufftext` to clients |
| `_sofbuddy_reldef` | `1` | live | `ARCHIVE` | Queue server→client reliable staging so bursty prints/stufftext do not coalesce into one blob. Bypassed during connect (`state < cs_spawned`) |
| `_sofbuddy_svdemo` | `1` | live | `ARCHIVE` | Master switch for the server-side state-demo recorder |
| `_sofbuddy_svdemo_auto` | `0` | live | `ARCHIVE` | Start automatically when a spawned, non-spectator player shows real play (movement, damage or a frag) |
| `_sofbuddy_svdemo_entities` | `1` | live | `ARCHIVE` | Include player `entity_state_t` (body/model/effects) |
| `_sofbuddy_svdemo_interval` | `1` | live | `ARCHIVE` | Record every Nth server frame (1 = every tick) |
| `_sofbuddy_svdemo_max_mb` | `64` | live | `ARCHIVE` | Per-file size cap; `0` = unlimited |
| `_sofbuddy_svdemo_dir` | `demos` | live | `ARCHIVE` | Directory under the engine userdir |
| `_sofbuddy_mods` | `1` | live | `ARCHIVE` | Runtime WASM mod loader master switch (`mods/<id>/mod.yaml`) |
| `_sofbuddy_mods_dir` | `mods` | load/reload | `ARCHIVE` | Mods directory under the engine userdir |
| `_sofbuddy_example_enabled` | `1` | live | — | Template feature, for developers. Not built by default |

The `cpu_optimizations` rows (`_sofbuddy_cpuopt`, `_sofbuddy_cmdpark*`,
`_sofbuddy_tickpace`, `_sofbuddy_hashmap`, `_sofbuddy_cbuf_insert`,
`_sofbuddy_zpool`), `_sofbuddy_custom_respawn`, `_sofbuddy_reldef`, and
`_sofbuddy_svdemo*` only exist in **unstable and experimental** builds.
`_sofbuddy_example_enabled` never ships.

`clamp_monitor` has no on/off switch — it is pure measurement and always
active when built in. `_sofbuddy_cmdcost` is opt-in; handlers are only patched
while live timing is enabled (`1`), and spin/bench never leaves wraps installed.
set `1` to time handlers without touching tick pacing.

---

### Runtime mods — `mod_loader`

Server-side mods live in `<userdir>/mods/<id>/` (`mod.yaml` + `mod.wasm`).
Each mod runs in its own sandboxed **WASM** runtime (wasm3) with bounded
linear memory, a time budget, namespaced cvars (`_sofm_<encoded-id>__<encoded-key>`),
per-mod storage and named game events. Mods cannot install detours or touch
engine addresses; the host ABI is a flat C-style interface importable from
Rust, C/C++, Zig or WAT.

- Admin: `sofbuddy_mods list`, `sofbuddy_mods reload`
- Mod commands: `sofbuddy_mod <id> <name> [args...]`
- Guide and example: [`mods/MOD_GUIDELINES.md`](mods/MOD_GUIDELINES.md),
  [`mods/example_hello/`](mods/example_hello/) (`mod.wat` + `mod.wasm`)

---

### Tick pacing — `tick_pacing`

Server ticks are supposed to run every 100 ms. The engine samples its clock
*before* running the console command buffer, so a tick whose boundary passes
during heavy sofplus scripting is not noticed until the whole loop has gone
round again. This feature closes that gap.

**Settings** (you set these) — all `ARCHIVE`, all read live, all clamped to the ranges shown:

| cvar | default | range | what it does |
|---|:---:|:---:|---|
| `_sofbuddy_tickpace_spin_ms` | `2` | 0 – 20 | When a tick is due within this many ms, skip WinMain's `Sleep(1)` so the next clock sample lands on the boundary instead of sleeping past it. `0` = stock sleep behaviour. Dedicated servers only |

**Gauges** (read-only; the DLL writes them):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_tickpace_late_avg` | ms | Rolling mean tick lateness |
| `_sofbuddy_tickpace_saved` | count | Ticks whose boundary passed mid-drain and were caught this loop |

Details: [`src/features/cpu_optimizations/tick_pacing/README.md`](src/features/cpu_optimizations/tick_pacing/README.md)

---

### Command-buffer parking — `cmdtext_parking`

Parks every `cmd_text` insert (console, `.COMMAND`, `clc_stringcmd`, timers,
`Cbuf_AddText` / `InsertText` / `ExecuteText` insert+append) when the tick is
inside the reserve window, and moves the queued buffer aside instead of
running it on the boundary. Drips one fitting chunk per later sub-tick, plus
one chunk after every fired tick. **Off by default**; opt in with
`_sofbuddy_cmdpark 1` because it changes command order/timing.

**Settings** (you set these):

| cvar | default | range | what it does |
|---|:---:|:---:|---|
| `_sofbuddy_cmdpark_reserve_ms` | `0` | 0 – 50 | Move queue aside + park inserts when the tick is within this many ms. `0` = stock |

**Gauges** (read-only; the DLL writes them):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_cmdpark_cbuf_max` | ms | Worst drain |
| `_sofbuddy_cmdpark_defers` | count | Pre-frame queues moved aside |
| `_sofbuddy_cmdpark_cbuf_cursize` | bytes | Current 8 KB occupancy |
| `_sofbuddy_cmdpark_cbuf_fill_max` | bytes | Peak 8 KB occupancy |

Details: [`src/features/cpu_optimizations/cmdtext_parking/README.md`](src/features/cpu_optimizations/cmdtext_parking/README.md)

---

### Console command cost — `cmd_cost`

Times each `Cmd_ExecuteString` against the sofplus command catalog (from
`sofplus-cursor-rules`). `cmdcost::PredictMs()` is the EMA after four samples
— unused by tick pacing yet.

**Settings** (you set these): `_sofbuddy_cmdcost` (default `0`; set `1` to enable live timing and wrap handlers).

**Gauges** (read-only; the DLL writes them): `_sofbuddy_cmdcost_max` / `_name`,
`_sofbuddy_cmdcost_ema` / `_ema_name`, `_sofbuddy_cmdcost_n`.

Details: [`src/features/cpu_optimizations/cmd_cost/README.md`](src/features/cpu_optimizations/cmd_cost/README.md)

---

### Clamp monitoring — `clamp_monitor`

Measures the two ways the engine's clock gets forcibly corrected. They are
opposite failures and mean different things.

- **highclamp** — the server fell behind and the engine *deletes* the time it
  owed. This is a load gauge. Non-zero means starvation.
- **lowclamp** — the server clock ended up more than a whole tick *behind* game
  time and the engine jumps it forward, *inventing* the difference. On a running
  map this should be zero. Non-zero means something is moving the clock outside
  the normal tick path.

**Settings** (you set these) — all `ARCHIVE`, read live:

| cvar | default | what it does |
|---|:---:|---|
| `_sofbuddy_clamp_notify_ms` | `0` | Log a line when a single clamp deletes at least this many ms. `0` = off (opt-in). At most one line per second |
| `_sofbuddy_clamp_log_file` | `0` | Append every recorded clamp to `sof_buddy-highclamps.txt` (`[timestamp] hostport=<port> <reason>`). `0` = off (opt-in). Independent of strict |
| `_sofbuddy_clamp_window` | `2` | Rolling window in seconds for the average below. Rounded to whole ticks, capped at 16 s |
| `_sofbuddy_clamp_broadcast_ms` | `0` | Tell **all connected players** the server is lagging when the rolling average reaches this. `0` = off. Opt-in, because it is player-visible |
| `_sofbuddy_clamp_broadcast_interval` | `30` | Minimum seconds between those broadcasts |

**Gauges** (read-only; the DLL writes them):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_highclamps` | count | Highclamp events since boot |
| `_sofbuddy_clamp_avg` | ms | Rolling average of per-tick lost ms |
| `_sofbuddy_clamp_last` | ms | Lost on the most recent tick (`0` if clean) |
| `_sofbuddy_clamp_lost_ms` | ms | Cumulative ms deleted since boot |
| `_sofbuddy_lowclamps` | count | Lowclamp events since boot |
| `_sofbuddy_lowclamp_checks` | count | Frames the lowclamp test ran — denominator for a zero |
| `_sofbuddy_lowclamp_gained_ms` | ms | Cumulative ms the engine invented |
| `_sofbuddy_lowclamp_worst` | ms | Biggest single forward jump |

**Reading a zero.** `_sofbuddy_lowclamps 0` is only meaningful alongside
`_sofbuddy_lowclamp_checks`. That counter counts `SV_Frame`s, not ticks, so on a
live dedicated server it should climb by **hundreds per second**. If it is
stuck at `0`, the measurement is not running and the zero means nothing.

Details: [`src/features/cpu_optimizations/clamp_monitor/README.md`](src/features/cpu_optimizations/clamp_monitor/README.md)

---

### Command buffer inserts — `cbuf_insert`

sofplus scripting calls `Cbuf_InsertText` constantly, and the stock
implementation copies the entire queued buffer out to the heap and back on
every call. This shifts it in place instead.

**Ships on** (`_sofbuddy_cbuf_insert 1`). Measurement still runs in both
states for A/B.

**Settings** (you set these): `_sofbuddy_cbuf_insert` (default `1`).

**Gauges** (read-only; the DLL writes them; at most 10×/second):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_cbuf_insert_us` | µs | Time inside `Cbuf_InsertText`. The A/B number |
| `_sofbuddy_cbuf_insert_bytes` | bytes | Queued text shifted |
| `_sofbuddy_cbuf_insert_max` | bytes | Largest buffer at insert. Small ⇒ skip |
| `_sofbuddy_cbuf_inserts` | count | Total calls |
| `_sofbuddy_cbuf_insert_slow` | count | Fell back to the engine |

Details: [`src/features/cpu_optimizations/cbuf_insert/README.md`](src/features/cpu_optimizations/cbuf_insert/README.md)

---

### Server-side stufftext — `stufftext`

Sends `svc_stufftext` to clients from the server console (or via rcon):

```
stufftext <slot|all|name> <command...>
```

`slot` is the 0-based client slot, `all` hits every connected client, and
anything else matches the first client whose userinfo `name` contains it
(case-insensitive). `command...` is stuffed into the client's console buffer
(a trailing `\n` is appended when missing) via the stock
`WriteByte(svc_stufftext)` + `WriteString` + `unicast` sequence.

**Settings** (you set these): `_sofbuddy_stufftext` (default `1`).

**Gauges** (read-only; the DLL writes them):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_stufftext_sent` | count | Clients successfully stuffed |
| `_sofbuddy_stufftext_errors` | count | Failed / rejected invocations |

`stufftext_reconnect <slot>` (strictly numeric, plus `stufftext_reconnect
cancel`) runs a chained reconnect for one slot: attractloop set (read-back
verified) + connect-refusal neutered → stuff `reconnect` → stuff `echo
Welcome to SoF Buddy - enjoy your stay!` once the slot is seen reconnecting
→ refusal and flag restored → stuff `reconnect` to the target when still
present plus any other slot that entered connecting under the lock.

Details: [`src/features/stufftext/README.md`](src/features/stufftext/README.md)

---

### Dictionary hashing — `hash_lookup`

SoF inherits Quake 2's cvars, commands and aliases as **linked lists**. Every
cvar read, every cvar write and every console command walks a list and
`strcmp`s each node. That is fine for a client with a human at the keyboard; it
is not fine for a server running sofplus scripting, which does thousands of
these per tick.

`_sofbuddy_hashmap 1` (the default) turns all three into hash maps. It is
**load-time only** — `+set _sofbuddy_hashmap 0` to skip.

Details: [`src/features/cpu_optimizations/hash_lookup/README.md`](src/features/cpu_optimizations/hash_lookup/README.md)

---

### Reliable staging — `reliable_defer`

On a dedicated server (`maxclients > 1`) the engine's reliable staging buffer is
**1400 bytes** (`msgMaxsize` 1384). Stock coalesces every `bprintf`, stufftext,
and configstring that lands in `client->netchan.message` in the same tick — or
while an earlier reliable is still unacked — into **one** byte stream per UDP
packet. Bursts can overflow staging or crowd out the entity frame.

`reliable_defer` hooks `SZ_Write` and `MSG_WriteByte` / `Short` / `Long` /
`String`, classifies each append, and queues deferred blobs in buddy memory.
One blob drips into `message` per client per tick when the reliable lane is
open. Connect/join traffic (`client->state < cs_spawned`) always passes
through stock. Read-only gauges: `_sofbuddy_reldef_queued`, `_dripped`,
`_dropped`, `_capture_bytes`, `_oldest_wait`.

**Settings** (you set these) — all `ARCHIVE`, read live:

| cvar | default | what it does |
|---|:---:|---|
| `_sofbuddy_reldef` | `1` | Master enable. `0` = stock coalescing |
| `_sofbuddy_reldef_reserve` | `256` | Staging headroom floor (bumped to `msgMaxsize/8` when larger) |
| `_sofbuddy_reldef_frame_reserve` | `0` | Wire headroom for frame+datagram; `0` = `buffersize/2` |
| `_sofbuddy_reldef_one_per_tick` | `0` | Capture every write (fragile; leave off unless tuning) |
| `_sofbuddy_reldef_max_queue` | `32` | Max queued blobs per client |
| `_sofbuddy_reldef_max_queue_bytes` | `262144` | Max queued bytes per client |

Details: [`src/features/reliable_defer/README.md`](src/features/reliable_defer/README.md)

---

### Print bounds — `print_guard`

Bounds engine paths that `vsprintf` into fixed stack buffers (`SV_BroadcastPrintf`,
`PF_cprintf`, macro expand, `Cbuf_Execute` drains). Without it, long SoFPlus
output (e.g. `sp_sv_print_broadcast #~out` after thousands of `sp_sc_cvar_append`)
can smash the stack.

**On when built** — no master switch. Scripter-facing limits:

| cvar | default | SoFPlus command |
|---|:---:|---|
| `_sofbuddy_printguard_broadcast_max` | `999` | `sp_sv_print_broadcast #~cvar` |
| `_sofbuddy_printguard_client_max` | `999` | `sp_sv_print_client <slot> #~cvar` (slot 0-99) |

Details: [`src/features/print_guard/README.md`](src/features/print_guard/README.md)

---

### Client frametime tracking — `sv_tracktime`

`usercmd_t.msec` is the client's own claim of how long its frame took, and the
server takes it at face value. `sv_tracktime` compares that claim against the
`clc_move` rate the server actually received, per slot, and reports whether the
average frametime looks real. Measurement only — it never kicks, clamps or
rewrites anything.

```
sv_tracktime                 table for every slot
sv_tracktime <slot>          window + total for one slot
sv_tracktime_reset [slot|all]
```

Output goes straight to the server console — no `developer 1` needed.

```
[tracktime]  sl  name              frames   sum_ms  avg_ms claim_fps  real_fps     drift  verdict
[tracktime]   0  Grim               256      4352  17.00     58.8      59.9     -1.8%  ok
[tracktime]   1  fastguy            256       256   1.00    1000.0      59.9  +1569.4%  MSEC-LOW
```

`MSEC-LOW` = claims more frames/s than it sends, `MSEC-HIGH` = claims fewer,
`no-data` = not enough samples yet.

**Settings** (you set these) — all `ARCHIVE`, read live:

| cvar | default | what it does |
|---|:---:|---|
| `_sofbuddy_tracktime` | `1` | Master switch. `0` stops measuring; last figures stay readable |
| `_sofbuddy_tracktime_tolerance` | `20` | Allowed \|drift\| in percent before a slot is called out (`0` = any deviation) |
| `_sofbuddy_tracktime_window` | `256` | Rolling window in samples (32–256) |
| `_sofbuddy_tracktime_min` | `30` | Samples required in the window before any verdict |

**Gauges** (read-only; the DLL writes them):

| cvar | unit | what it tells you |
|---|---|---|
| `_sofbuddy_tracktime_frames` | count | usercmds tracked since boot (spawned slots only) |
| `_sofbuddy_tracktime_suspect` | slots | Slots currently called out |
| `_sofbuddy_tracktime_worst_drift` | % | Worst \|drift\| among them |

Details: [`src/features/sv_tracktime/README.md`](src/features/sv_tracktime/README.md)

---

### Server-side state demos — `server_demo`

Records each client's finished `player_state_t` (200 bytes) and, optionally,
the player edict's `entity_state_t` (116 bytes) after `ClientEndServerFrame`
has run `G_SetStats`. This is a **state** demo, not a `.dm2`: no network
packets, no protocol dependency. It is the capture half of the replay system
and is intended for a web renderer, analysis, and a future hosted replay
server. See [`docs/REPLAY_SYSTEM.md`](docs/REPLAY_SYSTEM.md) for the playback
plan and why Q2's `attractloop` is a playback primitive rather than a replay
service.

```
svdemo_start [name]     start (default: <map>_YYYYMMDD_HHMMSS.sbd)
svdemo_stop             write END, flush, close
svdemo_status           file, map, frame range, bytes, client-frames
svdemo_mark <text...>   insert a highlight at the current frame
svdemo_flush            flush the 64 KiB buffer now
svdemo_roster           re-emit every slot's roster entry next tick
svdemo_director [N|off] during demomap: one spectator directs every camera
```

Files are written to `<userdir>/<dir>/<name>.sbd`. Roster userinfo redacts
`team_red_blue` and password-like keys before storage (older recordings may
still contain credentials and must not be published), active demomap playback
stops on a map mismatch, and player `svdemo_pick` is opt-in
(`_sofbuddy_svdemo_demomap_anyplayer` defaults to `0`). A client-frame is 328
bytes with entity state (≈26 KB/s at 8 clients, 10 Hz); the default 64 MiB cap
is about 40 minutes at that rate. In production, `sof-db-demosync` on the
collector host pulls finished files over SSH and stores them in
`sof-db-backend` for the `/demos` viewer; no database or network I/O runs in
the game process.

The `.sbd` replay viewer lives in the separate
[**sofbuddy-tools**](https://github.com/d3nd3/sofbuddy-tools/tree/master/public/replay)
project: top-down trajectories, a flat first-person camera, and a WebGL2 3D
mode with real `.m32` textures, lightmaps and skyboxes from a dropped
`pak0.pak`. Drag a `.sbd`, `.bsp` and `.pak` in, or open `?sample=1` to see the
synthetic demo.

Details and the versioned chunk layout:
[`src/features/server_demo/README.md`](src/features/server_demo/README.md)

---

### Native telemetry — `telemetry`

Writes structured match data for `sof-db-backend` as JSONL. The lean profile
covers session and map lifecycle, connect/disconnect, spectator enter/leave,
team changes, map-end player stats and per-weapon frags/deaths. Deaths,
periodic samples and per-weapon accuracy aggregates are opt-in via
`_sofbuddy_telemetry_events`; flag captures are on by default because the
deciding cap must be counted natively. Accuracy (`32`) is an aggregate emitted
once per occupancy, not a per-shot stream.

```
set _sofbuddy_telemetry "1"
set _sofbuddy_telemetry_dir "telemetry/spool"
set _sofbuddy_telemetry_events "38"   # flags (2) + samples (4) + accuracy (32)
set _sofbuddy_telemetry_sample_sec "5"
```

`38` gives the backend match scoreboard a 5-second player-state timeline. Drop
bit `4` and use a longer cadence if storage is tight; historical matches cannot
be backfilled.

The game thread only serializes an event and appends it to a bounded queue. A
background writer owns the spool file, so a stalled disk or unreachable
collector never blocks a tick. Flag captures come from `ctf_base_touch`, not
from SoFPlus' `_sp_sv_info_num_flags_*`, so the deciding cap is counted even
when the SoFPlus counter misses it.

Player snapshots carry GUID, IP, ping and both current and total score. Active
playtime excludes spectator time, and a spectate round-trip does not erase the
score accumulated before it, so later player labelling and career averages see
only actual play. Per-weapon frags and deaths are aggregated from the real MOD
captured on `t_damage` Pre and resolved at `player_die` Post (not the damage
argument), then emitted once per occupancy using the same grouping as SoFPlus
`.stats`/`.statsall`. Accuracy is aggregated from `CWorldWeapons::attack` shots
and `t_damage` hits; the first valid enemy-player damage after a shot claims
the hit, so shotgun pellets and splash cannot exceed 100%.

```
telemetry_selftest     queue one synthetic session/map/player/flag sequence
```

Use `telemetry_selftest` only on an empty test server: it invents a match
rather than recording the live one. Files live under
`<userdir>/<dir>/session-<uuid>.jsonl` and are pulled by `sof-db-push` or an
SSH spool puller.

Details: [`src/features/telemetry/README.md`](src/features/telemetry/README.md),
[`docs/TELEMETRY.md`](docs/TELEMETRY.md), and the
[detailed-collection guide](docs/TELEMETRY_DETAIL.md) for the accuracy
aggregate, raw damage/weapon-fire plans, and safe testing.

---

## Recipes

**Is my server actually keeping up?**

```
_sofbuddy_highclamps          should stay 0
_sofbuddy_clamp_avg           should stay 0.00
_sofbuddy_cmdpark_cbuf_max    how bad the worst drain got
```

**Is the instrumentation even running?**

```
_sofbuddy_lowclamp_checks     must climb by hundreds per second
_sofbuddy_tickpace_saved      should be climbing on a busy server
```

**Is `cbuf_insert` worth enabling here?**

Run a representative busy period at `_sofbuddy_cbuf_insert 0`, note
`_sofbuddy_cbuf_insert_us` and `_sofbuddy_cbuf_inserts`; repeat at `1`; compare
microseconds per call. If `_sofbuddy_cbuf_insert_max` never gets large, skip it.

**Warn players when the server is struggling** (opt-in, player-visible):

```
set _sofbuddy_clamp_broadcast_ms 25
set _sofbuddy_clamp_broadcast_interval 60
```

**Log clamp events to the server console** (opt-in):

```
set _sofbuddy_clamp_notify_ms 5
```

**Clients fail to join with `Illegible server message` after enabling buddy**

First try a full server restart after deploying a new `gamex86.dll`. If it
persists, disable deferral live and reconnect:

```
set _sofbuddy_reldef 0
```

That restores stock reliable coalescing while you tune queue limits or report a
bug. Connect/join should already bypass deferral; this is the blunt fallback.

---

## Building

SoF's `gamex86.dll` is **32-bit x86**. The default toolchain is MinGW-w64
targeting i686, driven by CMake + Ninja.

```bash
sudo apt install cmake ninja-build g++-mingw-w64-i686 python3-yaml
sudo update-alternatives --set i686-w64-mingw32-g++ /usr/bin/i686-w64-mingw32-g++-posix
sudo update-alternatives --set i686-w64-mingw32-gcc /usr/bin/i686-w64-mingw32-gcc-posix
```

```bash
./scripts/build.sh              # Release -> build/gamex86.dll  (default)
./scripts/build.sh --debug      # Debug
./scripts/rebuild.sh            # clean, then build
./scripts/clean.sh              # rm -rf build/
```

Both modes share one build directory (`build/`, or `$BUILD_DIR`); switching
mode reconfigures it. CMake presets `mingw32-cross` (Debug) and
`mingw32-cross-release` (Release) do the same thing.

**Enabling and disabling features** is a tier edit in
`src/features/features.yaml` — set `tier: stable|unstable|experimental` and
rebuild. The selected branch/profile decides which tiers are compiled; CMake
globs only those feature directories, and the generator emits detours only for
their hooks, so nothing else needs touching. Use `enabled: false` only for a
feature that must stay off in every profile (the `example` template does this).

Release workflow: a `VERSION` bump pushed to `master`, `unstable`, or
`experimental` builds that branch with its profile and publishes a release
tagged `v<VERSION>-<profile>-build<N>`. The zip contains `features.txt` so the
compiled feature set is auditable. The `VERSION` gate still applies per branch.

The three release branches share one history. After changing and committing
master, fast-forward the other refs instead of maintaining separate feature
lists:

```bash
scripts/sync-branches.sh
```

`scripts/sync-branches.sh` fast-forwards local `unstable` and `experimental`
to `master` (refusing a non-fast-forward move), pushes all three, and verifies
the origin refs; pass `--no-push` for a local-only sync. Both CI and
`scripts/deploy-branches.sh` refuse to build/deploy if the three branches do
not resolve to the same commit.

`scripts/deploy-branches.sh` has no options: it fetches origin, checks that
the three branches are on one commit, builds each branch in a temporary
worktree with the matching profile, backs up and uploads the DLLs, verifies
the remote checksums, restarts the per-server services (`sof_winserver1.service`,
`sof_winserver2.service`, `sof_winserver3.service`), and removes the temporary
worktrees on exit.
It refuses a branch that predates the tier/profile system, because such a
branch would silently ignore `SOF_BUDDY_PROFILE` and deploy the old default
feature set.

### Tests

Host-side test suites, no server and no Wine required — they build each
feature's real translation units for the host against stub headers and drive
them with a transcription of the engine's own loop:

```bash
tools/tests/tick_pacing/run.sh
tools/tests/cmdtext_parking/run.sh
tools/tests/clamp_monitor/run.sh
tools/tests/cbuf_insert/run.sh
tools/tests/cmd_cost/run.sh
tools/tests/reliable_defer/run.sh
tools/tests/print_guard/run.sh
tools/tests/tictactoe/run.sh
tools/tests/sv_tracktime/run.sh
tools/tests/server_demo/run.sh

SWEEP=1 tools/tests/tick_pacing/run.sh   # 6048-config clamp sweep
```

---

## Developing

- **[`NEW_FEATURE.md`](NEW_FEATURE.md)** — step-by-step guide to adding one.
- **[`docs/DETOUR_SYSTEM.md`](docs/DETOUR_SYSTEM.md)** — how `detours.yaml`,
  `hooks.json`, `pointers.json` and `callbacks.json` fit together, including
  override semantics.
- **[`docs/TELEMETRY.md`](docs/TELEMETRY.md)** — implemented native telemetry
  hook/data map and the decision to use native hooks over SoFPlus cvar polling.
- **[`docs/HITBOXES_AND_DECAPITATION.md`](docs/HITBOXES_AND_DECAPITATION.md)** —
  gore-zone damage scales, when a head is severed, and the Widowmaker
  hair-bolt-on hitbox quirk.
- **[`docs/WINE_CPU.md`](docs/WINE_CPU.md)** — the Wine `SoF.exe` module-probe
  CPU hot spot and the cached `Buddy_EngineModule()` fix.
- **[`docs/DEMO_DIRECTOR.md`](docs/DEMO_DIRECTOR.md)** — the shared demomap
  director (`svdemo_director`) and the hidden-POV helper note.
- **SoF1 game SDK** (if you legally have it) — optional local reference only;
  place under `reference/engine/`. Not shipped in this repo and not compiled.

Behaviour changes are made by **detouring** code inside `oldgamex86.dll`, so
`GameDll` symbols in `detours.yaml` resolve against that image, not against the
shim.
