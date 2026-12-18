/*++

Module Name:

    main.c

Abstract:

    Console for observing device inventory and managing the in-memory M2 policy cache.
    It is not a DLP UI or persistent policy service.

Usage:

    UsbDeviceControlConsole.exe            list the inventory once
    UsbDeviceControlConsole.exe -v         also print policy, interfaces and device identity
    UsbDeviceControlConsole.exe -w         watch: print again whenever something changes
    UsbDeviceControlConsole.exe policy set <file> [force] | clear | show
    UsbDeviceControlConsole.exe events [-f] [--after N]
    UsbDeviceControlConsole.exe --direct events [-f] [--after N]
    Options can be combined (-v -w). Must run elevated (the device is limited to SYSTEM and
    Administrators).

Build (Developer Command Prompt):

    cl /nologo /W4 /DUNICODE /D_UNICODE main.c /Fe:UsbDeviceControlConsole.exe

--*/

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <errno.h>

#include "..\..\shared\UsbBffProtocol.h"
#include "..\..\shared\UsbBffServiceProtocol.h"
#include "..\..\shared\PolicyText.h"

#define INITIAL_CAPACITY    16
#define MAX_ATTEMPTS        5
#define WATCH_INTERVAL_MS   1000

// ---------------------------------------------------------------------------
// Name tables
// ---------------------------------------------------------------------------

static const WCHAR *CategoryName(ULONG Category)
{
    switch (Category)
    {
    case USB_BFF_CATEGORY_MASS_STORAGE: return L"MassStorage";
    case USB_BFF_CATEGORY_HID:          return L"HID";
    case USB_BFF_CATEGORY_AUDIO:        return L"Audio";
    case USB_BFF_CATEGORY_NETWORK:      return L"Network";
    case USB_BFF_CATEGORY_COMPOSITE:    return L"Composite";
    case USB_BFF_CATEGORY_OTHER:        return L"Other";
    default:                            return L"Unknown";
    }
}

static const WCHAR *StateName(ULONG State)
{
    switch (State)
    {
    case USB_BFF_STATE_DISCOVERED:       return L"Discovered";
    case USB_BFF_STATE_IDENTITY_PENDING: return L"IdentityPending";
    case USB_BFF_STATE_IDENTITY_READY:   return L"IdentityReady";
    case USB_BFF_STATE_STARTED:          return L"Started";
    case USB_BFF_STATE_REMOVED:          return L"Removed";
    default:                             return L"?";
    }
}

static const WCHAR *NodeName(ULONG Node)
{
    switch (Node)
    {
    case USB_BFF_NODE_ROOT_HUB: return L"RootHub";
    case USB_BFF_NODE_HUB:      return L"Hub";
    case USB_BFF_NODE_DEVICE:   return L"Device";
    default:                    return L"?";
    }
}

// H = hub config info, D = descriptors, P = device properties, U = descriptors unavailable.
static void FormatFlags(ULONG Flags, WCHAR Out[8])
{
    int n = 0;

    if (Flags & USB_BFF_ID_SRC_HUB_CONFIG_INFO)     Out[n++] = L'H';
    if (Flags & USB_BFF_ID_SRC_DESCRIPTORS)         Out[n++] = L'D';
    if (Flags & USB_BFF_ID_SRC_DEVICE_PROPERTIES)   Out[n++] = L'P';
    if (Flags & USB_BFF_ID_DESCRIPTORS_UNAVAILABLE) Out[n++] = L'U';
    if (n == 0)                                     Out[n++] = L'-';
    Out[n] = L'\0';
}

// ---------------------------------------------------------------------------
// Driver access
// ---------------------------------------------------------------------------

static HANDLE UsbBffClientDriver(DWORD Access)
{
    return CreateFileW(USB_BFF_USER_PATH,
                       Access,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL,
                       NULL);
}

static DWORD QueryVersion(HANDLE Device, USB_BFF_VERSION_V1 *Version)
{
    DWORD returned = 0;

    ZeroMemory(Version, sizeof(*Version));
    if (!DeviceIoControl(Device, IOCTL_USB_BFF_GET_VERSION, NULL, 0,
                         Version, sizeof(*Version), &returned, NULL))
    {
        return GetLastError();
    }

    if (returned < sizeof(*Version) || Version->Size != sizeof(*Version))
    {
        return ERROR_INVALID_DATA;
    }

    return ERROR_SUCCESS;
}

static DWORD GetEvents(
    HANDLE Device,
    ULONGLONG After,
    ULONG MaxEvents,
    BOOL Wait,
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 *Result)
{
    USB_BFF_GET_EVENTS_INPUT_V3 in;
    DWORD header = (DWORD)FIELD_OFFSET(USB_BFF_GET_EVENTS_OUTPUT_V3, Entries);
    DWORD bytes = header + MaxEvents * (DWORD)sizeof(USB_BFF_EVENT_V3);
    DWORD returned = 0;
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 out;

    *Result = NULL;
    out = (PUSB_BFF_GET_EVENTS_OUTPUT_V3)calloc(1, bytes);
    if (out == NULL)
    {
        return ERROR_OUTOFMEMORY;
    }

    ZeroMemory(&in, sizeof(in));
    in.Size = sizeof(in);
    in.Version = USB_BFF_STRUCTURE_VERSION_V3;
    in.Flags = Wait ? USB_BFF_GET_EVENTS_WAIT : 0;
    in.MaxEvents = MaxEvents;
    in.AfterSequence = After;

    if (!DeviceIoControl(Device, IOCTL_USB_BFF_GET_EVENTS, &in, sizeof(in),
                         out, bytes, &returned, NULL))
    {
        DWORD error = GetLastError();
        free(out);
        return error;
    }

    if (returned < header ||
        out->HeaderSize != header ||
        out->Version != USB_BFF_STRUCTURE_VERSION_V3 ||
        out->EntrySize != sizeof(USB_BFF_EVENT_V3) ||
        out->ReturnedCount > MaxEvents ||
        returned < header + out->ReturnedCount * out->EntrySize)
    {
        free(out);
        return ERROR_INVALID_DATA;
    }

    *Result = out;
    return ERROR_SUCCESS;
}

