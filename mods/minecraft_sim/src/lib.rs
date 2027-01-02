// minecraft_sim — a tiny Minecraft-like voxel simulator for sof_buddy_server.
// Freestanding Rust (no_std, no WASI, no allocator) compiled to wasm32.
//
// Build:
//   rustc --edition=2021 --target wasm32-unknown-unknown --crate-type=cdylib \
//     -O -C panic=abort -C lto=fat -C opt-level=z src/lib.rs -o mod.wasm

#![no_std]

use core::arch::wasm32::unreachable;
use core::panic::PanicInfo;

#[panic_handler]
fn panic(_: &PanicInfo) -> ! {
    unreachable()
}

#[link(wasm_import_module = "buddy")]
extern "C" {
    fn log(ptr: *const u8, len: u32);
    fn broadcast(level: i32, ptr: *const u8, len: u32);
    fn hud(handle: i32, ptr: *const u8, len: u32) -> i32;
    fn players(out: *mut u8, cap: i32) -> i32;
    fn player_origin(handle: i32, out: *mut u8) -> i32;
    fn storage_get(key: *const u8, klen: u32, out: *mut u8, cap: u32) -> i32;
    fn storage_set(key: *const u8, klen: u32, val: *const u8, vlen: u32) -> i32;
    fn every(ms: i32, cb: i32) -> i32;
    fn cancel(handle: i32) -> i32;
    fn subscribe(ev: i32) -> i32;
    fn register_command(name: *const u8, len: u32) -> i32;
    fn cvar_get(key: *const u8, len: u32) -> f64;
    fn command_arg(index: i32, out: *mut u8, cap: u32) -> i32;
}

const W: usize = 16;
const H: usize = 16;
const D: usize = 16;
const N: usize = W * H * D;

const AIR: u8 = 0;
const GRASS: u8 = 1;
const DIRT: u8 = 2;
const STONE: u8 = 3;
const WOOD: u8 = 4;
const LEAVES: u8 = 5;
const WATER: u8 = 6;
const SAND: u8 = 7;
const GLASS: u8 = 8;
const LAVA: u8 = 9;

const TIMER_CB: i32 = 7;

static mut WORLD: [u8; N] = [AIR; N];
static mut NEXT: [u8; N] = [AIR; N];
static mut LAYER: u8 = 255;
static mut SEED: u32 = 20250101;
static mut AUTO: bool = true;
static mut TICKS: u32 = 0;
static mut CMD_ID: i32 = -1;
static mut TIMER_HANDLE: i32 = -1;
static mut HUD_BUF: [u8; 1024] = [0; 1024];
static mut HUD_LEN: usize = 0;
static mut PLAYER_BUF: [u8; 64 * 48] = [0; 64 * 48];
static mut PLAYER_ORIGIN: [u8; 12] = [0; 12];
static mut ARGS: [[u8; 64]; 8] = [[0; 64]; 8];
static mut ARGLEN: [usize; 8] = [0; 8];

fn idx(x: usize, y: usize, z: usize) -> usize {
    (y * H + z) * W + x
}

fn world() -> &'static mut [u8; N] {
    unsafe { &mut *core::ptr::addr_of_mut!(WORLD) }
}
fn next_world() -> &'static mut [u8; N] {
    unsafe { &mut *core::ptr::addr_of_mut!(NEXT) }
}
fn hud_buf() -> &'static mut [u8; 1024] {
    unsafe { &mut *core::ptr::addr_of_mut!(HUD_BUF) }
}
fn player_buf() -> &'static mut [u8; 64 * 48] {
    unsafe { &mut *core::ptr::addr_of_mut!(PLAYER_BUF) }
}
fn args_buf() -> &'static mut [[u8; 64]; 8] {
    unsafe { &mut *core::ptr::addr_of_mut!(ARGS) }
}
fn arg_lens() -> &'static mut [usize; 8] {
    unsafe { &mut *core::ptr::addr_of_mut!(ARGLEN) }
}

fn set_block(x: i32, y: i32, z: i32, b: u8) {
    if x < 0 || y < 0 || z < 0 || x >= W as i32 || y >= D as i32 || z >= H as i32 {
        return;
    }
    world()[idx(x as usize, y as usize, z as usize)] = b;
}

