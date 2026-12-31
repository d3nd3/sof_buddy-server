# server_demo

Records a server-side state demo: after every `ClientEndServerFrame`, for every
connected client, it saves the finished 200-byte `player_state_t` (position,
velocity, view angles, view offsets, weapon state, HUD stats) and optionally the
116-byte player `entity_state_t` (body origin/angles/model/frame/effects) into a
versioned `.sbd` container. At recording start it also snapshots the non-empty
server configstrings so a renderer can resolve model/skin/image indexes. It does
not modify gameplay, does not touch the network channel, and buffers writes so
a 10 Hz recording does not block the tick. Files are written under
`<userdir>/<dir>/<name>.sbd`; recording is manual (`svdemo_start`) or automatic
(`_sofbuddy_svdemo_auto 1`). Automatic mode waits for a spawned non-spectator
player to move, take damage or score, stops after 15 seconds without a live
player, and discards a file that never saw damage or a frag, so idle
spectator/limbo/test clients do not publish empty replays. `svdemo_demomap
<name|path.sbd>` plays a validated `.sbd` recording directly (an explicit
server-side path for the server console, or a name in the demo directory)
back to connected clients as a shared watch-party (list, pick, pause, ff,
rewind, goto, speed and per-viewer POV controls, including `+use` to cycle to
the next recorded player like spectator chase-next; chat untouched; rcon
`svdemo_director <status#|off>` can put one live spectator in charge of every
viewer's camera until cleared or they leave), and
`svdemo_download [slot|name]` exports a stock `.dm2` of one recorded player
from the optional packet side-channel (`_sofbuddy_svdemo_packets 1`) as a
one-time per-player download. Roster userinfo redacts `team_red_blue` and
password-like keys before hashing/storage; `svdemo_pick` is console-only by
default (`_sofbuddy_svdemo_demomap_anyplayer 0`), active playback stops on a
map mismatch, and shutdown flushes the writer safely outside the loader lock.
Design: SPEC.md in this folder.