// Reads the whole inventory, growing the buffer when the driver reports more entries than fit.
// The caller releases *Result with free().
static DWORD Enumerate(HANDLE Device, PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 *Result)
{
    USB_BFF_ENUM_DEVICES_INPUT_V2 in;
    DWORD capacity = INITIAL_CAPACITY;
    int attempt;
    const DWORD header = (DWORD)FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V2, Entries);

    *Result = NULL;

    ZeroMemory(&in, sizeof(in));
    in.Size = sizeof(in);
    in.Version = USB_BFF_STRUCTURE_VERSION_V2;

    for (attempt = 0; attempt < MAX_ATTEMPTS; attempt++)
    {
        DWORD bytes = header + capacity * (DWORD)sizeof(USB_BFF_DEVICE_INFO_V2);
        DWORD returned = 0;
        DWORD err;
        PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 out = (PUSB_BFF_ENUM_DEVICES_OUTPUT_V2)malloc(bytes);

        if (out == NULL)
        {
            return ERROR_OUTOFMEMORY;
        }

        err = DeviceIoControl(Device, IOCTL_USB_BFF_ENUM_DEVICES, &in, sizeof(in),
                              out, bytes, &returned, NULL) ? ERROR_SUCCESS : GetLastError();

        // ERROR_MORE_DATA still delivers a valid header and as many entries as fit.
        if (err != ERROR_SUCCESS && err != ERROR_MORE_DATA)
        {
            free(out);
            return err;
        }

        // Never trust the reply: check the header and that every entry lies inside the data.
        if (returned < header ||
            out->HeaderSize != header ||
            out->Version != USB_BFF_STRUCTURE_VERSION_V2 ||
            out->EntrySize != sizeof(USB_BFF_DEVICE_INFO_V2) ||
            out->ReturnedCount > capacity ||
            returned < header + out->ReturnedCount * out->EntrySize)
        {
            free(out);
            return ERROR_INVALID_DATA;
        }

        if (out->TotalCount > out->ReturnedCount && attempt + 1 < MAX_ATTEMPTS)
        {
            capacity = out->TotalCount + 4;
            if (capacity > USB_BFF_MAX_ENUM_ENTRIES)
            {
                capacity = USB_BFF_MAX_ENUM_ENTRIES;    // the driver never returns more
            }
            free(out);
            continue;
        }

        *Result = out;
        return ERROR_SUCCESS;
    }

    return ERROR_MORE_DATA;
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

static void PrintGuid(const GUID *G)
{
    wprintf(L"{%08lX-%04hX-%04hX-%02X%02X-%02X%02X%02X%02X%02X%02X}",
            G->Data1, G->Data2, G->Data3,
            G->Data4[0], G->Data4[1], G->Data4[2], G->Data4[3],
            G->Data4[4], G->Data4[5], G->Data4[6], G->Data4[7]);
}

