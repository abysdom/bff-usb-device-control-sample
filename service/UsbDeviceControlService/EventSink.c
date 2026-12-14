#include "EventSink.h"
#include <stdio.h>
#include <stdarg.h>
#include <wchar.h>
#include <sddl.h>

#define LINE_CHARS 2048

// ---------------------------------------------------------------------------
// Name tables
// ---------------------------------------------------------------------------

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

static const WCHAR *DecisionName(ULONG Decision)
{
    switch (Decision)
    {
    case USB_BFF_DECISION_ALLOW: return L"Allow";
    case USB_BFF_DECISION_AUDIT: return L"Audit";
    case USB_BFF_DECISION_BLOCK: return L"Block";
    default: return L"None";
    }
}

static const WCHAR *EnforcementName(ULONG Value)
{
    switch (Value)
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
    case USB_BFF_REASON_RULE: return L"Rule";
    case USB_BFF_REASON_DEFAULT: return L"Default";
    case USB_BFF_REASON_NO_POLICY: return L"NoPolicy";
    case USB_BFF_REASON_PROTECTED: return L"Protected";
    case USB_BFF_REASON_IDENTITY_UNAVAILABLE: return L"IdentityUnavailable";
    case USB_BFF_REASON_AUDIT_ONLY: return L"AuditOnly";
    case USB_BFF_REASON_ENFORCEMENT_OFF: return L"EnforcementOff";
    default: return L"None";
    }
}

static const WCHAR *CategoryName(ULONG Category)
{
    switch (Category)
    {
    case USB_BFF_CATEGORY_MASS_STORAGE: return L"MassStorage";
    case USB_BFF_CATEGORY_HID: return L"HID";
    case USB_BFF_CATEGORY_AUDIO: return L"Audio";
    case USB_BFF_CATEGORY_NETWORK: return L"Network";
    case USB_BFF_CATEGORY_COMPOSITE: return L"Composite";
    case USB_BFF_CATEGORY_OTHER: return L"Other";
    default: return L"Unknown";
    }
}

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------

// Escapes backslash, quote and control characters. Dst is always NUL terminated.
static void JsonEscape(const WCHAR *Src, WCHAR *Dst, size_t DstChars)
{
    size_t Out = 0;

    for (; *Src != L'\0' && Out + 7 < DstChars; Src++)
    {
        WCHAR C = *Src;
        if (C == L'"' || C == L'\\')
        {
            Dst[Out++] = L'\\';
            Dst[Out++] = C;
        }
        else if (C < 0x20)
        {
            _snwprintf_s(Dst + Out, DstChars - Out, _TRUNCATE, L"\\u%04X", (unsigned)C);
            Out += 6;
        }
        else
        {
            Dst[Out++] = C;
        }
    }
    Dst[Out] = L'\0';
}

static void FormatGuid(const GUID *G, WCHAR *Out, size_t Chars)
{
    _snwprintf_s(Out, Chars, _TRUNCATE,
                 L"{%08lX-%04hX-%04hX-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                 G->Data1, G->Data2, G->Data3,
                 G->Data4[0], G->Data4[1], G->Data4[2], G->Data4[3],
                 G->Data4[4], G->Data4[5], G->Data4[6], G->Data4[7]);
}

// 100 ns system time (FILETIME epoch, UTC) -> ISO 8601, or an empty string.
static void FormatTime(ULONGLONG Time, WCHAR *Out, size_t Chars)
{
    FILETIME Ft;
    SYSTEMTIME St;

    Ft.dwLowDateTime = (DWORD)(Time & 0xffffffffUL);
    Ft.dwHighDateTime = (DWORD)(Time >> 32);
    if (Time == 0 || !FileTimeToSystemTime(&Ft, &St))
    {
        Out[0] = L'\0';
        return;
    }
    _snwprintf_s(Out, Chars, _TRUNCATE, L"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                 St.wYear, St.wMonth, St.wDay, St.wHour, St.wMinute, St.wSecond,
                 St.wMilliseconds);
}

// Appends formatted text; truncates instead of aborting when the buffer is full.
static void AppendF(WCHAR *Buf, size_t Cap, const WCHAR *Format, ...)
{
    size_t Len = wcslen(Buf);
    va_list Args;

    if (Len + 1 >= Cap) return;
    va_start(Args, Format);
    _vsnwprintf_s(Buf + Len, Cap - Len, _TRUNCATE, Format, Args);
    va_end(Args);
}

// ---------------------------------------------------------------------------
// File handling
// ---------------------------------------------------------------------------

static void RotateFiles(JSONL_SINK *Sink)
{
    WCHAR Old[MAX_PATH + 8], New[MAX_PATH + 8];
    DWORD i;

    for (i = Sink->Keep; i > 1; i--)
    {
        swprintf_s(Old, ARRAYSIZE(Old), L"%ls.%lu", Sink->Path, i - 1);
        swprintf_s(New, ARRAYSIZE(New), L"%ls.%lu", Sink->Path, i);
        MoveFileExW(Old, New, MOVEFILE_REPLACE_EXISTING);
    }
    swprintf_s(Old, ARRAYSIZE(Old), L"%ls.1", Sink->Path);
    MoveFileExW(Sink->Path, Old, MOVEFILE_REPLACE_EXISTING);
}

