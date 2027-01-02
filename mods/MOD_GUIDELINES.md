# WASM Mod Guidelines

Runtime mods are sandboxed **WebAssembly (WASM)** modules loaded by `mod_loader` through the vendored **wasm3** interpreter. Mods are fast, language-neutral (Rust, C, C++, Zig, WAT, ...), isolated from the server process, and reloadable from the console.

## Directory layout

```
<userdir>/
  mods/
    <id>/
      mod.yaml        # required manifest
      mod.wasm        # entry module (default; override with `entry`)
      ...             # private assets/data
  mod_store/
    <id>.cfg          # per-mod persistent storage (managed by host)
```

- Folder name must equal `id` in `mod.yaml`.
- `_sofbuddy_mods` (default `1`) enables the mod system; `_sofbuddy_mods_dir` (default `mods`) selects the mods directory under `<userdir>`.
- Admin commands: `sofbuddy_mods list`, `sofbuddy_mods reload`, `sofbuddy_mod <id> <command> [args...]`.

## Manifest (`mod.yaml`)

Small YAML subset: top-level scalars, inline or block lists, lists of mappings indented by 2 spaces. Tabs are not allowed. Unknown/duplicate keys are errors.

| Key | Rules |
| --- | --- |
| `id` | Required. `[a-z][a-z0-9_-]{0,31}`, must match folder. |
| `name` | Optional display name (defaults to `id`). |
| `version` | Required. 1–4 dot-separated numbers. |
| `api` | Required. Must be `1`. |
| `description` | Optional, max 512 bytes. |
| `entry` | Optional, default `mod.wasm`; relative path inside mod folder. |
| `memory_mb` | Optional, 1–64, default `8`. WASM linear-memory cap. |
| `enabled` | Optional bool, default `true`. |
| `permissions` | Optional list; absent = all granted. Allowed: `log`, `print`, `cvar`, `events`, `timers`, `storage`, `commands`, `entities`, `stufftext`. |
| `requires` | Optional dependencies: `id` or `id>=1.2.0` (`>=`, `>`, `<=`, `<`, `==`). |
| `conflicts` | Optional mod IDs that must not be loaded together. |
| `cvars` | List of `{key, default, flags}`. `key` is an identifier (1–32 chars); `default` must be numeric; `flags` is `archive` (default) or `plain`. |

Manifest cvars become engine cvars named `_sofm_<encoded-id>__<encoded-key>`, where every non-alphanumeric character is encoded as `_hh` (lowercase hex) and `__` separates id from key. Example: mod `example_hello` key `interval` → `_sofm_example_5fhello__interval`.

## Host ABI (API v1)

Modules import from the **`buddy`** module only. WASI is **not** available. All pointers are offsets into the module's linear memory; host functions validate ranges and trap on bad access. Integers are `i32`, floats `f64`.

### Exports

| Export | Signature | Required | Purpose |
| --- | --- | --- | --- |
| `mod_init` | `() -> i32` | yes | Register commands/events/timers, load state. Return `0` for success. |
| `mod_shutdown` | `() -> ()` | no | Stop timers/save state before unload. |
| `mod_event` | `(event_id, a, b, c, d: i32) -> i32` | if subscribed | Event callback. |
| `mod_timer` | `(callback_id: i32) -> i32` | if timers used | Timer callback. |
| `mod_command` | `(command_id, argc: i32) -> i32` | if commands used | Console command callback. |

### Imports (`buddy.*`)

```text
log(ptr, len)                              -> void
server_print(ptr, len)                     -> void
broadcast(level, ptr, len)                 -> void
client_print(handle, level, ptr, len)      -> void
center_print(handle, ptr, len)             -> void
stufftext(handle, ptr, len)                -> i32
stufftext_all(ptr, len)                    -> i32

players(out_ptr, out_cap)                  -> i32  (total active players)
client_name(handle, out_ptr, out_cap)      -> i32  (bytes written; -2 bad buffer)
client_team(handle)                        -> i32
client_health(handle)                      -> i32
client_slot(handle)                        -> i32  (slot-1)
client_userinfo(handle, key_ptr, key_len, out_ptr, out_cap) -> i32 (len, -1 missing)
hud(handle, layout_ptr, layout_len)         -> i32  (svc_layout page; len 0 clears)
player_origin(handle, out_ptr)              -> i32  (3 little-endian f32: x,y,z)
player_angles(handle, out_ptr)              -> i32  (3 little-endian f32: pitch,yaw,roll)

cvar_get(key_ptr, key_len)                 -> f64
cvar_set(key_ptr, key_len, value: f64)     -> i32
engine_cvar(name_ptr, name_len)            -> f64

storage_get(key_ptr, key_len, out_ptr, out_cap) -> i32  (full len, -1 missing)
storage_set(key_ptr, key_len, val_ptr, val_len) -> i32
storage_delete(key_ptr, key_len)           -> i32

after(ms, callback_id)                     -> i32  (timer handle, -1 if limit)
every(ms, callback_id)                     -> i32
cancel(handle)                             -> i32

subscribe(event_id)                        -> i32
register_command(name_ptr, name_len)       -> i32  (command id, -1 on error)
command_arg(index, out_ptr, out_cap)       -> i32  (during mod_command)
event_string(index, out_ptr, out_cap)      -> i32  (during mod_event; index 0)

now_ms()                                   -> f64
tick()                                     -> i32
```

