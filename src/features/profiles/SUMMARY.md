# profiles

Persistent player identity: mints a 24-digit GUID, carries it in the
`team_red_blue` userinfo value, binds it to a nickname/privilege roster, and
repairs lost or mismatched bindings. Adds `profile_*` admin commands, sign-in
menus, admin-vouched match stats upload, and gamepark claim transfer on
`.rcon map`.
Login codes are 12-digit (~40-bit) hashes of the full guid, separate from the 23-bit team carrier; legacy 7-digit numbers remain accepted and `.login` is throttled (5 failures/60s, 60s lockout). Registry/totals saves are atomic, a new `ClientConnect` clears stale slot identity, and `profile_del` revokes connected admin slots.