// Prints a 100 ns system time (FILETIME epoch, UTC), or "-" when it is zero or invalid.
static void PrintTime100ns(ULONGLONG Time)
{
    FILETIME ft;
    SYSTEMTIME st;

    ft.dwLowDateTime = (DWORD)(Time & 0xffffffffUL);
    ft.dwHighDateTime = (DWORD)(Time >> 32);
    if (Time == 0 || !FileTimeToSystemTime(&ft, &st))
    {
        wprintf(L"-");
        return;
    }
    wprintf(L"%04u-%02u-%02u %02u:%02u:%02u UTC",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

static const WCHAR *DecisionName(ULONG Decision)
{
    switch (Decision)
    {
    case USB_BFF_DECISION_ALLOW: return L"Allow";
    case USB_BFF_DECISION_BLOCK: return L"Block";
    case USB_BFF_DECISION_AUDIT: return L"Audit";
    default: return L"None";
    }
}

static const WCHAR *EnforcementName(ULONG Enforcement)
{
    switch (Enforcement)
    {
    case USB_BFF_ENFORCEMENT_NOT_ENFORCED: return L"NotEnforced";
    case USB_BFF_ENFORCEMENT_HW_DISABLED: return L"HwDisabled";
    case USB_BFF_ENFORCEMENT_REVOKE_REQUESTED: return L"RevokeRequested";
    case USB_BFF_ENFORCEMENT_REVOKED: return L"Revoked";
    case USB_BFF_ENFORCEMENT_CALLBACK_FAILED: return L"CallbackFailed";
    case USB_BFF_ENFORCEMENT_CYCLE_PENDING: return L"CyclePending";
    case USB_BFF_ENFORCEMENT_CYCLE_FAILED: return L"CycleFailed";
    default: return L"NotEvaluated";
    }
}

static const WCHAR *ReasonName(ULONG Reason)
{
    switch (Reason)
    {
    case USB_BFF_REASON_NONE: return L"None";
    case USB_BFF_REASON_RULE: return L"Rule";
    case USB_BFF_REASON_DEFAULT: return L"Default";
    case USB_BFF_REASON_NO_POLICY: return L"NoPolicy";
    case USB_BFF_REASON_PROTECTED: return L"Protected";
    case USB_BFF_REASON_IDENTITY_UNAVAILABLE: return L"IdentityUnavailable";
    case USB_BFF_REASON_AUDIT_ONLY: return L"AuditOnly";
    case USB_BFF_REASON_ENFORCEMENT_OFF: return L"EnforcementOff";
    default: return L"Unknown";
    }
}

static const WCHAR *EventName(ULONG Type)
{
    switch (Type)
    {
    case USB_BFF_EVENT_DEVICE_ADDED: return L"DeviceAdded";
    case USB_BFF_EVENT_DEVICE_STARTED: return L"DeviceStarted";
    case USB_BFF_EVENT_DEVICE_REMOVED: return L"DeviceRemoved";
    case USB_BFF_EVENT_DEVICE_ALLOWED: return L"DeviceAllowed";
    case USB_BFF_EVENT_DEVICE_AUDIT: return L"DeviceAudit";
    case USB_BFF_EVENT_DEVICE_BLOCKED: return L"DeviceBlocked";
    case USB_BFF_EVENT_POLICY_REVOKED: return L"PolicyRevoked";
    case USB_BFF_EVENT_POLICY_CHANGED: return L"PolicyChanged";
    case USB_BFF_EVENT_POLICY_ERROR: return L"PolicyError";
    default: return L"Unknown";
    }
}

static void PrintEvent(const USB_BFF_EVENT_V3 *Event)
{
    wprintf(L"seq=%llu time=", Event->Sequence);
    PrintTime100ns(Event->Time100ns);
    wprintf(L" type=%ls", EventName(Event->Type));
    if (Event->Type <= USB_BFF_EVENT_POLICY_REVOKED)
    {
        wprintf(L" vid=%04X pid=%04X category=%ls enforcement=%ls decision=%ls restartRequired=%ls",
                Event->VID, Event->PID, CategoryName(Event->Category),
                EnforcementName(Event->Enforcement), DecisionName(Event->Decision),
                Event->RestartRequired ? L"yes" : L"no");
        if (Event->InstanceId[0] != L'\0')
        {
            wprintf(L" instance=%ls", Event->InstanceId);
        }
    }
    if (Event->Type == USB_BFF_EVENT_POLICY_ERROR)
    {
        wprintf(L" status=0x%08lX", (ULONG)Event->Status);
    }
    wprintf(L"\n");
}

static int RunEventsCommand(int argc, WCHAR **argv, int start)
{
    BOOL follow = FALSE;
    BOOL hasAfter = FALSE;
    ULONGLONG after = 0;
    HANDLE device;
    DWORD error;
    int i;

    for (i = start; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-f") == 0)
        {
            follow = TRUE;
        }
        else if (_wcsicmp(argv[i], L"--after") == 0 && i + 1 < argc)
        {
            WCHAR *end = NULL;
            errno = 0;
            if (argv[i + 1][0] == L'-')
            {
                wprintf(L"Invalid event sequence: %ls\n", argv[i + 1]);
                return 2;
            }
            after = _wcstoui64(argv[++i], &end, 10);
            if (errno == ERANGE || end == argv[i] || *end != L'\0')
            {
                wprintf(L"Invalid event sequence: %ls\n", argv[i]);
                return 2;
            }
            hasAfter = TRUE;
        }
        else
        {
            wprintf(L"Usage: UsbDeviceControlConsole events [-f] [--after N]\n");
            return 2;
        }
    }

    device = UsbBffClientDriver(GENERIC_READ);
    if (device == INVALID_HANDLE_VALUE)
    {
        wprintf(L"Cannot open %ls (error %lu).\n", USB_BFF_USER_PATH, GetLastError());
        return 1;
    }

    {
        PUSB_BFF_GET_EVENTS_OUTPUT_V3 probe = NULL;
        error = GetEvents(device, 0, 0, FALSE, &probe);
        if (error != ERROR_SUCCESS)
        {
            wprintf(L"GET_EVENTS probe failed (error %lu).\n", error);
            CloseHandle(device);
            return 1;
        }
        if (!hasAfter)
        {
            after = follow ?
                (probe->NextSequence == 0 ? 0 : probe->NextSequence - 1) :
                (probe->NextSequence > USB_BFF_MAX_EVENTS_PER_CALL ?
                    probe->NextSequence - USB_BFF_MAX_EVENTS_PER_CALL - 1 : 0);
        }
        free(probe);
    }

    for (;;)
    {
        PUSB_BFF_GET_EVENTS_OUTPUT_V3 out = NULL;
        ULONG iEvent;
        error = GetEvents(device, after, USB_BFF_MAX_EVENTS_PER_CALL, follow, &out);
        if (error != ERROR_SUCCESS)
        {
            wprintf(L"GET_EVENTS failed (error %lu).\n", error);
            CloseHandle(device);
            return 1;
        }

        if (out->LostCount != 0)
        {
            wprintf(L"Warning: %llu event(s) were lost; re-enumerate devices for current state.\n",
                    out->LostCount);
        }
        for (iEvent = 0; iEvent < out->ReturnedCount; iEvent++)
        {
            PrintEvent(&out->Entries[iEvent]);
            after = out->Entries[iEvent].Sequence;
        }

        if (out->ReturnedCount == 0 ||
            (!follow && out->ReturnedCount < USB_BFF_MAX_EVENTS_PER_CALL))
        {
            free(out);
            break;
        }
        free(out);
    }

    CloseHandle(device);
    return 0;
}

static const USB_BFF_DEVICE_INFO_V1 *DeviceV1(const USB_BFF_DEVICE_INFO_V2 *Device)
{
    return &Device->V1;
}

static void PrintInventory(const USB_BFF_ENUM_DEVICES_OUTPUT_V2 *Out, BOOL Verbose)
{
    ULONG i;

    wprintf(L"Devices: %lu (generation %lu)", Out->TotalCount, Out->InventoryGeneration);
    if (Out->ReturnedCount < Out->TotalCount)
    {
        wprintf(L"  [showing %lu of %lu]", Out->ReturnedCount, Out->TotalCount);
    }
    wprintf(L"\n\n");

    if (Out->ReturnedCount == 0)
    {
        return;
    }

    wprintf(L"%-10ls %-12ls %-16ls %-5ls %-6ls %-22ls %-5ls %ls\n",
            L"VID:PID", L"Category", L"State", L"Done", L"Flags", L"Serial", L"Port", L"Description");

    for (i = 0; i < Out->ReturnedCount; i++)
    {
        const USB_BFF_DEVICE_INFO_V2 *d2 = &Out->Entries[i];
        const USB_BFF_DEVICE_INFO_V1 *d = DeviceV1(d2);
        WCHAR flags[8];
        WCHAR vidpid[16];

        FormatFlags(d->IdentityFlags, flags);
        swprintf_s(vidpid, 16, L"%04X:%04X", d->VID, d->PID);

        wprintf(L"%-10ls %-12ls %-16ls %-5ls %-6ls %-22.22ls %-5lu %ls\n",
                vidpid,
                CategoryName(d->Category),
                StateName(d->State),
                d->IdentityComplete ? L"yes" : L"no",
                flags,
                d->HasSerial ? d->Serial : L"(none)",
                d->PortNumber,
                d->Description);

        if (Verbose)
        {
            ULONG k;
            WCHAR ruleIndex[16];

            if (d2->RuleIndex == 0xFFFFFFFFUL)
            {
                wcscpy_s(ruleIndex, ARRAYSIZE(ruleIndex), L"-");
            }
            else
            {
                swprintf_s(ruleIndex, ARRAYSIZE(ruleIndex), L"%lu", d2->RuleIndex);
            }

            wprintf(L"    policy=%ls enforcement=%ls reason=%ls reason-code=%lu rule=%ls restart-required=%ls\n",
                    DecisionName(d2->Decision),
                    EnforcementName(d2->Enforcement),
                    ReasonName(d2->Reason),
                    d2->ReasonCode,
                    ruleIndex,
                    d2->RestartRequired ? L"yes" : L"no");
            wprintf(L"    node=%ls  bcdDevice=%04X  class=%02X/%02X/%02X  composite=%lu\n",
                    NodeName(d->NodeKind), d->BcdDevice,
                    d->DeviceClass, d->DeviceSubClass, d->DeviceProtocol, d->IsComposite);
            wprintf(L"    instance=%ls\n", d->InstanceId);
            wprintf(L"    location=%ls  container=", d->LocationInfo);
            PrintGuid(&d->ContainerId);
            wprintf(L"\n");

            for (k = 0; k < d->InterfaceCount && k < USB_BFF_MAX_INTERFACES; k++)
            {
                const USB_BFF_INTERFACE_INFO_V1 *f = &d->Interfaces[k];

                wprintf(L"    interface %u (function starts at %u): %02X/%02X/%02X  %ls\n",
                        f->InterfaceNumber, f->FirstInterface,
                        f->InterfaceClass, f->InterfaceSubClass, f->InterfaceProtocol,
                        CategoryName(f->Category));
            }
        }
    }

    wprintf(L"\nFlags: H=hub config info  D=descriptors  P=device properties  U=descriptors unavailable\n");
}

// Changes whenever the inventory changes or an identity completes (the latter is computed
// lazily by the driver and does not bump the generation).
static ULONG Signature(const USB_BFF_ENUM_DEVICES_OUTPUT_V2 *Out)
{
    ULONG sig = Out->InventoryGeneration;
    ULONG i;

    for (i = 0; i < Out->ReturnedCount; i++)
    {
        sig = sig * 31 + Out->Entries[i].V1.IdentityComplete +
              Out->Entries[i].V1.IdentityFlags * 7 +
              Out->Entries[i].V1.State * 17 +
              Out->Entries[i].Decision * 13 + Out->Entries[i].Enforcement +
              Out->Entries[i].RestartRequired * 19;
    }

    return sig;
}

static DWORD LoadPolicyFile(const WCHAR *Path, PVOID *Buffer, DWORD *BufferSize)
{
    POLICY_TEXT_ERROR error;
    DWORD result = PolicyTextLoadFile(Path, Buffer, BufferSize, &error);
    if (result != ERROR_SUCCESS && error.Line != 0)
    {
        fwprintf(stderr, L"Invalid policy file at line %lu: %ls\n", error.Line, error.Message);
    }
    return result;
}

static int RunPolicyCommand(int argc, WCHAR **argv, int start)
{
    HANDLE device;
    DWORD error;
    int setArg = start + 1;
    int fileArg = start + 2;
    int forceArg = start + 3;

    if (((argc - start) == 3 || (argc - start) == 4) &&
        _wcsicmp(argv[setArg], L"set") == 0)
    {
        PVOID policy;
        DWORD policySize;
        DWORD returned = 0;
        BOOL force = FALSE;

        if ((argc - start) == 4)
        {
            if (_wcsicmp(argv[forceArg], L"force") != 0)
            {
                wprintf(L"Usage: UsbDeviceControlConsole policy set <file> [force] | clear | show\n");
                return 2;
            }
            force = TRUE;
        }

        error = LoadPolicyFile(argv[fileArg], &policy, &policySize);
        if (error != ERROR_SUCCESS)
        {
            wprintf(L"Cannot load policy file (error %lu).\n", error);
            return 1;
        }

        if (force)
        {
            ((PUSB_BFF_POLICY_HEADER_V2)policy)->Flags |= USB_BFF_SET_POLICY_FORCE;
        }

        device = UsbBffClientDriver(GENERIC_READ | GENERIC_WRITE);
        if (device == INVALID_HANDLE_VALUE)
        {
            error = GetLastError();
            free(policy);
            wprintf(L"Cannot open driver for policy update (error %lu).\n", error);
            return 1;
        }
        if (!DeviceIoControl(device, IOCTL_USB_BFF_SET_POLICY, policy, policySize,
                            NULL, 0, &returned, NULL))
        {
            error = GetLastError();
            wprintf(L"SET_POLICY failed (error %lu).%ls\n", error,
                    error == ERROR_REVISION_MISMATCH ?
                        L" The policy version is lower than the installed one; use 'force'." : L"");
            free(policy);
            CloseHandle(device);
            return 1;
        }
        free(policy);
        CloseHandle(device);
        wprintf(L"Policy installed. Enforcement results are asynchronous; use -v to inspect devices.\n");
        return 0;
    }

    if ((argc - start) == 2 && _wcsicmp(argv[start + 1], L"clear") == 0)
    {
        DWORD returned = 0;
        device = UsbBffClientDriver(GENERIC_READ | GENERIC_WRITE);
        if (device == INVALID_HANDLE_VALUE)
        {
            wprintf(L"Cannot open driver for policy update (error %lu).\n", GetLastError());
            return 1;
        }
        if (!DeviceIoControl(device, IOCTL_USB_BFF_REMOVE_POLICY, NULL, 0,
                            NULL, 0, &returned, NULL))
        {
            error = GetLastError();
            wprintf(L"REMOVE_POLICY failed (error %lu).\n", error);
            CloseHandle(device);
            return 1;
        }
        CloseHandle(device);
        wprintf(L"Policy removed.\n");
        return 0;
    }

    if ((argc - start) == 2 && _wcsicmp(argv[start + 1], L"show") == 0)
    {
        USB_BFF_POLICY_SUMMARY_V3 summary;
        DWORD returned = 0;

        device = UsbBffClientDriver(GENERIC_READ);
        if (device == INVALID_HANDLE_VALUE)
        {
            wprintf(L"Cannot open driver (error %lu).\n", GetLastError());
            return 1;
        }
        ZeroMemory(&summary, sizeof(summary));
        ULONG request[2] = { sizeof(request), USB_BFF_STRUCTURE_VERSION_V3 };

        if (!DeviceIoControl(device, IOCTL_USB_BFF_GET_POLICY, request, sizeof(request),
                            &summary, sizeof(summary), &returned, NULL))
        {
            error = GetLastError();
            wprintf(L"GET_POLICY failed (error %lu).\n", error);
            CloseHandle(device);
            return 1;
        }
        CloseHandle(device);
        if (returned != sizeof(summary) || summary.V2.Size != sizeof(summary) ||
            summary.V2.Version != USB_BFF_STRUCTURE_VERSION_V3)
        {
            wprintf(L"GET_POLICY returned invalid data.\n");
            return 1;
        }
        if (!summary.V2.Present)
        {
            wprintf(L"No policy installed.  source=none lkgPresent=%lu lkgPersisted=%lu lkgStatus=0x%08lX\n",
                    summary.LkgPresent, summary.LkgPersisted, (ULONG)summary.LkgLastStatus);
        }
        else
        {
            wprintf(L"Policy version %lu, mode %ls, rules %lu, id=",
                    summary.V2.PolicyVersion,
                    summary.V2.Mode == USB_BFF_MODE_ENFORCE ? L"enforce" : L"audit",
                    summary.V2.RuleCount);
            PrintGuid(&summary.V2.PolicyId);
            wprintf(L", effective=");
            PrintTime100ns(summary.V2.EffectiveTime100ns);
            wprintf(L"  source=%ls lkgPresent=%lu lkgPersisted=%lu lkgStatus=0x%08lX\n",
                    summary.Source == USB_BFF_POLICY_SOURCE_LKG ? L"lkg" :
                    summary.Source == USB_BFF_POLICY_SOURCE_IOCTL ? L"ioctl" : L"none",
                    summary.LkgPresent, summary.LkgPersisted, (ULONG)summary.LkgLastStatus);
            wprintf(L"\n");
        }
        return 0;
    }

    wprintf(L"Usage: UsbDeviceControlConsole policy set <file> [force] | clear | show\n");
    return 2;
}

// ---------------------------------------------------------------------------
// Named-pipe service access
// ---------------------------------------------------------------------------

static DWORD ReadWholeFile(const WCHAR *Path, PVOID *Buffer, DWORD *Size)
{
    HANDLE File;
    LARGE_INTEGER Length;
    PVOID Data;
    DWORD Read;

    *Buffer = NULL;
    *Size = 0;
    File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) return GetLastError();
    if (!GetFileSizeEx(File, &Length) || Length.QuadPart <= 0 ||
        Length.QuadPart > USB_BFF_SERVICE_MAX_MESSAGE)
    {
        CloseHandle(File);
        return ERROR_INVALID_DATA;
    }
    Data = malloc((size_t)Length.QuadPart);
    if (Data == NULL)
    {
        CloseHandle(File);
        return ERROR_OUTOFMEMORY;
    }
    if (!ReadFile(File, Data, (DWORD)Length.QuadPart, &Read, NULL) || Read != (DWORD)Length.QuadPart)
    {
        DWORD Error = GetLastError();
        CloseHandle(File);
        free(Data);
        return Error ? Error : ERROR_READ_FAULT;
    }
    CloseHandle(File);
    *Buffer = Data;
    *Size = Read;
    return ERROR_SUCCESS;
}

static DWORD OpenServicePipe(HANDLE *Pipe)
{
    DWORD Start = GetTickCount();
    for (;;)
    {
        *Pipe = CreateFileW(USB_BFF_SERVICE_PIPE_NAME,
                            GENERIC_READ | GENERIC_WRITE,
                            0, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT |
                                SECURITY_IDENTIFICATION,
                            NULL);
        if (*Pipe != INVALID_HANDLE_VALUE) return ERROR_SUCCESS;
        if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND)
            return GetLastError();
        if (GetTickCount() - Start >= 5000) return GetLastError();
        Sleep(100);
    }
}

