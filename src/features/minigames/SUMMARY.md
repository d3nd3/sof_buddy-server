# minigames

Client-screen 2D UI platform: routes `ClientCommand` and score input, owns the
`layout_string` channel, and re-asserts `STAT_LAYOUTS` every server frame.
Ships the tictactoe game, tick-budget lagometer, live cvar viewer, and
server/player command viewers, with per-slot menus and admin-only pages.
Per-slot view, navigation, input, and submodule state is fully reset on slot spawn/despawn transitions and map changes (with owner `onSessionEnd`), so a recycled slot never inherits the previous player's view.
