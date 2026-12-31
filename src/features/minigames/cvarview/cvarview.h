#pragma once

void cvars_EnsureRegistered();
void cvars_OnGameDllLoaded(void* gameExport);
void cvars_MaintainForSlot(int slot1);
void cvars_ResetSlot(int slot1);