static void EnsureOpen(JSONL_SINK *Sink)
{
    LARGE_INTEGER Size;

    if (Sink->Path[0] == L'\0') return;     // the sink failed to open; nothing to retry

    if (Sink->File != INVALID_HANDLE_VALUE && Sink->Size >= Sink->MaxBytes)
    {
        CloseHandle(Sink->File);
        Sink->File = INVALID_HANDLE_VALUE;
        RotateFiles(Sink);
    }

    if (Sink->File == INVALID_HANDLE_VALUE)
    {
        Sink->File = CreateFileW(Sink->Path, FILE_APPEND_DATA, FILE_SHARE_READ,
                                 NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        Sink->Size = 0;
        // Continue counting from the existing file, so a restart does not reset the limit.
        if (Sink->File != INVALID_HANDLE_VALUE && GetFileSizeEx(Sink->File, &Size))
        {
            Sink->Size = (ULONGLONG)Size.QuadPart;
        }
    }
}

static void WriteLine(JSONL_SINK *Sink, const WCHAR *Line)
{
    char Utf8[LINE_CHARS * 3];
    DWORD Written = 0;
    int Count;

    EnsureOpen(Sink);
    if (Sink->File == INVALID_HANDLE_VALUE) return;

    Count = WideCharToMultiByte(CP_UTF8, 0, Line, -1, Utf8, (int)sizeof(Utf8), NULL, NULL);
    if (Count > 1 && WriteFile(Sink->File, Utf8, (DWORD)(Count - 1), &Written, NULL))
    {
        Sink->Size += Written;
    }
}

DWORD JsonlSinkOpen(JSONL_SINK *Sink, const WCHAR *Path, DWORD MaxBytes, DWORD Keep)
{
    WCHAR Directory[MAX_PATH];
    WCHAR *Slash;

    ZeroMemory(Sink, sizeof(*Sink));
    Sink->File = INVALID_HANDLE_VALUE;
    Sink->MaxBytes = MaxBytes ? MaxBytes : 8 * 1024 * 1024;
    Sink->Keep = Keep ? Keep : 3;
    wcsncpy_s(Sink->Path, ARRAYSIZE(Sink->Path), Path, _TRUNCATE);

    wcsncpy_s(Directory, ARRAYSIZE(Directory), Path, _TRUNCATE);
    Slash = wcsrchr(Directory, L'\\');
    if (Slash != NULL)
    {
        *Slash = L'\0';
        SECURITY_ATTRIBUTES Attributes;
        ZeroMemory(&Attributes, sizeof(Attributes));
        Attributes.nLength = sizeof(Attributes);
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1,
                &Attributes.lpSecurityDescriptor, NULL))
        {
            CreateDirectoryW(Directory, &Attributes);
            LocalFree(Attributes.lpSecurityDescriptor);
        }
        else
        {
            CreateDirectoryW(Directory, NULL);
        }
    }

    EnsureOpen(Sink);
    if (Sink->File == INVALID_HANDLE_VALUE)
    {
        DWORD Error = GetLastError();
        Sink->Path[0] = L'\0';              // disables later retries
        return Error ? Error : ERROR_OPEN_FAILED;
    }
    return ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

void JsonlSinkWrite(JSONL_SINK *Sink, const GUID *LoadId, const USB_BFF_EVENT_V3 *Event)
{
    WCHAR Line[LINE_CHARS];
    WCHAR Load[48], Policy[48], Time[40];
    WCHAR Raw[USB_BFF_MAX_STRING], Instance[USB_BFF_MAX_STRING * 2 + 8];

    FormatGuid(LoadId, Load, ARRAYSIZE(Load));
    FormatGuid(&Event->PolicyId, Policy, ARRAYSIZE(Policy));
    FormatTime(Event->Time100ns, Time, ARRAYSIZE(Time));

    Line[0] = L'\0';
    AppendF(Line, ARRAYSIZE(Line),
            L"{\"loadId\":\"%ls\",\"seq\":%I64u,\"time\":\"%ls\",\"type\":\"%ls\"",
            Load, Event->Sequence, Time, EventName(Event->Type));

    if (Event->Type <= USB_BFF_EVENT_POLICY_REVOKED)
    {
        // Device event.
        wcsncpy_s(Raw, ARRAYSIZE(Raw), Event->InstanceId, _TRUNCATE);
        JsonEscape(Raw, Instance, ARRAYSIZE(Instance));
        AppendF(Line, ARRAYSIZE(Line),
                L",\"decision\":\"%ls\",\"enforcement\":\"%ls\",\"reason\":\"%ls\","
                L"\"reasonCode\":%lu,\"restartRequired\":%ls,\"policyId\":\"%ls\","
                L"\"policyVersion\":%lu,\"vid\":\"%04X\",\"pid\":\"%04X\","
                L"\"instanceId\":\"%ls\",\"category\":\"%ls\",\"composite\":%ls,"
                L"\"port\":%lu}",
                DecisionName(Event->Decision), EnforcementName(Event->Enforcement),
                ReasonName(Event->Reason), Event->ReasonCode,
                Event->RestartRequired ? L"true" : L"false", Policy,
                Event->PolicyVersion, Event->VID, Event->PID, Instance,
                CategoryName(Event->Category), Event->IsComposite ? L"true" : L"false",
                Event->PortNumber);
    }
    else
    {
        // Policy event.
        AppendF(Line, ARRAYSIZE(Line), L",\"status\":\"0x%08lX\"}", (ULONG)Event->Status);
    }
    AppendF(Line, ARRAYSIZE(Line), L"\n");
    WriteLine(Sink, Line);
}

