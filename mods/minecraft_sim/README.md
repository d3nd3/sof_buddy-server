# minecraft_sim

A freestanding Rust/WASM voxel sandbox for SoF, built on the `mod_loader` host
API. Everything lives inside WASM: a 16×16×16 world, terrain generation, trees,
water/sand simulation, HUD map rendering and command parsing.

## Commands

Server console / rcon:

```
sofbuddy_mod minecraft_sim mc help
sofbuddy_mod minecraft_sim mc map
sofbuddy_mod minecraft_sim mc gen [seed]
sofbuddy_mod minecraft_sim mc set <x> <y> <z> <block>
sofbuddy_mod minecraft_sim mc break <x> <y> <z>
sofbuddy_mod minecraft_sim mc layer surface|0-15
sofbuddy_mod minecraft_sim mc step
sofbuddy_mod minecraft_sim mc auto on|off
```

Blocks: `air grass dirt stone wood leaves water sand glass lava`.

`map`/`gen`/edits push a `svc_layout` HUD page to every connected player.
`@` marks each player's current column from `player_origin` (1 block = 256
SoF units; world center is the map origin). `tick_ms` in `mod.yaml` controls
the automatic physics timer (default 1500 ms); `auto off` pauses it.

## Build

```
cd mods/minecraft_sim
rustc --edition=2021 --target wasm32-unknown-unknown --crate-type=cdylib \
  -O -C panic=abort -C lto=fat -C opt-level=z src/lib.rs -o mod.wasm
```

Requires the `wasm32-unknown-unknown` Rust target and no WASI imports. Verify:

```
wasm-objdump -x mod.wasm | grep -A20 '^Import'
# all imports must be from module "buddy"
```
