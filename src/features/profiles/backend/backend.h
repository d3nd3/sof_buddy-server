#pragma once

// sof-db-backend public alias lookup + community-player detail cache.
// Network I/O runs on a worker thread; the game thread only queues requests
// and reads immutable cache snapshots.

#include "backend_logic.h"

// Public lifecycle (called by gamex86.cpp / profiles.cpp).
void BackendProfiles_OnGameDllLoaded(void* gameExport);
void BackendProfiles_SvFramePost(int msec);
extern "C" void BackendProfiles_Shutdown(void);
extern "C" void BackendProfiles_ShutdownDetach(void);

// Master switch + usable base URL. Read live from cvars on the game thread.
bool BackendProfiles_IsEnabled();

// Per-slot live alias and cached lookup. Slots are 0-based.
bool BackendProfiles_SlotAlias(int slot0, char* aliasOut, int aliasCap);
bool BackendProfiles_SlotLookup(int slot0, sofdb::LookupResult* out, bool* ready,
                                bool* pending = nullptr);
bool BackendProfiles_SlotDetail(int slot0, sofdb::ProfileDetail* out, bool* ready,
                                bool* pending = nullptr);
bool BackendProfiles_RequestDetailForSlot(int slot0);

// Lookup/detail helpers for UI and future script commands.
bool BackendProfiles_RequestAlias(const char* rawAlias);
bool BackendProfiles_LookupAlias(const char* rawAlias, sofdb::LookupResult* out,
                                 bool* ready, bool* pending = nullptr);
bool BackendProfiles_DetailByPath(const char* apiPath, sofdb::ProfileDetail* out,
                                  bool* ready, bool* pending = nullptr);
bool BackendProfiles_RequestDetailPath(const char* apiPath);
void BackendProfiles_BaseUrl(char* out, int cap);