static DWORD ServiceExchange(ULONG Command, ULONGLONG Argument, ULONG TimeoutMs,
                             ULONG Flags, const void *Payload, ULONG PayloadSize,
                             PVOID *ResponsePayload, ULONG *ResponsePayloadSize)
{
    USB_BFF_SVC_REQUEST Request;
    USB_BFF_SVC_RESPONSE Response;
    HANDLE Pipe;
    DWORD Written, Read;
    DWORD Error;
    PVOID Data = NULL;
    DWORD PipeMode = PIPE_READMODE_MESSAGE;

    *ResponsePayload = NULL;
    *ResponsePayloadSize = 0;
    Error = OpenServicePipe(&Pipe);
    if (Error != ERROR_SUCCESS) return Error;
    if (!SetNamedPipeHandleState(Pipe, &PipeMode, NULL, NULL))
    {
        Error = GetLastError();
        CloseHandle(Pipe);
        return Error;
    }
    ZeroMemory(&Request, sizeof(Request));
    Request.Size = sizeof(Request) + PayloadSize;
    Request.Version = USB_BFF_SERVICE_PROTOCOL;
    Request.Command = Command;
    Request.Flags = Flags;
    Request.Argument = Argument;
    Request.TimeoutMs = TimeoutMs;
    Request.PayloadSize = PayloadSize;
    if (!WriteFile(Pipe, &Request, sizeof(Request), &Written, NULL))
    {
        Error = GetLastError();
        CloseHandle(Pipe);
        return Error;
    }
    if (PayloadSize != 0 && !WriteFile(Pipe, Payload, PayloadSize, &Written, NULL))
    {
        Error = GetLastError();
        CloseHandle(Pipe);
        return Error;
    }
    if (!ReadFile(Pipe, &Response, sizeof(Response), &Read, NULL))
    {
        Error = GetLastError();
        CloseHandle(Pipe);
        return Error;
    }
    if (Read != sizeof(Response) ||
        Response.Size != sizeof(Response) + Response.PayloadSize ||
        Response.Size > USB_BFF_SERVICE_MAX_MESSAGE ||
        Response.Version != USB_BFF_SERVICE_PROTOCOL)
    {
        CloseHandle(Pipe);
        return ERROR_INVALID_DATA;
    }
    if (Response.PayloadSize != 0)
    {
        Data = malloc(Response.PayloadSize);
        if (Data == NULL)
        {
            CloseHandle(Pipe);
            return ERROR_OUTOFMEMORY;
        }
        if (!ReadFile(Pipe, Data, Response.PayloadSize, &Read, NULL) ||
            Read != Response.PayloadSize)
        {
            Error = GetLastError();
            free(Data);
            CloseHandle(Pipe);
            return Error ? Error : ERROR_READ_FAULT;
        }
    }
    CloseHandle(Pipe);
    if (Response.Win32Error != ERROR_SUCCESS)
    {
        if (ResponsePayloadSize != NULL) *ResponsePayloadSize = Response.PayloadSize;
        if (ResponsePayload != NULL) *ResponsePayload = Data;
        return Response.Win32Error;
    }
    *ResponsePayload = Data;
    *ResponsePayloadSize = Response.PayloadSize;
    return ERROR_SUCCESS;
}

