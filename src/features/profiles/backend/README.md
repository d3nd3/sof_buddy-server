# sof-db-backend player lookup

Public player identity, pro status and career stats come from
`sof-db-backend` instead of the local GUID registry:

- `GET <base>/v1/public/player-lookup?alias=<alias>` is queried when a player
  joins or changes name. The alias is sent percent-encoded as raw SoF/CP1252
  bytes; the backend strips inline colour/control bytes and performs an exact
  case-insensitive alias match.
- `GET <base>/v1/public/community-player?player=<slug>` (via the lookup's
  relative `api_url`) is fetched lazily only while the profile page is open.
- Both responses are cached by alias/slug. `ETag` is stored and sent as
  `If-None-Match`; a validated `304 Not Modified` keeps the cached payload and
  refreshes its TTL.

All HTTP runs on a background worker thread with `WinHTTP`; the game thread
only queues requests and reads cache snapshots under a short critical
section. No socket or database call runs in `SV_Frame`, `ClientThink`, or a
render path.

The `.mg` landing row shows all active slots with `[PRO]` badges and career
totals from the cached lookup (`is_pro`, `profile`). The `profile` menu page
shows canonical identity, career totals/rates, skin and the lazy map/recent
match detail. Portraits and game-glyph name images are available as
`/players/portrait/<skin>.png` and `/players/name.png?v=8&name=<alias>` on the
same base URL.

Cvars (all `ARCHIVE`, read live):

| Cvar | Default | Meaning |
|---|---|---|
| `_sofbuddy_sofdb` | `1` | Master switch; `0` disables outbound lookups and leaves the fallback UI |
| `_sofbuddy_sofdb_url` | `https://sof1stats.servequake.com` | API/public web base URL |
| `_sofbuddy_sofdb_cache_sec` | `60` | Cache/revalidation age in seconds (5–3600) |

Local GUID profiles remain for admin privileges, login/sign-out, menu
preferences, gamepark transfer and the legacy admin-vouched upload action.
They are no longer the source of public player identity, pro badges or
scoreboard career stats.
