#include "PolicySync.h"
#include "Common.h"
#include "..\..\shared\PolicyText.h"

#include <stdlib.h>
#include <wchar.h>

// Serializes reconcile runs: the event pump reconnects and the file watcher both call into here.
static SRWLOCK g_SyncLock = SRWLOCK_INIT;

// Remembers the last warning so that an unchanged situation is logged once, not on every run.
static struct
{
    BOOL  Valid;
    GUID  Id;
    ULONG Version;
    ULONG Kind;
} g_LastWarn;

static BOOL ShouldWarn(const GUID *Id, ULONG Version, ULONG Kind)
{
    if (g_LastWarn.Valid && g_LastWarn.Kind == Kind && g_LastWarn.Version == Version &&
        IsEqualGUID(&g_LastWarn.Id, Id))
    {
        return FALSE;
    }
    g_LastWarn.Valid = TRUE;
    g_LastWarn.Id = *Id;
    g_LastWarn.Version = Version;
    g_LastWarn.Kind = Kind;
    return TRUE;
}

typedef struct _FILE_POLICY_SOURCE
{
    WCHAR Path[MAX_PATH];
    HANDLE ChangeNotification;
} FILE_POLICY_SOURCE;

static DWORD FilePolicyFetch(
    PVOID Ctx,
    PVOID *Blob,
    PDWORD Size,
    GUID *PolicyId,
    ULONG *Version)
{
    FILE_POLICY_SOURCE *Source = (FILE_POLICY_SOURCE *)Ctx;
    PUSB_BFF_POLICY_HEADER_V2 Policy;
    POLICY_TEXT_ERROR Error;
    DWORD Result;

    *Blob = NULL;
    *Size = 0;
    ZeroMemory(PolicyId, sizeof(*PolicyId));
    *Version = 0;

    Result = PolicyTextLoadFile(Source->Path, Blob, Size, &Error);
    if (Result != ERROR_SUCCESS)
    {
        if (Error.Line != 0)
        {
            SvcLog(L"Policy parse failed at line %lu: %ls.", Error.Line, Error.Message);
        }
        else
        {
            SvcLog(L"Cannot load policy file '%ls' (error %lu).", Source->Path, Result);
        }
        return Result;
    }

    // A policy without rules is valid: its size is the offset of Rules, not sizeof(*Policy)
    // (which includes one rule).
    Policy = (PUSB_BFF_POLICY_HEADER_V2)*Blob;
    if (*Size < FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) ||
        Policy->Size != *Size ||
        Policy->Version != USB_BFF_STRUCTURE_VERSION_V2)
    {
        free(*Blob);
        *Blob = NULL;
        *Size = 0;
        SvcLog(L"Policy file '%ls' produced an invalid wire blob.", Source->Path);
        return ERROR_INVALID_DATA;
    }
    *PolicyId = Policy->PolicyId;
    *Version = Policy->PolicyVersion;
    return ERROR_SUCCESS;
}

static HANDLE FilePolicyChangeEvent(PVOID Ctx)
{
    FILE_POLICY_SOURCE *Source = (FILE_POLICY_SOURCE *)Ctx;
    return Source->ChangeNotification;
}

static VOID CloseDirectoryNotification(FILE_POLICY_SOURCE *Source)
{
    if (Source->ChangeNotification != NULL)
    {
        FindCloseChangeNotification(Source->ChangeNotification);
        Source->ChangeNotification = NULL;
    }
}

static DWORD OpenDirectoryNotification(FILE_POLICY_SOURCE *Source)
{
    WCHAR Directory[MAX_PATH];
    WCHAR *Separator;

    CloseDirectoryNotification(Source);
    wcscpy_s(Directory, ARRAYSIZE(Directory), Source->Path);
    Separator = wcsrchr(Directory, L'\\');
    if (Separator == NULL) Separator = wcsrchr(Directory, L'/');
    if (Separator != NULL) *Separator = L'\0';
    if (Directory[0] == L'\0') wcscpy_s(Directory, ARRAYSIZE(Directory), L".");

    Source->ChangeNotification = FindFirstChangeNotificationW(
        Directory,
        FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME |
        FILE_NOTIFY_CHANGE_LAST_WRITE |
        FILE_NOTIFY_CHANGE_SIZE);
    return Source->ChangeNotification == NULL ? GetLastError() : ERROR_SUCCESS;
}

// The driver's LKG can be turned off by the administrator; then "not persisted" is expected
// and must neither be reported nor trigger a push.
static BOOL DriverLkgEnabled(DRIVER_CLIENT *Client)
{
    USB_BFF_CAPABILITIES_V3 Caps;

    return DriverClientGetCapabilities(Client, &Caps) == ERROR_SUCCESS && Caps.LkgEnabled != 0;
}

