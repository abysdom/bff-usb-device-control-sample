#pragma once

#include <windows.h>
#include "Config.h"
#include "DriverClient.h"

typedef struct _POLICY_SOURCE
{
    DWORD (*Fetch)(_In_ PVOID Ctx, _Outptr_ PVOID *Blob, _Out_ PDWORD Size,
                   _Out_ GUID *PolicyId, _Out_ ULONG *Version);
    HANDLE (*ChangeEvent)(_In_ PVOID Ctx);
    PVOID Ctx;
} POLICY_SOURCE;

DWORD PolicySyncReconcile(
    _In_ DRIVER_CLIENT *Client,
    _In_ POLICY_SOURCE *Source);

DWORD PolicySyncReconcileFile(
    _In_ DRIVER_CLIENT *Client,
    _In_z_ LPCWSTR PolicyPath);

DWORD PolicySyncStart(
    _In_ HANDLE StopEvent,
    _In_ const SERVICE_CONFIG *Config);