`storage_get`, `client_userinfo`, `command_arg`, `event_string` and `client_name` write up to `out_cap` bytes. Pass `out_ptr=0, out_cap=0` for a size query where applicable. String keys/names have small fixed limits (64/96/32 bytes). `hud` sends a `svc_layout` page to one client and the host re-asserts `STAT_LAYOUTS` each server tick; it uses the `print` permission and overwrites the client layout (do not combine with minigames pages). `player_origin`/`player_angles` use the `entities` permission and write native little-endian f32 triples.

### `players()` record layout

`players()` writes an array of 48-byte records (little-endian):

| Offset | Type | Field |
| --- | --- | --- |
| 0 | i32 | edict handle (opaque; pass to `client_*` / `stufftext`) |
| 4 | i32 | slot (`0`-based) |
| 8 | i32 | team |
| 12 | i32 | health |
| 16 | 32 bytes | NUL-padded name |

### Events

| ID | Name | `a` | `b` | `c` | `d` | `event_string(0)` |
| ---: | --- | --- | --- | --- | --- | --- |
| 0 | `server_tick` | tick number | 0 | 0 | 0 | — |
| 1 | `game_loaded` | 0 | 0 | 0 | 0 | — |
| 2 | `client_begin` | edict handle | 0 | 0 | 0 | — |
| 3 | `client_disconnect` | edict handle | 0 | 0 | 0 | — |
| 4 | `client_userinfo` | edict handle | `1` if first call | 0 | 0 | userinfo string |
| 5 | `player_spawn` | edict handle | 0 | 0 | 0 | — |
| 6 | `player_die` | self | inflictor | attacker | damage | — |
| 7 | `flag_touch` | self | other | 0 | 0 | — |

Call `subscribe(id)` during `mod_init` to receive an event. The host only calls `mod_event` for subscribed events.

### Commands

Register in `mod_init`:

```c
int id = buddy_register_command("hello", 5); // -> command id
```

Invoke from server console: `sofbuddy_mod <id> hello [args...]`. During `mod_command(id, argc)`, read arguments with `command_arg(index, buf, cap)` (index 0 is first argument).

## Sandbox, limits and safety

- **Linear memory**: `memory_mb` caps WASM memory pages (initial pages must fit). No filesystem, sockets, processes or engine memory access exist inside WASM.
- **Execution budget**: every `mod_init`/event/timer/command call has a wall-clock deadline; loop counters are checked inside the interpreter and runaway loops trap and count as runtime errors.
- **Error isolation**: traps/bad pointers/permission violations are caught per mod; repeated runtime errors suspend that mod. A bad mod cannot crash the server.
- **Host-owned patching**: mods never install detours or write engine memory. Deep engine changes remain reviewed core C++ features.
- **Tolerances**: `mod_init` failure or `mod.wasm` parse/link failure logs a clear per-mod error and skips that mod only.

## Building a module

The module must be **freestanding WASM** (no WASI imports, no libc imports). Common targets:

- **WAT**: `wat2wasm mod.wat -o mod.wasm`
- **Rust**: `wasm32-unknown-unknown` with `#![no_std]` and no default host imports; export `mod_init` etc. with `#[no_mangle] pub extern "C" fn ...`
- **C/C++**: clang `--target=wasm32 -nostdlib -Wl,--no-entry -Wl,--export=mod_init ...` (no libc; implement small memory copies yourself or use wasm builtins)
- **Zig/AssemblyScript/TinyGo**: only if you can emit a module with **zero** non-`buddy` imports.

To verify imports: `wasm-objdump -x mod.wasm | grep import`. Any import outside module `"buddy"` is rejected at load.

## Example: `minecraft_sim`

`mods/minecraft_sim/` is a freestanding Rust `no_std` mod that simulates a
16×16×16 Minecraft-style voxel world inside WASM. It generates terrain, trees
and water, steps sand/water physics on a timer, renders a HUD map per player
(with `@` at the player's world position from `player_origin`), and exposes
`sofbuddy_mod minecraft_sim mc` commands (`help`, `map`, `gen [seed]`,
`set x y z block`, `break x y z`, `layer surface|0-15`, `step`, `auto on|off`).
See `mods/minecraft_sim/README.md`. Build with the `rustc` command at the top of
`src/lib.rs`; the compiled `mod.wasm` is checked in.

## Example: `example_hello`

`mods/example_hello/` contains `mod.yaml`, `mod.wat`, and its compiled `mod.wasm`:

- declares numeric cvars `interval` and `broadcast_enabled`
- logs on load
- broadcasts a greeting every `interval` seconds while enabled
- subscribes to `client_begin` and broadcasts the player's name
- registers `hello`; `sofbuddy_mod example_hello hello` broadcasts the greeting, and `... hello set <text...>` stores a new greeting in per-mod storage

Console:

```
sofbuddy_mods list
sofbuddy_mod example_hello hello
sofbuddy_mod example_hello hello set Welcome to the server!
```

## Sharing / installing

Copy the mod folder into `<userdir>/mods/<id>/`, ensure `mod.wasm` is built, then either restart or run `sofbuddy_mods reload`. Adding a new manifest cvar requires a server restart; other changes reload cleanly. Include source (`.wat`/Rust/C) alongside `mod.wasm`, note `requires`/`conflicts` in `description`, and bump `version` when behavior changes.