fn hash2(x: u32, z: u32, seed: u32) -> u32 {
    let mut h = seed
        ^ x.wrapping_mul(374761393)
        ^ z.wrapping_mul(668265263);
    h = (h ^ (h >> 13)).wrapping_mul(1274126177);
    h ^ (h >> 16)
}

fn generate(seed: u32) {
    let w = world();
    *w = [AIR; N];
    for x in 0..W {
        for z in 0..H {
            let h = 4 + (hash2(x as u32, z as u32, seed) % 5) as usize;
            let low = h <= 5;
            for y in 0..h {
                let b = if y + 1 == h {
                    if low { SAND } else { GRASS }
                } else if y + 3 >= h {
                    DIRT
                } else {
                    STONE
                };
                w[idx(x, y, z)] = b;
            }
            if low {
                for y in h..6 {
                    w[idx(x, y, z)] = WATER;
                }
            }
            // a small glass pillar landmark
            if hash2(x as u32 + 31, z as u32 + 17, seed) % 149 == 0 {
                for y in h..(h + 3).min(D) {
                    w[idx(x, y, z)] = GLASS;
                }
            }
        }
    }
    // trees on grass above water
    for x in 2..(W - 2) {
        for z in 2..(H - 2) {
            if hash2(x as u32 + 99, z as u32 + 7, seed) % 31 != 0 {
                continue;
            }
            let mut top = 0usize;
            for y in 0..D {
                if w[idx(x, y, z)] != AIR {
                    top = y;
                }
            }
            if top + 4 >= D || w[idx(x, top, z)] != GRASS {
                continue;
            }
            w[idx(x, top + 1, z)] = WOOD;
            w[idx(x, top + 2, z)] = WOOD;
            for dx in -1i32..=1 {
                for dz in -1i32..=1 {
                    if dx == 0 && dz == 0 {
                        continue;
                    }
                    let nx = x as i32 + dx;
                    let nz = z as i32 + dz;
                    if nx >= 0 && nz >= 0 && nx < W as i32 && nz < H as i32 {
                        let p = idx(nx as usize, top + 3, nz as usize);
                        if w[p] == AIR {
                            w[p] = LEAVES;
                        }
                    }
                }
            }
            let p = idx(x, top + 3, z);
            if w[p] == AIR {
                w[p] = LEAVES;
            }
        }
    }
    // a few lava pockets under the surface
    for i in 0..8u32 {
        let x = (hash2(i, 5, seed) % W as u32) as usize;
        let z = (hash2(i, 9, seed) % H as u32) as usize;
        let y = 1 + (hash2(i, 13, seed) % 2) as usize;
        w[idx(x, y, z)] = LAVA;
    }
}

fn surface_of(x: usize, z: usize) -> usize {
    let w = world();
    for y in (0..D).rev() {
        if w[idx(x, y, z)] != AIR {
            return y;
        }
    }
    0
}

fn step_world() -> bool {
    let w = world();
    let nw = next_world();
    *nw = *w;
    let tick = unsafe {
        TICKS = TICKS.wrapping_add(1);
        TICKS
    };
    let mut changed = false;
    for y in 1..D {
        for z in 0..H {
            for x in 0..W {
                let b = w[idx(x, y, z)];
                if b == SAND {
                    let below = w[idx(x, y - 1, z)];
                    if below == AIR || below == WATER {
                        nw[idx(x, y, z)] = AIR;
                        nw[idx(x, y - 1, z)] = SAND;
                        changed = true;
                    }
                } else if b == WATER {
                    let below = w[idx(x, y - 1, z)];
                    if below == AIR {
                        nw[idx(x, y, z)] = AIR;
                        nw[idx(x, y - 1, z)] = WATER;
                        changed = true;
                    } else if below != WATER && (hash2(x as u32, z as u32, tick) & 3) == 0 {
                        let dir = (x + z + tick as usize) & 3;
                        let (nx, nz) = match dir {
                            0 => (x + 1, z),
                            1 => (x, z + 1),
                            2 => (x.wrapping_sub(1), z),
                            _ => (x, z.wrapping_sub(1)),
                        };
                        if nx < W && nz < H && w[idx(nx, y, nz)] == AIR {
                            nw[idx(nx, y, nz)] = WATER;
                            changed = true;
                        }
                    }
                }
            }
        }
    }
    if changed {
        *w = *nw;
    }
    changed
}