static DWORD ReconcileLocked(DRIVER_CLIENT *Client, POLICY_SOURCE *Source)
{
    USB_BFF_POLICY_SUMMARY_V3 Summary;
    PVOID Blob = NULL;
    DWORD Size = 0;
    GUID SourceId;
    ULONG SourceVersion = 0;
    DWORD Error;
    BOOL ShouldPush = FALSE;
    BOOL SamePolicy = FALSE;

    ZeroMemory(&SourceId, sizeof(SourceId));
    Error = DriverClientGetPolicy(Client, &Summary);
    if (Error != ERROR_SUCCESS) return Error;

    Error = Source->Fetch(Source->Ctx, &Blob, &Size, &SourceId, &SourceVersion);
    if (Error != ERROR_SUCCESS)
    {
        // A missing or unreadable source never changes the installed policy, and retrying
        // would not help: the next change of the source triggers a new attempt.
        return ERROR_SUCCESS;
    }

    if (!Summary.V2.Present)
    {
        ShouldPush = TRUE;
    }
    else if (IsEqualGUID(&SourceId, &Summary.V2.PolicyId) &&
             SourceVersion == Summary.V2.PolicyVersion)
    {
        // Idempotent: this is the usual case after a restart, because the driver loaded the
        // same policy from its LKG. Only a policy that failed to persist is pushed again.
        SamePolicy = TRUE;
        g_LastWarn.Valid = FALSE;
        ShouldPush = (Summary.LkgPersisted == 0) && DriverLkgEnabled(Client);
    }
    else if (SourceVersion > Summary.V2.PolicyVersion)
    {
        ShouldPush = TRUE;
    }
    else if (SourceVersion < Summary.V2.PolicyVersion)
    {
        if (ShouldWarn(&SourceId, SourceVersion, 1))
        {
            SvcLog(L"Policy rollback prevented: source version %lu, installed version %lu.",
                   SourceVersion, Summary.V2.PolicyVersion);
        }
    }
    else if (ShouldWarn(&SourceId, SourceVersion, 2))
    {
        SvcLog(L"Policy id differs for version %lu; push prevented.", SourceVersion);
    }

    if (ShouldPush)
    {
        Error = DriverClientSetPolicyEx(Client, Blob, Size,
                                        SamePolicy ? USB_BFF_SET_POLICY_FORCE : 0);
        if (Error == ERROR_REVISION_MISMATCH)
        {
            // Lost a race with a newer policy; treated like a rollback, not as a failure.
            SvcLog(L"Policy push rejected: a newer policy is installed.");
            Error = ERROR_SUCCESS;
        }
        else if (Error == ERROR_SUCCESS)
        {
            USB_BFF_POLICY_SUMMARY_V3 Verify;

            if (DriverClientGetPolicy(Client, &Verify) == ERROR_SUCCESS &&
                Verify.V2.Present &&
                IsEqualGUID(&SourceId, &Verify.V2.PolicyId) &&
                SourceVersion == Verify.V2.PolicyVersion)
            {
                if (Verify.LkgPersisted == 0 && DriverLkgEnabled(Client))
                {
                    // The next reconcile pushes it again (same id and version).
                    SvcLog(L"Policy is installed but not persisted to LKG (status 0x%08lX).",
                           (ULONG)Verify.LkgLastStatus);
                }
                else
                {
                    SvcLog(L"Policy synchronized: id=%08lX version=%lu.",
                           SourceId.Data1, SourceVersion);
                }
            }
        }
    }
    free(Blob);
    return Error;
}

DWORD PolicySyncReconcile(DRIVER_CLIENT *Client, POLICY_SOURCE *Source)
{
    DWORD Error;

    AcquireSRWLockExclusive(&g_SyncLock);
    Error = ReconcileLocked(Client, Source);
    ReleaseSRWLockExclusive(&g_SyncLock);
    return Error;
}

DWORD PolicySyncReconcileFile(DRIVER_CLIENT *Client, LPCWSTR PolicyPath)
{
    FILE_POLICY_SOURCE Source;
    POLICY_SOURCE Interface;

    ZeroMemory(&Source, sizeof(Source));
    wcscpy_s(Source.Path, ARRAYSIZE(Source.Path), PolicyPath);
    ZeroMemory(&Interface, sizeof(Interface));
    Interface.Fetch = FilePolicyFetch;
    Interface.ChangeEvent = FilePolicyChangeEvent;
    Interface.Ctx = &Source;
    return PolicySyncReconcile(Client, &Interface);
}

// ---------------------------------------------------------------------------
// File watching
// ---------------------------------------------------------------------------

