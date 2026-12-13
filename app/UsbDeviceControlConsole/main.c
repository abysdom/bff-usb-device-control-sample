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

static WCHAR *Trim(WCHAR *Text)
{
    WCHAR *end;

    while (*Text == L' ' || *Text == L'\t' || *Text == L'\r' || *Text == L'\n')
    {
        Text++;
    }

    end = Text + wcslen(Text);
    while (end > Text && (end[-1] == L' ' || end[-1] == L'\t' ||
                          end[-1] == L'\r' || end[-1] == L'\n'))
    {
        *--end = L'\0';
    }
    return Text;
}

static BOOL ParseNumber(const WCHAR *Text, int Base, ULONG *Value)
{
    WCHAR *end;
    unsigned long value;

    errno = 0;
    value = wcstoul(Text, &end, Base);
    if (errno != 0 || end == Text || *end != L'\0' || value > 0xffffffffUL)
    {
        return FALSE;
    }
    *Value = (ULONG)value;
    return TRUE;
}

static BOOL ParseDecision(const WCHAR *Text, ULONG *Decision)
{
    if (_wcsicmp(Text, L"allow") == 0) *Decision = USB_BFF_DECISION_ALLOW;
    else if (_wcsicmp(Text, L"block") == 0) *Decision = USB_BFF_DECISION_BLOCK;
    else if (_wcsicmp(Text, L"audit") == 0) *Decision = USB_BFF_DECISION_AUDIT;
    else return FALSE;
    return TRUE;
}

static BOOL ParseCategory(const WCHAR *Text, ULONG *Mask)
{
    ULONG category;

    if (_wcsicmp(Text, L"massstorage") == 0) category = USB_BFF_CATEGORY_MASS_STORAGE;
    else if (_wcsicmp(Text, L"hid") == 0) category = USB_BFF_CATEGORY_HID;
    else if (_wcsicmp(Text, L"audio") == 0) category = USB_BFF_CATEGORY_AUDIO;
    else if (_wcsicmp(Text, L"network") == 0) category = USB_BFF_CATEGORY_NETWORK;
    else if (_wcsicmp(Text, L"composite") == 0) category = USB_BFF_CATEGORY_COMPOSITE;
    else if (_wcsicmp(Text, L"other") == 0) category = USB_BFF_CATEGORY_OTHER;
    else return FALSE;

    *Mask = 1UL << category;
    return TRUE;
}

static BOOL ParseGuid(const WCHAR *Text, GUID *Guid)
{
    unsigned long d1;
    unsigned int d2, d3, d4[8];
    int fields;
    const WCHAR *value = Text;
    WCHAR buffer[64];

    if (*value == L'{')
    {
        size_t length = wcslen(value);
        if (length < 2 || value[length - 1] != L'}' || length >= _countof(buffer))
        {
            return FALSE;
        }
        wcscpy_s(buffer, _countof(buffer), value + 1);
        buffer[length - 2] = L'\0';
        value = buffer;
    }
    if (wcslen(value) != 36 ||
        value[8] != L'-' || value[13] != L'-' ||
        value[18] != L'-' || value[23] != L'-')
    {
        return FALSE;
    }

    fields = swscanf_s(value,
                       L"%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                       &d1, &d2, &d3,
                       &d4[0], &d4[1], &d4[2], &d4[3],
                       &d4[4], &d4[5], &d4[6], &d4[7]);
    if (fields != 11)
    {
        return FALSE;
    }

    Guid->Data1 = (ULONG)d1;
    Guid->Data2 = (USHORT)d2;
    Guid->Data3 = (USHORT)d3;
    for (fields = 0; fields < 8; fields++)
    {
        Guid->Data4[fields] = (UCHAR)d4[fields];
    }
    return TRUE;
}

