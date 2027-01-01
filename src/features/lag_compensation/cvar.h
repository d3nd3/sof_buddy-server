#pragma once

/** Creates the cvars. Bootstrap-only (GameDllLoaded). */
void LagComp_InitCvars();

/** _sofbuddy_unlag: 0 = off (default), 1 = on. Read live. */
bool LagComp_Enabled();

/** _sofbuddy_unlag_max: the furthest way back in ms, all in all (default 250,
 *  0 to 400: five pictures are kept). */
double LagComp_MaxMs();