static void PrintServiceUnavailable(DWORD Error)
{
    wprintf(L"Cannot contact UsbDeviceControlService (error %lu).", Error);
    if (Error == ERROR_ACCESS_DENIED)
        wprintf(L" The named pipe requires an Administrator.");
    else
        wprintf(L" Start the service or use --direct.");
    wprintf(L"\n");
}

static int RunServicePolicy(int argc, WCHAR **argv)
{
    PVOID Payload = NULL;
    DWORD PayloadSize = 0;
    PVOID Response = NULL;
    ULONG ResponseSize = 0;
    DWORD Error;

    if (argc == 4 && _wcsicmp(argv[2], L"set") == 0)
    {
        Error = ReadWholeFile(argv[3], &Payload, &PayloadSize);
        if (Error != ERROR_SUCCESS)
        {
            wprintf(L"Cannot read policy file (error %lu).\n", Error);
            return 1;
        }
        Error = ServiceExchange(USB_BFF_SVC_POLICY_APPLY, 0, 0, 0,
                                Payload, PayloadSize, &Response, &ResponseSize);
        free(Payload);
    }
    else if (argc == 5 && _wcsicmp(argv[2], L"set") == 0 &&
             _wcsicmp(argv[4], L"force") == 0)
    {
        wprintf(L"The service mode does not support 'force'; policy versions are synchronized safely.\n");
        return 2;
    }
    else if (argc == 3 && _wcsicmp(argv[2], L"clear") == 0)
    {
        Error = ServiceExchange(USB_BFF_SVC_POLICY_CLEAR, 0, 0, 0,
                                NULL, 0, &Response, &ResponseSize);
        if (Error == ERROR_SUCCESS)
        {
            free(Response);
            wprintf(L"Policy removed.\n");
            return 0;
        }
    }
    else if (argc == 3 && _wcsicmp(argv[2], L"show") == 0)
    {
        USB_BFF_POLICY_SUMMARY_V3 *Summary;
        Error = ServiceExchange(USB_BFF_SVC_GET_STATUS, 0, 0, 0,
                                NULL, 0, &Response, &ResponseSize);
        if (Error == ERROR_SUCCESS)
        {
            Summary = (USB_BFF_POLICY_SUMMARY_V3 *)Response;
            if (ResponseSize != sizeof(*Summary) ||
                Summary->V2.Size != sizeof(*Summary) ||
                Summary->V2.Version != USB_BFF_STRUCTURE_VERSION_V3)
            {
                free(Response);
                wprintf(L"Service returned invalid policy status.\n");
                return 1;
            }
            if (!Summary->V2.Present)
            {
                wprintf(L"No policy installed. source=none lkgPresent=%lu lkgPersisted=%lu lkgStatus=0x%08lX\n",
                        Summary->LkgPresent, Summary->LkgPersisted, (ULONG)Summary->LkgLastStatus);
            }
            else
            {
                wprintf(L"Policy version %lu, mode %ls, rules %lu, id=",
                        Summary->V2.PolicyVersion,
                        Summary->V2.Mode == USB_BFF_MODE_ENFORCE ? L"enforce" : L"audit",
                        Summary->V2.RuleCount);
                PrintGuid(&Summary->V2.PolicyId);
                wprintf(L", effective=");
                PrintTime100ns(Summary->V2.EffectiveTime100ns);
                wprintf(L" source=%ls lkgPresent=%lu lkgPersisted=%lu lkgStatus=0x%08lX\n",
                        Summary->Source == USB_BFF_POLICY_SOURCE_LKG ? L"lkg" :
                        Summary->Source == USB_BFF_POLICY_SOURCE_IOCTL ? L"ioctl" : L"none",
                        Summary->LkgPresent, Summary->LkgPersisted, (ULONG)Summary->LkgLastStatus);
            }
            free(Response);
            return 0;
        }
    }
    else
    {
        wprintf(L"Usage: UsbDeviceControlConsole policy set <file> [force] | clear | show\n");
        return 2;
    }

    if (Error != ERROR_SUCCESS)
    {
        if (Response != NULL && ResponseSize != 0)
            fwprintf(stderr, L"Policy operation failed: %ls\n", (WCHAR *)Response);
        else
            PrintServiceUnavailable(Error);
        free(Response);
        return 1;
    }
    free(Response);
    wprintf(L"Policy applied successfully.\n");
    return 0;
}