static DWORD ParsePolicyRule(WCHAR *Line, PUSB_BFF_POLICY_RULE_V2 Rule)
{
    WCHAR *context = NULL;
    WCHAR *token;
    BOOL haveDecision = FALSE;

    ZeroMemory(Rule, sizeof(*Rule));
    Rule->Size = sizeof(*Rule);
    Rule->Decision = USB_BFF_DECISION_ALLOW;

    token = wcstok_s(Line, L" \t", &context);
    while ((token = wcstok_s(NULL, L" \t", &context)) != NULL)
    {
        WCHAR *equals = wcschr(token, L'=');
        WCHAR *key;
        WCHAR *value;
        ULONG number;

        if (equals == NULL)
        {
            return ERROR_INVALID_DATA;
        }
        *equals = L'\0';
        key = token;
        value = equals + 1;

        if (_wcsicmp(key, L"priority") == 0)
        {
            if (!ParseNumber(value, 10, &Rule->Priority)) return ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(key, L"vid") == 0)
        {
            if (!ParseNumber(value, 16, &number) || number > 0xffff) return ERROR_INVALID_DATA;
            Rule->VID = (USHORT)number;
            Rule->MatchFlags |= USB_BFF_MATCH_VID;
        }
        else if (_wcsicmp(key, L"pid") == 0)
        {
            if (!ParseNumber(value, 16, &number) || number > 0xffff) return ERROR_INVALID_DATA;
            Rule->PID = (USHORT)number;
            Rule->MatchFlags |= USB_BFF_MATCH_PID;
        }
        else if (_wcsicmp(key, L"serial") == 0)
        {
            if (wcslen(value) == 0 || wcslen(value) >= USB_BFF_MAX_RULE_SERIAL) return ERROR_INVALID_DATA;
            wcscpy_s(Rule->Serial, _countof(Rule->Serial), value);
            Rule->MatchFlags |= USB_BFF_MATCH_SERIAL;
        }
        else if (_wcsicmp(key, L"category") == 0)
        {
            if (!ParseCategory(value, &Rule->CategoryMask)) return ERROR_INVALID_DATA;
            Rule->MatchFlags |= USB_BFF_MATCH_CATEGORY;
        }
        else if (_wcsicmp(key, L"interface") == 0 || _wcsicmp(key, L"interfacecategory") == 0)
        {
            if (!ParseCategory(value, &Rule->InterfaceCategoryMask)) return ERROR_INVALID_DATA;
            Rule->MatchFlags |= USB_BFF_MATCH_INTERFACE_CATEGORY;
        }
        else if (_wcsicmp(key, L"container") == 0)
        {
            if (!ParseGuid(value, &Rule->ContainerId)) return ERROR_INVALID_DATA;
            Rule->MatchFlags |= USB_BFF_MATCH_CONTAINER;
        }
        else if (_wcsicmp(key, L"decision") == 0)
        {
            if (!ParseDecision(value, &Rule->Decision)) return ERROR_INVALID_DATA;
            haveDecision = TRUE;
        }
        else if (_wcsicmp(key, L"reason") == 0)
        {
            if (!ParseNumber(value, 10, &Rule->ReasonCode)) return ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(key, L"override") == 0 && _wcsicmp(value, L"protected") == 0)
        {
            Rule->RuleFlags |= USB_BFF_RULE_OVERRIDE_PROTECTED;
        }
        else
        {
            return ERROR_INVALID_DATA;
        }
    }

    return Rule->MatchFlags != 0 && haveDecision ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

static DWORD LoadPolicyFile(const WCHAR *Path, PVOID *Buffer, DWORD *BufferSize)
{
    FILE *file = NULL;
    WCHAR line[512];
    PUSB_BFF_POLICY_HEADER_V2 policy;
    DWORD count = 0;
    DWORD lineNumber = 0;
    DWORD result = ERROR_SUCCESS;
    SIZE_T capacity = FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) +
                      USB_BFF_MAX_RULES * sizeof(USB_BFF_POLICY_RULE_V2);
    errno_t openError;

    *Buffer = NULL;
    *BufferSize = 0;
    openError = _wfopen_s(&file, Path, L"rt");
    if (openError != 0 || file == NULL)
    {
        return openError == ENOENT ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED;
    }

    policy = (PUSB_BFF_POLICY_HEADER_V2)calloc(1, capacity);
    if (policy == NULL)
    {
        fclose(file);
        return ERROR_OUTOFMEMORY;
    }
    policy->Version = USB_BFF_STRUCTURE_VERSION_V2;
    policy->Mode = USB_BFF_MODE_ENFORCE;
    policy->DefaultDecision = USB_BFF_DECISION_ALLOW;
    policy->IdentityUnavailableDecision = USB_BFF_DECISION_ALLOW;
    policy->RevokeMode = USB_BFF_REVOKE_CYCLE_PORT;
    policy->CompositeBlockAction = USB_BFF_COMPOSITE_FAIL_CALLBACK;
    policy->HideBlockedDevices = 1;

    while (fgetws(line, _countof(line), file) != NULL)
    {
        WCHAR *text = Trim(line);
        WCHAR *equals;
        lineNumber++;

        if (*text == L'\0' || *text == L'#' || *text == L';')
        {
            continue;
        }
        if (_wcsnicmp(text, L"rule ", 5) == 0)
        {
            if (count == USB_BFF_MAX_RULES)
            {
                result = ERROR_BUFFER_OVERFLOW;
                break;
            }
            result = ParsePolicyRule(text, &policy->Rules[count]);
            if (result != ERROR_SUCCESS) break;
            count++;
            continue;
        }

        equals = wcschr(text, L'=');
        if (equals == NULL)
        {
            result = ERROR_INVALID_DATA;
            break;
        }
        *equals = L'\0';
        text = Trim(text);
        equals = Trim(equals + 1);

        if (_wcsicmp(text, L"mode") == 0)
        {
            if (_wcsicmp(equals, L"enforce") == 0) policy->Mode = USB_BFF_MODE_ENFORCE;
            else if (_wcsicmp(equals, L"audit") == 0) policy->Mode = USB_BFF_MODE_AUDIT_ONLY;
            else result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"default") == 0)
        {
            if (!ParseDecision(equals, &policy->DefaultDecision)) result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"identityunavailable") == 0)
        {
            if (!ParseDecision(equals, &policy->IdentityUnavailableDecision)) result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"id") == 0)
        {
            if (!ParseGuid(equals, &policy->PolicyId)) result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"version") == 0)
        {
            if (!ParseNumber(equals, 10, &policy->PolicyVersion)) result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"revoke") == 0)
        {
            if (_wcsicmp(equals, L"cycleport") == 0) policy->RevokeMode = USB_BFF_REVOKE_CYCLE_PORT;
            else if (_wcsicmp(equals, L"disable") == 0) policy->RevokeMode = USB_BFF_REVOKE_DISABLE;
            else if (_wcsicmp(equals, L"failed") == 0) policy->RevokeMode = USB_BFF_REVOKE_FAILED;
            else result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"composite") == 0)
        {
            if (_wcsicmp(equals, L"failcallback") == 0) policy->CompositeBlockAction = USB_BFF_COMPOSITE_FAIL_CALLBACK;
            else if (_wcsicmp(equals, L"revoke") == 0) policy->CompositeBlockAction = USB_BFF_COMPOSITE_REVOKE;
            else result = ERROR_INVALID_DATA;
        }
        else if (_wcsicmp(text, L"hide") == 0)
        {
            if (_wcsicmp(equals, L"yes") == 0) policy->HideBlockedDevices = 1;
            else if (_wcsicmp(equals, L"no") == 0) policy->HideBlockedDevices = 0;
            else result = ERROR_INVALID_DATA;
        }
        else
        {
            result = ERROR_INVALID_DATA;
        }

        if (result != ERROR_SUCCESS)
        {
            break;
        }
    }

    if (result == ERROR_SUCCESS && ferror(file))
    {
        result = ERROR_READ_FAULT;
    }
    fclose(file);

    if (result != ERROR_SUCCESS)
    {
        fwprintf(stderr, L"Invalid policy file at line %lu.\n", lineNumber);
        free(policy);
        return result;
    }

    policy->RuleCount = count;
    policy->Size = (ULONG)(FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) +
                           count * sizeof(USB_BFF_POLICY_RULE_V2));
    *Buffer = policy;
    *BufferSize = policy->Size;
    return ERROR_SUCCESS;
}