fn block_char(b: u8) -> u8 {
    match b {
        GRASS => b'g',
        DIRT => b'd',
        STONE => b'#',
        WOOD => b'T',
        LEAVES => b'^',
        WATER => b'~',
        SAND => b's',
        GLASS => b'G',
        LAVA => b'!',
        _ => b'.',
    }
}

fn block_id(name: &[u8]) -> Option<u8> {
    if name == b"air" { Some(AIR) }
    else if name == b"grass" { Some(GRASS) }
    else if name == b"dirt" { Some(DIRT) }
    else if name == b"stone" { Some(STONE) }
    else if name == b"wood" { Some(WOOD) }
    else if name == b"leaves" { Some(LEAVES) }
    else if name == b"water" { Some(WATER) }
    else if name == b"sand" { Some(SAND) }
    else if name == b"glass" { Some(GLASS) }
    else if name == b"lava" { Some(LAVA) }
    else { None }
}

fn floor_i32(v: f32) -> i32 {
    let i = v as i32;
    if v < i as f32 { i - 1 } else { i }
}

fn broadcast_msg(level: i32, msg: &[u8]) {
    unsafe { broadcast(level, msg.as_ptr(), msg.len() as u32); }
}

fn hud_clear() {
    unsafe { HUD_LEN = 0; }
}

fn hud_append(bytes: &[u8]) {
    let h = hud_buf();
    let len = unsafe { HUD_LEN };
    let take = if len + bytes.len() >= h.len() { h.len() - 1 - len } else { bytes.len() };
    let mut i = 0;
    while i < take {
        h[len + i] = bytes[i];
        i += 1;
    }
    unsafe { HUD_LEN = len + take; }
}

fn hud_int(mut n: i32) {
    if n < 0 {
        hud_append(b"-");
        n = -n;
    }
    let mut digits = [0u8; 12];
    let mut d = 0usize;
    if n == 0 {
        digits[0] = b'0';
        d = 1;
    } else {
        while n > 0 && d < digits.len() {
            digits[d] = b'0' + (n % 10) as u8;
            n /= 10;
            d += 1;
        }
    }
    let mut out = [0u8; 12];
    let mut i = 0;
    while i < d {
        out[i] = digits[d - 1 - i];
        i += 1;
    }
    hud_append(&out[..d]);
}

fn read_i32(arg: &[u8]) -> Option<i32> {
    if arg.is_empty() {
        return None;
    }
    let mut i = 0;
    let mut neg = false;
    if arg[0] == b'-' {
        neg = true;
        i = 1;
        if arg.len() == 1 {
            return None;
        }
    }
    let mut v: i32 = 0;
    while i < arg.len() {
        let c = arg[i];
        if c < b'0' || c > b'9' {
            return None;
        }
        v = v * 10 + (c - b'0') as i32;
        if v > 100000 {
            return None;
        }
        i += 1;
    }
    Some(if neg { -v } else { v })
}

fn render_hud_for(handle: i32) {
    hud_clear();
    hud_append(b"xv -105 yv -108 string \"MINECRAFT @ SOF  layer ");
    let layer = unsafe { LAYER };
    if layer == 255 {
        hud_append(b"surface");
    } else {
        hud_append(b"y=");
        hud_int(layer as i32);
    }
    hud_append(b"\" ");

    // Player position marker from the new host API.
    unsafe {
        let mut ok = false;
        if player_origin(handle, core::ptr::addr_of_mut!(PLAYER_ORIGIN) as *mut u8) != 0 {
            let fx = f32::from_le_bytes([PLAYER_ORIGIN[0], PLAYER_ORIGIN[1], PLAYER_ORIGIN[2], PLAYER_ORIGIN[3]]);
            let fy = f32::from_le_bytes([PLAYER_ORIGIN[4], PLAYER_ORIGIN[5], PLAYER_ORIGIN[6], PLAYER_ORIGIN[7]]);
            let gx = floor_i32(fx / 256.0) + 8;
            let gz = floor_i32(fy / 256.0) + 8;
            if gx >= 0 && gx < W as i32 && gz >= 0 && gz < H as i32 {
                ok = true;
                let _ = gx;
                let _ = gz;
            }
            render_rows(handle, gx, gz, ok);
            return;
        }
        render_rows(handle, 0, 0, false);
    }
}