static int RunServiceEvents(int argc, WCHAR **argv)
{
    BOOL follow = FALSE;
    BOOL hasAfter = FALSE;
    ULONGLONG after = 0;
    int i;

    for (i = 2; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-f") == 0) follow = TRUE;
        else if (_wcsicmp(argv[i], L"--after") == 0 && i + 1 < argc)
        {
            WCHAR *end = NULL;
            errno = 0;
            after = _wcstoui64(argv[++i], &end, 10);
            if (argv[i][0] == L'-' || errno == ERANGE || end == argv[i] || *end != L'\0')
                return 2;
            hasAfter = TRUE;
        }
        else return 2;
    }

    BOOL skipping = follow && !hasAfter;    // start from "now", like the direct mode
    GUID loadId = {0};
    BOOL haveLoadId = FALSE;

    for (;;)
    {
        PVOID Response = NULL;
        ULONG ResponseSize = 0;
        PUSB_BFF_GET_EVENTS_OUTPUT_V3 Out;
        DWORD Error;

        // A non-follow call must not wait; a follow call waits up to 30s per round trip.
        Error = ServiceExchange(USB_BFF_SVC_EVENTS_AFTER, after,
                                (follow && !skipping) ? 30000 : 0, 0,
                                NULL, 0, &Response, &ResponseSize);
        if (Error != ERROR_SUCCESS)
        {
            if (Response != NULL)
                fwprintf(stderr, L"%ls\n", (WCHAR *)Response);
            else
                PrintServiceUnavailable(Error);
            free(Response);
            return 1;
        }
        if (ResponseSize < (ULONG)FIELD_OFFSET(USB_BFF_GET_EVENTS_OUTPUT_V3, Entries))
        {
            free(Response);
            wprintf(L"Service returned invalid event data.\n");
            return 1;
        }
        Out = (PUSB_BFF_GET_EVENTS_OUTPUT_V3)Response;
        {
            static const GUID Null = {0};
            if (memcmp(&Out->LoadId, &Null, sizeof(GUID)) != 0)
            {
                if (haveLoadId && !IsEqualGUID(&Out->LoadId, &loadId))
                {
                    wprintf(L"The driver was reloaded; restarting the event stream.\n");
                    loadId = Out->LoadId;
                    after = 0;
                    free(Response);
                    continue;
                }
                loadId = Out->LoadId;
                haveLoadId = TRUE;
            }
        }
        if (Out->LostCount != 0) wprintf(L"Warning: %llu event(s) were lost.\n", Out->LostCount);
        for (ULONG k = 0; k < Out->ReturnedCount; k++)
        {
            if (!skipping) PrintEvent(&Out->Entries[k]);
            after = Out->Entries[k].Sequence;
        }
        BOOLEAN done = Out->ReturnedCount < USB_BFF_MAX_EVENTS_PER_CALL;
        free(Response);
        if (skipping) { if (done) skipping = FALSE; continue; }
        if (!follow && done) break;
    }
    return 0;
}

