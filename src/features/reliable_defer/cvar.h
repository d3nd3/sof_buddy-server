#pragma once

#include "reliable_defer_logic.h"

void RelDef_InitCvars();
void RelDef_PublishGauges(long long queued, long long dripped, long long dropped,
                          int captureBytes, int oldestWait);
RelDefPolicy RelDef_ReadPolicy();

/** Optional Netchan_Transmit entry observer (pre-reorder), used by
 *  server_demo's packet capture. One observer at a time; nullptr clears.
 *  Called with the raw (netchan, length, data) arguments before any
 *  reliable_defer reordering touches the datagram. */
using RelDefTransmitObserver = void (*)(void* netchan, int length, void* data);
void RelDef_SetTransmitObserver(RelDefTransmitObserver observer);

#ifdef __cplusplus
extern "C" void RelDef_Shutdown(void);
#else
void RelDef_Shutdown(void);
#endif