fn render_rows(handle: i32, px: i32, pz: i32, has_player: bool) {
    let w = world();
    let layer = unsafe { LAYER };
    let mut z = 0usize;
    while z < H {
        hud_append(b"xv -105 yv ");
        hud_int(-88 + (z as i32) * 11);
        hud_append(b" string \"");
        let mut row = [b' '; W];
        let mut x = 0usize;
        while x < W {
            let y = if layer == 255 { surface_of(x, z) as i32 } else { layer as i32 };
            let b = if y >= 0 && y < D as i32 { w[idx(x, y as usize, z)] } else { AIR };
            let mut c = block_char(b);
            if has_player && x as i32 == px && z as i32 == pz {
                c = b'@';
            }
            row[x] = c;
            x += 1;
        }
        hud_append(&row);
        hud_append(b"\" ");
        z += 1;
    }
    hud_append(b"xv -105 yv 96 string \"mc map | mc set x y z block | mc gen | mc layer surface|0-15\"");
    let len = unsafe { HUD_LEN };
    let ptr = core::ptr::addr_of!(HUD_BUF) as *const u8;
    unsafe {
        hud(handle, ptr, len as u32);
    }
}

fn broadcast_hud() {
    let pb = player_buf();
    let count = unsafe { players(pb.as_mut_ptr(), pb.len() as i32) };
    let n = if count < 0 { 0 } else if count > 64 { 64 } else { count };
    let mut i = 0;
    while i < n {
        let off = (i as usize) * 48;
        let h = i32::from_le_bytes([pb[off], pb[off + 1], pb[off + 2], pb[off + 3]]);
        render_hud_for(h);
        i += 1;
    }
}

fn save_seed() {
    let seed = unsafe { SEED };
    let mut buf = [0u8; 16];
    let mut v = seed;
    let mut n = 0usize;
    if v == 0 {
        buf[0] = b'0';
        n = 1;
    } else {
        let mut rev = [0u8; 16];
        let mut d = 0usize;
        while v > 0 && d < rev.len() {
            rev[d] = b'0' + (v % 10) as u8;
            v /= 10;
            d += 1;
        }
        while n < d {
            buf[n] = rev[d - 1 - n];
            n += 1;
        }
    }
    unsafe {
        storage_set(b"seed".as_ptr(), 4, buf.as_ptr(), n as u32);
    }
}

fn read_args(argc: i32) -> usize {
    let n = if argc < 0 { 0 } else if argc > 8 { 8 } else { argc as usize };
    let a = args_buf();
    let lens = arg_lens();
    let mut i = 0;
    while i < n {
        let l = unsafe { command_arg(i as i32, a[i].as_mut_ptr(), 64) };
        lens[i] = if l > 0 { if l > 64 { 64 } else { l as usize } } else { 0 };
        i += 1;
    }
    n
}

fn arg_equals(index: usize, s: &[u8]) -> bool {
    let lens = arg_lens();
    if index >= lens.len() || lens[index] != s.len() {
        return false;
    }
    let a = args_buf();
    let mut i = 0;
    while i < s.len() {
        if a[index][i] != s[i] {
            return false;
        }
        i += 1;
    }
    true
}

fn arg_i32(index: usize) -> Option<i32> {
    let lens = arg_lens();
    if index >= lens.len() {
        return None;
    }
    let a = args_buf();
    read_i32(&a[index][..lens[index]])
}

#[no_mangle]
pub extern "C" fn mod_init() -> i32 {
    unsafe {
        subscribe(2); // client_begin
        CMD_ID = register_command(b"mc".as_ptr(), 2);
        if CMD_ID < 0 {
            let msg = b"minecraft_sim: could not register command";
            log(msg.as_ptr(), msg.len() as u32);
            return 1;
        }
        let mut sbuf = [0u8; 16];
        let sl = storage_get(b"seed".as_ptr(), 4, sbuf.as_mut_ptr(), 16);
        if sl > 0 {
            if let Some(v) = read_i32(&sbuf[..sl as usize]) {
                if v > 0 {
                    SEED = v as u32;
                }
            }
        }
        generate(SEED);
        let mut tick_ms = cvar_get(b"tick_ms".as_ptr(), 7) as i32;
        if tick_ms < 100 { tick_ms = 100; }
        if tick_ms > 60000 { tick_ms = 60000; }
        TIMER_HANDLE = every(tick_ms, TIMER_CB);
        let msg = b"minecraft_sim loaded: sofbuddy_mod minecraft mc help";
        log(msg.as_ptr(), msg.len() as u32);
        let boot = b"MINECRAFT simulator loaded. Commands: sofbuddy_mod minecraft mc help";
        broadcast_msg(1, boot);
    }
    0
}