void JsonlSinkNote(JSONL_SINK *Sink, const GUID *LoadId, const WCHAR *Type, ULONGLONG Value)
{
    WCHAR Line[LINE_CHARS];
    WCHAR Load[48], Time[40];
    FILETIME Ft;
    ULARGE_INTEGER Now;

    GetSystemTimeAsFileTime(&Ft);
    Now.LowPart = Ft.dwLowDateTime;
    Now.HighPart = Ft.dwHighDateTime;
    FormatTime(Now.QuadPart, Time, ARRAYSIZE(Time));
    FormatGuid(LoadId, Load, ARRAYSIZE(Load));

    Line[0] = L'\0';
    AppendF(Line, ARRAYSIZE(Line),
            L"{\"loadId\":\"%ls\",\"time\":\"%ls\",\"type\":\"%ls\",\"value\":%I64u}\n",
            Load, Time, Type, Value);
    WriteLine(Sink, Line);
}

void JsonlSinkDevice(JSONL_SINK *Sink, const GUID *LoadId, const USB_BFF_DEVICE_INFO_V2 *Device)
{
    WCHAR Line[LINE_CHARS];
    WCHAR Load[48], Time[40];
    WCHAR Raw[USB_BFF_MAX_STRING], Instance[USB_BFF_MAX_STRING * 2 + 8];
    FILETIME Ft;
    ULARGE_INTEGER Now;

    GetSystemTimeAsFileTime(&Ft);
    Now.LowPart = Ft.dwLowDateTime;
    Now.HighPart = Ft.dwHighDateTime;
    FormatTime(Now.QuadPart, Time, ARRAYSIZE(Time));
    FormatGuid(LoadId, Load, ARRAYSIZE(Load));
    wcsncpy_s(Raw, ARRAYSIZE(Raw), Device->V1.InstanceId, _TRUNCATE);
    JsonEscape(Raw, Instance, ARRAYSIZE(Instance));

    Line[0] = L'\0';
    AppendF(Line, ARRAYSIZE(Line),
            L"{\"loadId\":\"%ls\",\"time\":\"%ls\",\"type\":\"snapshotDevice\","
            L"\"decision\":\"%ls\",\"enforcement\":\"%ls\",\"restartRequired\":%ls,"
            L"\"vid\":\"%04X\",\"pid\":\"%04X\",\"instanceId\":\"%ls\",\"category\":\"%ls\"}\n",
            Load, Time, DecisionName(Device->Decision), EnforcementName(Device->Enforcement),
            Device->RestartRequired ? L"true" : L"false", Device->V1.VID, Device->V1.PID,
            Instance, CategoryName(Device->V1.Category));
    WriteLine(Sink, Line);
}

void JsonlSinkClose(JSONL_SINK *Sink)
{
    if (Sink->File != INVALID_HANDLE_VALUE)
    {
        CloseHandle(Sink->File);
        Sink->File = INVALID_HANDLE_VALUE;
    }
}

// ---------------------------------------------------------------------------
// Function table
// ---------------------------------------------------------------------------

static DWORD TableOpen(PVOID Ctx)
{
    // JsonlSinkOpen has already run (it needs the configuration).
    return ((JSONL_SINK *)Ctx)->File != INVALID_HANDLE_VALUE ? ERROR_SUCCESS : ERROR_OPEN_FAILED;
}

static VOID TableWrite(PVOID Ctx, const GUID *LoadId, const USB_BFF_EVENT_V3 *Event)
{
    JsonlSinkWrite((JSONL_SINK *)Ctx, LoadId, Event);
}

static VOID TableNote(PVOID Ctx, const GUID *LoadId, const WCHAR *Type, ULONGLONG Value)
{
    JsonlSinkNote((JSONL_SINK *)Ctx, LoadId, Type, Value);
}

static VOID TableDevice(PVOID Ctx, const GUID *LoadId, const USB_BFF_DEVICE_INFO_V2 *Device)
{
    JsonlSinkDevice((JSONL_SINK *)Ctx, LoadId, Device);
}

static VOID TableClose(PVOID Ctx)
{
    JsonlSinkClose((JSONL_SINK *)Ctx);
}

void JsonlSinkGetInterface(JSONL_SINK *Jsonl, EVENT_SINK *Sink)
{
    Sink->Open = TableOpen;
    Sink->Write = TableWrite;
    Sink->Note = TableNote;
    Sink->Device = TableDevice;
    Sink->Close = TableClose;
    Sink->Ctx = Jsonl;
}