static int RunPolicyCommand(int argc, WCHAR **argv)
{
    HANDLE device;
    DWORD error;

    if ((argc == 4 || argc == 5) && _wcsicmp(argv[2], L"set") == 0)
    {
        PVOID policy;
        DWORD policySize;
        DWORD returned = 0;
        BOOL force = FALSE;

        if (argc == 5)
        {
            if (_wcsicmp(argv[4], L"force") != 0)
            {
                wprintf(L"Usage: UsbDeviceControlConsole policy set <file> [force] | clear | show\n");
                return 2;
            }
            force = TRUE;
        }

        error = LoadPolicyFile(argv[3], &policy, &policySize);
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

    if (argc == 3 && _wcsicmp(argv[2], L"clear") == 0)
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

    if (argc == 3 && _wcsicmp(argv[2], L"show") == 0)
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
// main
// ---------------------------------------------------------------------------

static void Usage(void)
{
    wprintf(L"Usage: UsbDeviceControlConsole [-v] [-w]\n"
            L"  -v  verbose (policy, interfaces, instance id, container id)\n"
            L"  -w  watch for changes (Ctrl+C to stop)\n"
            L"  policy set <file> [force] | clear | show\n"
            L"  events [-f] [--after N]\n"
            L"  --direct events [-f] [--after N]\n");
}

int wmain(int argc, wchar_t **argv)
{
    BOOL verbose = FALSE;
    BOOL watch = FALSE;
    HANDLE device;
    USB_BFF_VERSION_V1 version;
    DWORD err;
    ULONG lastSig = 0;
    BOOL first = TRUE;
    int i;

    if (argc > 1 && _wcsicmp(argv[1], L"events") == 0)
    {
        return RunEventsCommand(argc, argv, 2);
    }
    if (argc > 2 && _wcsicmp(argv[1], L"--direct") == 0 &&
        _wcsicmp(argv[2], L"events") == 0)
    {
        return RunEventsCommand(argc, argv, 3);
    }
    if (argc > 1 && _wcsicmp(argv[1], L"policy") == 0)
    {
        return RunPolicyCommand(argc, argv);
    }

    for (i = 1; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-v") == 0)      verbose = TRUE;
        else if (_wcsicmp(argv[i], L"-w") == 0) watch = TRUE;
        else
        {
            Usage();
            return 2;
        }
    }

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
