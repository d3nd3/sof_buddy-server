# lag_compensation

A shot meets the others where the shooter saw them, as `sv_unlag` does in
Counter-Strike 1.6 and Unlagged in Quake 3.

The server makes 10 pictures a second. A player's game glides between the last
two, so he sees an enemy about his ping plus 100 ms late: at 300 units a second
40 units with ping 35, 63 with ping 110. A body is 32 units wide.

## Switch

| Setting | Default | |
|---|---|---|
| `_sofbuddy_unlag` | 0 | 1 = on. Works at once, without a restart or map load |
| `_sofbuddy_unlag_max` | 250 | furthest way back in ms, all in all (0 to 400) |

Neither is saved: after a restart it is off again, unless the server's config
sets it. With 0 every hook returns at its first line and nothing is recorded.

| Command (server console) | |
|---|---|
| `sofbuddy_unlag` | for each player ping, last and mean way back, shots, hits; time needed |
| `sofbuddy_unlag reset` | clears the numbers |
| `sofbuddy_unlag test [shots]` | made-up shooter with ping 0, 35, 110, 250 (see Tests) |
| `sofbuddy_unlag bots <ping>` / `bots off` | test only: shots of bots count as shots of a person with that ping |

Shots and hits are only counted while the switch is on.

## What happens in a shot

1. After every picture the place, angles and box of each living player are
   kept, five pictures in all. A death, a spawn or a way of more than 100 units
   in one picture empties the list, so nobody is put back to before it.
2. The game stores the trigger with the command and works out the shot with the
   **next picture** (`FireServer` / `AltfireServer`, called from player.dll).
   The hooks stand around these two and not around `CWorldWeapons::attack`,
   because the trace for the crosshair comes before the attack.
3. The time of the picture on his screen is
   `arrival of his command - ping - 100 ms`. The wait for the next picture is in
   it, because it counts from the arrival. Which command? The game aims with the
   newest view angles, so the newest command; if he pressed after the last
   picture and did not turn more than one degree since (waiting with a still
   crosshair), the one with the press.
4. The ping is the mean of the engine's last 16 measurements without the highest
   and the lowest. If that ring does not fit the engine's own average, the
   average is used.
5. Everybody else who is alive and solid goes to his place at that time, between
   two pictures if need be, with his box, and the extra boxes for leaning and
   crouching (`SVF_BUDDY`) with him. `gi.linkentity` makes `absmin`, `absmax`
   and the lists of the areas, so traces find him.
6. Before damage is worked out (`t_damage`) everybody goes back to now. The point
   of the hit and the fire point move with the victim, from the body then to the
   body now, so the zone of the hit stays the same. Death, blood, dropped guns
   and the bomb are at the place of now. The push of the bullet keeps the
   direction of the shot. Then they are put back again for the next pellet.
7. After the shot everybody goes back, the last one first. Every word of the
   edict gets its old value, and the body its old neighbours in the engine's
   list, so nothing differs by a bit. A word that the game itself changed in
   between is left as the game set it (`foreign` in the command).

All pellets of a shotgun shot lie inside one `FireServer`.

**Only** for persons, and only knife, both pistols, machine pistol, assault
rifle, sniper, shotgun, machine gun and microwave gun (`attacks_e` 1, 3 to 7,
11, 12, 16, 17). Not for bots, thrown knives, slugs, grenades, rockets and flames.

## What it does not do

- **The pose is not turned back**, only place, angles and box. The bones are
  those of now: an arm or a leg that swings can be a few units elsewhere.
- **The limit holds for everything.** Gliding takes 100 ms and the wait for the
  next picture up to 100 ms, so 250 ms cover every shot up to ping 50 and about
  four in ten at ping 110. With ping 250 every shot is over the limit: he is helped by
  250 ms, but still has to aim ahead for the rest. `_sofbuddy_unlag_max 400`
  covers ping 200.
- As in every game with this: somebody can be hit just after he went behind a
  wall, at most the limit late.
- The shooter himself is never moved.

## Together with the Counter-Strike mode

It does not need the mode and works on every map and game type. The mode
(`tools/cs-bombmode` on its branch) changes code inside `CWorldWeapons::attack`
(0x50065813: start of the shot, spread) and inside `t_damage` (0x5008bb41,
0x5008be08, 0x5008bf2b: damage by zone and distance). This feature hooks
`FireServer`, `AltfireServer` and the first bytes of `t_damage`, which the mode
does not touch. So the order is: put back, the mode's spread, the game's trace,
everybody to now, the mode's damage, put back, everybody to now. The mode works
out the distance from the point of the hit and the place of the shooter; that
point is the one on the body of now, so the distance can differ by the way the
victim went since, at most some 75 units.

The Python part of the mode reads the players' places from outside while the
game runs. In the fraction of a millisecond that a shot takes it can read a
place of up to 250 ms ago. If it writes a place in that time, its value stays.

## Addresses (retail gamex86, base 0x50000000)

`FireServer` +0x106640, `AltfireServer` +0x106890 (cdecl: shared, edict,
inventory), `GetBuddyOwner` +0xF7430, `bulletTraceHitCheck` +0x100380,
weapon table at [+0x15D9B8]+0x10, attack of a weapon +0xB8 / +0xBC, its number
in the inventory +0x2C. `gi`: trace 52, polyTrace 53, linkentity 78,
unlinkentity 79. `usercmd_t`: buttons +1, angles +4.

## Tests

`tools/tests/lag_compensation/run.sh` (no server needed): 10,000 shots at a
runner whose pictures, flight and gliding are played out step by step; spawn,
jump, death; crouching; choice of the command; ping; turning a hit point; words
and list neighbours back to the bit.

On a server with bots, `_sofbuddy_unlag 1` and then `sofbuddy_unlag test 10000`:
each shot is traced with the engine's `trace` and with the exact `polyTrace` of
bullets, straight at the place seen and 30 units beside it, and after each one
the first 412 bytes of all edicts are compared. The place seen comes from a log
of its own. Shots over the limit are counted apart. `sofbuddy_unlag bots 110`
sends the real shots of the bots, with damage and deaths, the same way.
