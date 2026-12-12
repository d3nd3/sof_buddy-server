#pragma once

// Player-facing demomap controls (SPEC.md section 5.4). Called from the
// minigames ClientCommand seam (same pattern as stats/gamepark) so console
// and say forms reach us with `cmd`/`words` already resolved. Returns true
// when the word was consumed. `slot1` is 1-based (0 when unresolvable);
// when 0, only the safe defaults apply (no per-viewer state).
bool ServerDemo_HandleClientCommand(void* ent, int slot1, const char* cmd, int splitN,
                                    const char* const* words);
