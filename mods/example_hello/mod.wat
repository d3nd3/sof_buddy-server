;; example_hello — minimal wasm mod for sof_buddy_server (API v1).
;; Build: wat2wasm mod.wat -o mod.wasm
(module
  (import "buddy" "log"           (func $log (param i32 i32)))
  (import "buddy" "broadcast"     (func $broadcast (param i32 i32 i32)))
  (import "buddy" "client_name"   (func $client_name (param i32 i32 i32) (result i32)))
  (import "buddy" "cvar_get"      (func $cvar_get (param i32 i32) (result f64)))
  (import "buddy" "cvar_set"      (func $cvar_set (param i32 i32 f64) (result i32)))
  (import "buddy" "storage_get"   (func $storage_get (param i32 i32 i32 i32) (result i32)))
  (import "buddy" "storage_set"   (func $storage_set (param i32 i32 i32 i32) (result i32)))
  (import "buddy" "after"         (func $after (param i32 i32) (result i32)))
  (import "buddy" "every"         (func $every (param i32 i32) (result i32)))
  (import "buddy" "subscribe"     (func $subscribe (param i32) (result i32)))
  (import "buddy" "register_command" (func $register_command (param i32 i32) (result i32)))
  (import "buddy" "command_arg"   (func $command_arg (param i32 i32 i32) (result i32)))
  (import "buddy" "event_string"  (func $event_string (param i32 i32 i32) (result i32)))

  (memory (export "memory") 1)

  ;; strings / static buffers
  (data (i32.const 1024) "example_hello loaded")
  (data (i32.const 1088) "interval")
  (data (i32.const 1104) "broadcast_enabled")
  (data (i32.const 1136) "hello")
  (data (i32.const 1152) "greeting")
  (data (i32.const 1184) "Hello from example_hello!")

  (global $cmd_hello (mut i32) (i32.const -1))
  (global $greet_len (mut i32) (i32.const 25))

  ;; mod_init() -> i32 (0 = ok)
  (func (export "mod_init") (result i32)
    (local $len i32)
    ;; subscribe to client_begin (event id 2)
    i32.const 2
    call $subscribe
    drop
    ;; register console command "hello"
    i32.const 1136
    i32.const 5
    call $register_command
    global.set $cmd_hello
    ;; restore saved greeting if any, else keep default; copy default to buffer 2048
    i32.const 2048
    i32.const 1184
    i32.const 25
    call $memcpy
    ;; load saved greeting from storage if present
    i32.const 1152
    i32.const 8
    i32.const 2048
    i32.const 128
    call $storage_get
    local.tee $len
    i32.const 0
    i32.ge_s
    if
      local.get $len
      global.set $greet_len
    end
    ;; log loaded
    i32.const 1024
    i32.const 20
    call $log
    ;; schedule every interval seconds (callback id 7), min 1s
    i32.const 1088
    i32.const 8
    call $cvar_get
    f64.const 1000
    f64.mul
    i32.trunc_f64_s
    i32.const 1000
    i32.lt_s
    if (result i32)
      i32.const 1000
    else
      i32.const 1088
      i32.const 8
      call $cvar_get
      f64.const 1000
      f64.mul
      i32.trunc_f64_s
    end
    i32.const 7
    call $every
    drop
    i32.const 0)

  (func $memcpy (param $dst i32) (param $src i32) (param $n i32)
    (local $i i32)
    block $done
      loop $loop
        local.get $i
        local.get $n
        i32.ge_u
        br_if $done
        local.get $dst
        local.get $i
        i32.add
        local.get $src
        local.get $i
        i32.add
        i32.load8_u
        i32.store8
        local.get $i
        i32.const 1
        i32.add
        local.set $i
        br $loop
      end
    end)

  ;; mod_event(event_id, a, b, c, d) -> i32
  (func (export "mod_event")
        (param $ev i32) (param $a i32) (param $b i32) (param $c i32) (param $d i32)
        (result i32)
    (local $n i32)
    local.get $ev
    i32.const 2
    i32.eq
    if
      ;; client_begin: broadcast the player's name
      local.get $a
      i32.const 4096
      i32.const 64
      call $client_name
      local.set $n
      local.get $n
      i32.const 0
      i32.gt_s
      if
        i32.const 0
        i32.const 4096
        local.get $n
        call $broadcast
      end
      i32.const 1
      return
    end
    i32.const 0)

  ;; mod_timer(callback_id) -> i32
  (func (export "mod_timer") (param $id i32) (result i32)
    local.get $id
    i32.const 7
    i32.eq
    if
      i32.const 1104
      i32.const 17
      call $cvar_get
      f64.const 0
      f64.ne
      if
        i32.const 0
        i32.const 2048
        global.get $greet_len
        call $broadcast
      end
    end
    i32.const 0)

  ;; mod_command(cmd_id, argc) -> i32
  (func (export "mod_command") (param $id i32) (param $argc i32) (result i32)
    (local $len i32) (local $idx i32) (local $got i32)
    local.get $id
    global.get $cmd_hello
    i32.eq
    if
      ;; if first arg is "set" (3 bytes s,e,t) and there is a second arg,
      ;; store it as the new greeting (only when it fits static buffer 2048)
      local.get $argc
      i32.const 2
      i32.ge_s
      if
        i32.const 0
        i32.const 3072
        i32.const 32
        call $command_arg
        local.set $len
        local.get $len
        i32.const 3
        i32.eq
        if
          i32.const 3072
          i32.load8_u
          i32.const 115 ;; 's'
          i32.eq
          if
            i32.const 3072
            i32.load8_u offset=1
            i32.const 101 ;; 'e'
            i32.eq
            if
              i32.const 3072
              i32.load8_u offset=2
              i32.const 116 ;; 't'
              i32.eq
              if
                ;; join args from index 1 onward into buffer 2048, separated by space
                i32.const 0
                local.set $len ;; current len
                i32.const 1
                local.set $idx ;; arg index
                block $args_done
                  loop $args_loop
                    local.get $idx
                    local.get $argc
                    i32.ge_s
                    br_if $args_done
                    local.get $len
                    i32.const 0
                    i32.gt_s
                    if
                      i32.const 2048
                      local.get $len
                      i32.add
                      i32.const 32
                      i32.store8
                      local.get $len
                      i32.const 1
                      i32.add
                      local.set $len
                    end
                    local.get $idx
                    i32.const 2048
                    local.get $len
                    i32.add
                    i32.const 128
                    local.get $len
                    i32.sub
                    call $command_arg
                    local.tee $got
                    i32.const 0
                    i32.lt_s
                    if
                      br $args_done
                    end
                    local.get $len
                    local.get $got
                    i32.add
                    local.set $len
                    local.get $idx
                    i32.const 1
                    i32.add
                    local.set $idx
                    br $args_loop
                  end
                end
                local.get $len
                i32.const 0
                i32.gt_s
                if
                  local.get $len
                  global.set $greet_len
                  i32.const 1152
                  i32.const 8
                  i32.const 2048
                  local.get $len
                  call $storage_set
                  drop
                end
              end
            end
          end
        end
      end
      ;; broadcast current greeting
      i32.const 0
      i32.const 2048
      global.get $greet_len
      call $broadcast
      i32.const 1
      return
    end
    i32.const 0)

  (func (export "mod_shutdown"))
)
