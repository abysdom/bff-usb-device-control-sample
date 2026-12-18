#pragma once

#include <windows.h>
#include "..\..\shared\UsbBffServiceProtocol.h"
#include "..\..\shared\UsbBffProtocol.h"

DWORD IpcStart(HANDLE StopEvent);
void IpcStop(void);

void IpcRecordEvent(const GUID *LoadId, const USB_BFF_EVENT_V3 *Event);
