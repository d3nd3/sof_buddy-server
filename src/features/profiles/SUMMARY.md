# profiles

Admin roster plus sof-db-backend public player lookup. Local 24-digit GUID
profiles still gate server/map admin privileges, login/sign-out, menu
preferences, gamepark transfer and legacy admin-vouched uploads; public player
identity, `[PRO]` badges and career/map/recent stats come from cached
`/v1/public/player-lookup?alias=` and lazy `/v1/public/community-player`
responses on a WinHTTP worker thread (ETag/304 aware, no tick I/O).
Login codes are 12-digit (~40-bit) hashes of the full guid, separate from the 23-bit team carrier; legacy 7-digit numbers remain accepted and `.login` is throttled (5 failures/60s, 60s lockout). Registry/totals saves are atomic, a new `ClientConnect` clears stale slot identity, and `profile_del` revokes connected admin slots.