#[no_mangle]
pub extern "C" fn mod_event(ev: i32, _a: i32, _b: i32, _c: i32, _d: i32) -> i32 {
    if ev == 2 {
        broadcast_hud();
        return 1;
    }
    0
}

#[no_mangle]
pub extern "C" fn mod_timer(id: i32) -> i32 {
    if id == TIMER_CB && unsafe { AUTO } {
        if step_world() {
            broadcast_hud();
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn mod_command(id: i32, argc: i32) -> i32 {
    if id != unsafe { CMD_ID } {
        return 0;
    }
    let n = read_args(argc);
    if n == 0 || arg_equals(0, b"help") {
        let msg = b"minecraft commands: help | map | gen [seed] | set X Y Z BLOCK | break X Y Z | layer surface|0-15 | step | auto on|off";
        broadcast_msg(1, msg);
        return 1;
    }
    if arg_equals(0, b"map") || arg_equals(0, b"render") || arg_equals(0, b"show") {
        broadcast_hud();
        return 1;
    }
    if arg_equals(0, b"gen") || arg_equals(0, b"generate") {
        let seed = if n >= 2 {
            arg_i32(1).unwrap_or(unsafe { SEED.wrapping_add(1) as i32 })
        } else {
            unsafe { SEED.wrapping_add(1) as i32 }
        };
        unsafe { SEED = if seed <= 0 { 1 } else { seed as u32 }; }
        generate(unsafe { SEED });
        save_seed();
        broadcast_hud();
        let msg = b"world generated";
        broadcast_msg(1, msg);
        return 1;
    }
    if arg_equals(0, b"set") {
        if n < 5 {
            let msg = b"usage: mc set X Y Z BLOCK";
            broadcast_msg(1, msg);
            return 1;
        }
        let x = arg_i32(1);
        let y = arg_i32(2);
        let z = arg_i32(3);
        if let (Some(x), Some(y), Some(z)) = (x, y, z) {
            let lens = arg_lens();
            let a = args_buf();
            let name = &a[4][..lens[4]];
            if let Some(b) = block_id(name) {
                set_block(x, y, z, b);
                broadcast_hud();
                return 1;
            }
        }
        let msg = b"set failed: X Y Z 0-15 and block air|grass|dirt|stone|wood|leaves|water|sand|glass|lava";
        broadcast_msg(1, msg);
        return 1;
    }
    if arg_equals(0, b"break") {
        if n >= 4 {
            if let (Some(x), Some(y), Some(z)) = (arg_i32(1), arg_i32(2), arg_i32(3)) {
                set_block(x, y, z, AIR);
                broadcast_hud();
                return 1;
            }
        }
        let msg = b"usage: mc break X Y Z";
        broadcast_msg(1, msg);
        return 1;
    }
    if arg_equals(0, b"layer") {
        if n >= 2 {
            if arg_equals(1, b"surface") {
                unsafe { LAYER = 255; }
                broadcast_hud();
                return 1;
            }
            if let Some(v) = arg_i32(1) {
                if v >= 0 && v < D as i32 {
                    unsafe { LAYER = v as u8; }
                    broadcast_hud();
                    return 1;
                }
            }
        }
        let msg = b"usage: mc layer surface|0-15";
        broadcast_msg(1, msg);
        return 1;
    }
    if arg_equals(0, b"step") {
        step_world();
        broadcast_hud();
        return 1;
    }
    if arg_equals(0, b"auto") {
        if n >= 2 {
            if arg_equals(1, b"on") {
                unsafe { AUTO = true; }
                return 1;
            }
            if arg_equals(1, b"off") {
                unsafe { AUTO = false; }
                return 1;
            }
        }
        let msg = b"usage: mc auto on|off";
        broadcast_msg(1, msg);
        return 1;
    }
    let msg = b"unknown minecraft command; try: sofbuddy_mod minecraft mc help";
    broadcast_msg(1, msg);
    1
}

#[no_mangle]
pub extern "C" fn mod_shutdown() {
    unsafe {
        if TIMER_HANDLE >= 0 {
            cancel(TIMER_HANDLE);
            TIMER_HANDLE = -1;
        }
    }
    let msg = b"minecraft_sim shutdown";
    unsafe { log(msg.as_ptr(), msg.len() as u32); }
}