static int RunServiceInventory(BOOL Verbose, BOOL Watch)
{
    ULONG lastSig = 0;
    for (;;)
    {
        PVOID Response = NULL;
        ULONG ResponseSize = 0;
        PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 Out;
        DWORD Error = ServiceExchange(USB_BFF_SVC_ENUM_DEVICES, 0, 0, 0,
                                     NULL, 0, &Response, &ResponseSize);
        if (Error != ERROR_SUCCESS)
        {
            PrintServiceUnavailable(Error);
            free(Response);
            return 1;
        }
        const ULONG Header = (ULONG)FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V2, Entries);
        if (ResponseSize < Header)
        {
            free(Response);
            wprintf(L"Service returned invalid inventory data.\n");
            return 1;
        }
        Out = (PUSB_BFF_ENUM_DEVICES_OUTPUT_V2)Response;
        if (ResponseSize < Header ||
            Out->HeaderSize != Header ||
            Out->Version != USB_BFF_STRUCTURE_VERSION_V2 ||
            Out->EntrySize != sizeof(USB_BFF_DEVICE_INFO_V2) ||
            Out->ReturnedCount > (ResponseSize - Header) / Out->EntrySize)
        {
            free(Response);
            wprintf(L"Service returned invalid inventory data.\n");
            return 1;
        }
        ULONG sig = Signature(Out);
        if (!Watch || sig != lastSig)
        {
            PrintInventory(Out, Verbose);
            lastSig = sig;
        }
        free(Response);
        if (!Watch) return 0;
        Sleep(WATCH_INTERVAL_MS);
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void Usage(void)
{
    wprintf(L"Usage: UsbDeviceControlConsole [-v] [-w]\n"
            L"  -v  verbose (policy, interfaces, instance id, container id)\n"
            L"  -w  watch for changes (Ctrl+C to stop)\n"
            L"  policy set <file> [force] | clear | show\n"
            L"  events [-f] [--after N]\n"
            L"  --direct <policy|events|inventory> ...\n");
}

int wmain(int argc, wchar_t **argv)
{
    BOOL verbose = FALSE;
    BOOL watch = FALSE;
    BOOL direct = FALSE;
    HANDLE device;
    USB_BFF_VERSION_V1 version;
    DWORD err;
    ULONG lastSig = 0;
    BOOL first = TRUE;
    int i;

    if (argc > 1 && _wcsicmp(argv[1], L"--direct") == 0)
    {
        direct = TRUE;
        if (argc > 2 && _wcsicmp(argv[2], L"events") == 0)
            return RunEventsCommand(argc, argv, 3);
        if (argc > 2 && _wcsicmp(argv[2], L"policy") == 0)
            return RunPolicyCommand(argc, argv, 2);
    }
    else
    {
        if (argc > 1 && _wcsicmp(argv[1], L"events") == 0)
            return RunServiceEvents(argc, argv);
        if (argc > 1 && _wcsicmp(argv[1], L"policy") == 0)
            return RunServicePolicy(argc, argv);
    }

    for (i = direct ? 2 : 1; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-v") == 0)      verbose = TRUE;
        else if (_wcsicmp(argv[i], L"-w") == 0) watch = TRUE;
        else if (direct && _wcsicmp(argv[i], L"inventory") == 0) {}
        else
        {
            Usage();
            return 2;
        }
    }

    if (!direct)
        return RunServiceInventory(verbose, watch);

    device = UsbBffClientDriver(GENERIC_READ);
    if (device == INVALID_HANDLE_VALUE)
    {
        err = GetLastError();
        wprintf(L"Cannot open %ls (error %lu).%ls\n", USB_BFF_USER_PATH, err,
                err == ERROR_ACCESS_DENIED ? L" Run from an elevated prompt." :
                err == ERROR_FILE_NOT_FOUND ? L" Is the driver loaded?" : L"");
        return 1;
    }

    err = QueryVersion(device, &version);
    if (err != ERROR_SUCCESS)
    {
        wprintf(L"GET_VERSION failed (error %lu).\n", err);
        CloseHandle(device);
        return 1;
    }

    if (version.ProtocolVersion != USB_BFF_PROTOCOL_VERSION)
    {
        wprintf(L"Protocol mismatch: driver %lu, console %u.\n",
                version.ProtocolVersion, USB_BFF_PROTOCOL_VERSION);
        CloseHandle(device);
        return 1;
    }

    wprintf(L"USB BFF client driver %lu.%lu, protocol %lu\n\n",
            version.DriverVersionMajor, version.DriverVersionMinor, version.ProtocolVersion);

    for (;;)
    {
        PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 out = NULL;

        err = Enumerate(device, &out);
        if (err != ERROR_SUCCESS)
        {
            wprintf(L"ENUM_DEVICES failed (error %lu).\n", err);
            CloseHandle(device);
            return 1;
        }

        if (first || Signature(out) != lastSig)
        {
            if (!first)
            {
                wprintf(L"\n------------------------------------------------------------\n");
            }
            PrintInventory(out, verbose);
            lastSig = Signature(out);
            first = FALSE;
        }

        free(out);

        if (!watch)
        {
            break;
        }

        Sleep(WATCH_INTERVAL_MS);
    }

    CloseHandle(device);
    return 0;
}