typedef struct _FILE_STAMP
{
    BOOL Exists;
    ULONGLONG Size;
    ULONGLONG LastWrite;
} FILE_STAMP;

static void ReadStamp(const WCHAR *Path, FILE_STAMP *Stamp)
{
    WIN32_FILE_ATTRIBUTE_DATA Data;

    ZeroMemory(Stamp, sizeof(*Stamp));
    if (GetFileAttributesExW(Path, GetFileExInfoStandard, &Data))
    {
        Stamp->Exists = TRUE;
        Stamp->Size = ((ULONGLONG)Data.nFileSizeHigh << 32) | Data.nFileSizeLow;
        Stamp->LastWrite = ((ULONGLONG)Data.ftLastWriteTime.dwHighDateTime << 32) |
                           Data.ftLastWriteTime.dwLowDateTime;
    }
}

static BOOL StampEqual(const FILE_STAMP *A, const FILE_STAMP *B)
{
    return A->Exists == B->Exists && A->Size == B->Size && A->LastWrite == B->LastWrite;
}

// One connection to the driver, one reconcile.
static DWORD SyncOnce(POLICY_SOURCE *Interface)
{
    DRIVER_CLIENT *Client = NULL;
    USB_BFF_VERSION_V1 Version;
    DWORD Error = DriverClientOpen(&Client);

    if (Error != ERROR_SUCCESS) return Error;

    Error = DriverClientGetVersion(Client, &Version);
    if (Error == ERROR_SUCCESS)
    {
        Error = Version.ProtocolVersion < 3 ?
            ERROR_REVISION_MISMATCH : PolicySyncReconcile(Client, Interface);
    }
    DriverClientClose(Client);
    return Error;
}

DWORD PolicySyncStart(HANDLE StopEvent, const SERVICE_CONFIG *Config)
{
    FILE_POLICY_SOURCE Source;
    POLICY_SOURCE Interface;
    FILE_STAMP Last;
    FILE_STAMP Now;
    DWORD Backoff = 1000;
    BOOL NeedSync = TRUE;

    ZeroMemory(&Source, sizeof(Source));
    wcscpy_s(Source.Path, ARRAYSIZE(Source.Path), Config->PolicyPath);
    ZeroMemory(&Interface, sizeof(Interface));
    Interface.Fetch = FilePolicyFetch;
    Interface.ChangeEvent = FilePolicyChangeEvent;
    Interface.Ctx = &Source;

    // The notification is opened before the first read, so that a change made while a
    // reconcile is running is not lost, and it is kept open between runs.
    OpenDirectoryNotification(&Source);
    ReadStamp(Source.Path, &Last);

    for (;;)
    {
        HANDLE Handles[2];
        DWORD Count = 1;
        DWORD Timeout;
        DWORD Wait;

        if (Source.ChangeNotification == NULL)
        {
            OpenDirectoryNotification(&Source);     // the directory may not exist yet
        }

        if (NeedSync)
        {
            DWORD Error = SyncOnce(&Interface);

            if (Error == ERROR_SUCCESS)
            {
                NeedSync = FALSE;
                Backoff = 1000;
            }
            else
            {
                SvcLog(L"Policy synchronization failed (error %lu); retrying in %lu ms.",
                       Error, Backoff);
            }
        }

        if (NeedSync)
        {
            Timeout = Backoff;
            Backoff *= 2;
            if (Backoff > Config->ReconnectMaxMs) Backoff = Config->ReconnectMaxMs;
        }
        else
        {
            // Without a working notification the file is polled.
            Timeout = Source.ChangeNotification != NULL ? INFINITE : 5000;
        }

        Handles[0] = StopEvent;
        if (Source.ChangeNotification != NULL) Handles[Count++] = Source.ChangeNotification;

        Wait = WaitForMultipleObjects(Count, Handles, FALSE, Timeout);
        if (Wait == WAIT_OBJECT_0) break;

        if (Count == 2 && Wait == WAIT_OBJECT_0 + 1)
        {
            // Debounce: let a writer finish before the file is read.
            if (WaitForSingleObject(StopEvent, 500) == WAIT_OBJECT_0) break;
            if (!FindNextChangeNotification(Source.ChangeNotification))
            {
                CloseDirectoryNotification(&Source);
            }
        }

        // The directory also holds the event log, which changes constantly. Only a change of
        // the policy file itself starts a new run.
        ReadStamp(Source.Path, &Now);
        if (!StampEqual(&Now, &Last))
        {
            Last = Now;
            NeedSync = TRUE;
            Backoff = 1000;
        }
    }

    CloseDirectoryNotification(&Source);
    return ERROR_SUCCESS;
}
