#pragma once

#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#include <string.h>
#include "..\..\shared\UsbBffProtocol.h"

typedef struct _DRIVER_CLIENT
{
    HANDLE Device;
} DRIVER_CLIENT;

DWORD DriverClientOpen(DRIVER_CLIENT **Client);
void DriverClientClose(DRIVER_CLIENT *Client);
DWORD DriverClientGetVersion(DRIVER_CLIENT *Client, USB_BFF_VERSION_V1 *Version);
DWORD DriverClientGetCapabilities(DRIVER_CLIENT *Client, USB_BFF_CAPABILITIES_V3 *Capabilities);
DWORD DriverClientGetPolicy(DRIVER_CLIENT *Client, USB_BFF_POLICY_SUMMARY_V3 *Summary);
DWORD DriverClientSetPolicy(DRIVER_CLIENT *Client, const void *Blob, DWORD Size);
DWORD DriverClientSetPolicyEx(DRIVER_CLIENT *Client, const void *Blob, DWORD Size, ULONG Flags);
DWORD DriverClientRemovePolicy(DRIVER_CLIENT *Client);
DWORD DriverClientEnumDevices(DRIVER_CLIENT *Client, PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 *Out);

// Waits for events (or for StopEvent). Returns ERROR_OPERATION_ABORTED when stopped.
// Max == 0 is a probe: it returns immediately with the header only.
DWORD DriverClientGetEvents(DRIVER_CLIENT *Client, ULONGLONG After, DWORD Max,
                            HANDLE StopEvent, PUSB_BFF_GET_EVENTS_OUTPUT_V3 *Out);
