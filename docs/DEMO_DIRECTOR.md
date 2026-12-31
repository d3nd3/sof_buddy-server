# Server demos: a director, and a clear view

Two additions for `svdemo_demomap`, tried on 31 Dec 2026 on a private server.

## Director

An admin names one player over rcon. Everybody who watches the demo then sees what that player's camera sees.

    status                    shows each player's number (the 0-based `num` column)
    svdemo_director 2         player 2 is the director
    svdemo_director off       every viewer has their own camera again
    svdemo_director           shows who it is

The director uses the normal controls: SPACE (`+use`) or `svdemo_pov_next`, `svdemo_pov_prev`, `svdemo_pov NAME`, and `svdemo_pause`, `svdemo_play`, `svdemo_rw 10`, `svdemo_ff 10`, `svdemo_speed 0.5`. The others get "the director has the camera" if they type these, and their SPACE does nothing. If the director leaves, every viewer has their own camera again.

The director has to be in the game as a spectator. `stufftext all svdemo_pov_next` does not work instead: SoFplus on the player's side blocks it ("Blocked server command").

Implemented in `src/features/server_demo/server_demo.cpp`, with `Com_Printf` added to its
`hooks/pointers.json`, and documented in the feature README/SPEC. Build with
`scripts/build.sh --profile unstable` (or `--profile experimental`). The tests in `tools/tests/server_demo` still pass.

Tried with two viewers: the second followed through ten switches in a row, its own keys did nothing, and both had their own camera again after `off`.

## The watched player is in front of the camera

The camera sits in the head of the player you watch, so their model covers the view. `/home/sof/cs-bombmode/hidepov.py PORT` hides that player for this viewer only; `hidepov.py PORT off` undoes it. Sounds should stay, because the player is still sent, marked with the engine's own "only for its sound" flag.

It changes the running server in memory (one jump at 0x2005bf92 in SoF-spsv.exe, where the engine puts together each viewer's picture), so it is gone after a restart. `cs.sh replay NAME` puts it in by itself. This live helper remains separate from the `server_demo` source change above.
