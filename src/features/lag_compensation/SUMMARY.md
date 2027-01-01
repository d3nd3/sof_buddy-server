# lag_compensation

Experimental switch (`_sofbuddy_unlag 1`, default 0): for a person's shot with a
weapon that hits at once, the other living players are put back to the place,
angle and box that the shooter saw, at most `_sofbuddy_unlag_max` ms (250), and
return to the bit right after it; damage, deaths and drops happen at the place
of now.
