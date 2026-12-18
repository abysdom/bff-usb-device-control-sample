#include "Ipc.h"
#include "Common.h"
#include "Config.h"
#include "DriverClient.h"
#include "PolicySync.h"
#include "..\..\shared\PolicyText.h"

#include <sddl.h>
#include <stdlib.h>
#include <stdio.h>

#define IPC_WORKER_COUNT        4
#define IPC_RING_SIZE           256
#define IPC_MAX_EVENT_WAITERS   2       // long polls may not occupy the whole worker pool
#define IPC_IO_TIMEOUT_MS       10000
#define IPC_WAIT_SLICE_MS       500

// Copy of the driver's events for EVENTS_AFTER. Sequences are only comparable within one driver
// load, so the ring is reset when the load id changes.
typedef struct _IPC_RING
{
    SRWLOCK Lock;
    CONDITION_VARIABLE Changed;
    GUID LoadId;
    BOOL HaveLoadId;
    ULONGLONG Total;                    // events recorded since the ring was last reset
    USB_BFF_EVENT_V3 Entries[IPC_RING_SIZE];
} IPC_RING;

static IPC_RING g_Ring;
static HANDLE g_IpcStop;                // private to IPC: stopping IPC must not stop the service
static HANDLE g_Workers[IPC_WORKER_COUNT];
static HANDLE g_FirstPipe = INVALID_HANDLE_VALUE;
static SECURITY_ATTRIBUTES g_PipeSecurity;
static SERVICE_CONFIG g_IpcConfig;
static SRWLOCK g_ApplyLock = SRWLOCK_INIT;  // serializes POLICY_APPLY and POLICY_CLEAR
static volatile LONG g_EventWaiters;
static BOOL g_IpcInitialized;

static DWORD WINAPI IpcWorker(LPVOID Context);

static BOOL Stopping(void)
{
    return WaitForSingleObject(g_IpcStop, 0) == WAIT_OBJECT_0;
}

// ---------------------------------------------------------------------------
// Pipe I/O
// ---------------------------------------------------------------------------

// The pipe handles are overlapped, so every read and write passes its own OVERLAPPED and waits
// for completion, the stop event, or the timeout. A NULL lpOverlapped would be undefined.
static BOOL PipeTransfer(HANDLE Pipe, BOOL Write, void *Buffer, DWORD Size, DWORD *Done,
                         DWORD TimeoutMs)
{
    OVERLAPPED Overlapped;
    HANDLE Waits[2];
    DWORD Wait;
    BOOL Ok;

    *Done = 0;
    ZeroMemory(&Overlapped, sizeof(Overlapped));
    Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Overlapped.hEvent == NULL) return FALSE;

    Ok = Write ? WriteFile(Pipe, Buffer, Size, Done, &Overlapped)
               : ReadFile(Pipe, Buffer, Size, Done, &Overlapped);
    if (!Ok && GetLastError() == ERROR_IO_PENDING)
    {
        Waits[0] = Overlapped.hEvent;
        Waits[1] = g_IpcStop;
        Wait = WaitForMultipleObjects(2, Waits, FALSE, TimeoutMs);
        if (Wait != WAIT_OBJECT_0)
        {
            // The buffer must stay valid until the cancelled request has completed.
            CancelIoEx(Pipe, &Overlapped);
            GetOverlappedResult(Pipe, &Overlapped, Done, TRUE);
            CloseHandle(Overlapped.hEvent);
            return FALSE;
        }
        Ok = GetOverlappedResult(Pipe, &Overlapped, Done, FALSE);
    }

    CloseHandle(Overlapped.hEvent);
    return Ok;
}

static BOOL SendResponse(HANDLE Pipe, ULONG Command, DWORD Error, const void *Payload,
                         ULONG PayloadSize)
{
    USB_BFF_SVC_RESPONSE Response;
    DWORD Bytes;

    ZeroMemory(&Response, sizeof(Response));
    Response.Size = sizeof(Response) + PayloadSize;
    Response.Version = USB_BFF_SERVICE_PROTOCOL;
    Response.Command = Command;
    Response.Win32Error = Error;
    Response.PayloadSize = PayloadSize;
    // Header and payload are separate messages (the pipe is in message mode).
    if (!PipeTransfer(Pipe, TRUE, &Response, sizeof(Response), &Bytes, IPC_IO_TIMEOUT_MS)) return FALSE;
    if (PayloadSize != 0 &&
        !PipeTransfer(Pipe, TRUE, (void *)Payload, PayloadSize, &Bytes, IPC_IO_TIMEOUT_MS)) return FALSE;
    return TRUE;
}

static BOOL SendTextError(HANDLE Pipe, ULONG Command, DWORD Error, const WCHAR *Text)
{
    WCHAR Buffer[512];
    ULONG Bytes;

    wcsncpy_s(Buffer, ARRAYSIZE(Buffer), Text, _TRUNCATE);
    Bytes = ((ULONG)wcslen(Buffer) + 1) * sizeof(WCHAR);
    return SendResponse(Pipe, Command, Error, Buffer, Bytes);
}

// ---------------------------------------------------------------------------
// Event ring
// ---------------------------------------------------------------------------

void IpcRecordEvent(const GUID *LoadId, const USB_BFF_EVENT_V3 *Event)
{
    if (!g_IpcInitialized) return;

    AcquireSRWLockExclusive(&g_Ring.Lock);
    if (!g_Ring.HaveLoadId || !IsEqualGUID(&g_Ring.LoadId, LoadId))
    {
        // A different driver load: its sequences restart, so the old ring is meaningless.
        g_Ring.LoadId = *LoadId;
        g_Ring.HaveLoadId = TRUE;
        g_Ring.Total = 0;
    }
    g_Ring.Entries[g_Ring.Total % IPC_RING_SIZE] = *Event;
    g_Ring.Total++;
    ReleaseSRWLockExclusive(&g_Ring.Lock);
    WakeAllConditionVariable(&g_Ring.Changed);
}

// ---------------------------------------------------------------------------
// Policy
// ---------------------------------------------------------------------------

// UTF-16 LE with BOM, otherwise UTF-8 with or without BOM (the same rule as PolicyTextLoadFile).
// Text must have room for PayloadSize + 2 characters.
static BOOL PayloadTextToWchar(const BYTE *Payload, ULONG Size, WCHAR *Text, size_t TextChars)
{
    ULONG Skip = 0;
    int Chars;

    if (Size >= 2 && Payload[0] == 0xFF && Payload[1] == 0xFE)
    {
        size_t Count = (Size - 2) / sizeof(WCHAR);
        if (Count >= TextChars) return FALSE;
        CopyMemory(Text, Payload + 2, Count * sizeof(WCHAR));
        Text[Count] = L'\0';
        return TRUE;
    }
    if (Size >= 3 && Payload[0] == 0xEF && Payload[1] == 0xBB && Payload[2] == 0xBF) Skip = 3;
    if (Size == Skip)
    {
        Text[0] = L'\0';
        return TRUE;
    }
    Chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (LPCCH)(Payload + Skip),
                                (int)(Size - Skip), Text, (int)TextChars - 1);
    if (Chars <= 0) return FALSE;
    Text[Chars] = L'\0';
    return TRUE;
}

// The directory is created by the event sink with a restricted ACL; it is deliberately not
// created here with default permissions.
static DWORD AtomicWritePolicy(const void *Payload, ULONG PayloadSize)
{
    WCHAR Temp[MAX_PATH];
    HANDLE File;
    DWORD Written;
    DWORD Error;

    swprintf_s(Temp, ARRAYSIZE(Temp), L"%ls.tmp", g_IpcConfig.PolicyPath);
    File = CreateFileW(Temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (File == INVALID_HANDLE_VALUE) return GetLastError();
    if (!WriteFile(File, Payload, PayloadSize, &Written, NULL) || Written != PayloadSize)
    {
        Error = GetLastError();
        CloseHandle(File);
        DeleteFileW(Temp);
        return Error != ERROR_SUCCESS ? Error : ERROR_WRITE_FAULT;
    }
    if (!FlushFileBuffers(File))
    {
        Error = GetLastError();
        CloseHandle(File);
        DeleteFileW(Temp);
        return Error;
    }
    CloseHandle(File);
    if (!MoveFileExW(Temp, g_IpcConfig.PolicyPath,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        Error = GetLastError();
        DeleteFileW(Temp);
        return Error;
    }
    return ERROR_SUCCESS;
}

static void HandlePolicyApply(HANDLE Pipe, const USB_BFF_SVC_REQUEST *Request,
                              const BYTE *Payload)
{
    WCHAR *Text;
    PVOID Blob = NULL;
    DWORD Size = 0;
    POLICY_TEXT_ERROR ParseError;
    DWORD Error;
    WCHAR Message[512];
    DRIVER_CLIENT *Client = NULL;
    USB_BFF_POLICY_SUMMARY_V3 Summary;
    GUID NewId;
    ULONG NewVersion;

    Text = (WCHAR *)malloc(((size_t)Request->PayloadSize + 2) * sizeof(WCHAR));
    if (Text == NULL)
    {
        SendTextError(Pipe, Request->Command, ERROR_OUTOFMEMORY, L"Out of memory.");
        return;
    }
    if (!PayloadTextToWchar(Payload, Request->PayloadSize, Text, (size_t)Request->PayloadSize + 2))
    {
        free(Text);
        SendTextError(Pipe, Request->Command, ERROR_INVALID_DATA,
                      L"Policy payload is not valid UTF-16 or UTF-8.");
        return;
    }
    Error = PolicyTextParse(Text, &Blob, &Size, &ParseError);
    free(Text);
    if (Error != ERROR_SUCCESS)
    {
        if (ParseError.Line != 0)
            swprintf_s(Message, ARRAYSIZE(Message),
                       L"Invalid policy at line %lu: %ls", ParseError.Line, ParseError.Message);
        else
            wcsncpy_s(Message, ARRAYSIZE(Message), ParseError.Message, _TRUNCATE);
        SendTextError(Pipe, Request->Command, Error, Message);
        return;
    }
    NewId = ((PUSB_BFF_POLICY_HEADER_V2)Blob)->PolicyId;
    NewVersion = ((PUSB_BFF_POLICY_HEADER_V2)Blob)->PolicyVersion;
    free(Blob);

    AcquireSRWLockExclusive(&g_ApplyLock);

    if (DriverClientOpen(&Client) == ERROR_SUCCESS &&
        DriverClientGetPolicy(Client, &Summary) == ERROR_SUCCESS &&
        Summary.V2.Present &&
        !(IsEqualGUID(&NewId, &Summary.V2.PolicyId) && NewVersion == Summary.V2.PolicyVersion) &&
        NewVersion <= Summary.V2.PolicyVersion)
    {
        // Rejected before anything is written: the file stays the authority for what is installed.
        swprintf_s(Message, ARRAYSIZE(Message),
                   L"Policy version %lu must be greater than the installed version %lu; "
                   L"the policy was not applied.", NewVersion, Summary.V2.PolicyVersion);
        SendTextError(Pipe, Request->Command, ERROR_REVISION_MISMATCH, Message);
        goto Done;
    }

    Error = AtomicWritePolicy(Payload, Request->PayloadSize);
    if (Error != ERROR_SUCCESS)
    {
        SendTextError(Pipe, Request->Command, Error, L"Cannot atomically store the policy.");
        goto Done;
    }

    if (Client == NULL)
    {
        SendTextError(Pipe, Request->Command, ERROR_SERVICE_NOT_ACTIVE,
                      L"Policy stored, but the driver is not available; it is applied when the driver connects.");
        goto Done;
    }

    Error = PolicySyncReconcileFile(Client, g_IpcConfig.PolicyPath);
    if (Error != ERROR_SUCCESS)
    {
        SendTextError(Pipe, Request->Command, Error, L"Policy stored but could not be pushed to the driver.");
        goto Done;
    }

    // The reconcile reports success also when it declined to push, so check the result.
    if (DriverClientGetPolicy(Client, &Summary) != ERROR_SUCCESS || !Summary.V2.Present ||
        !IsEqualGUID(&NewId, &Summary.V2.PolicyId) || NewVersion != Summary.V2.PolicyVersion)
    {
        SendTextError(Pipe, Request->Command, ERROR_GEN_FAILURE,
                      L"Policy stored, but the driver did not install it.");
        goto Done;
    }
    SendResponse(Pipe, Request->Command, ERROR_SUCCESS, NULL, 0);

Done:
    if (Client != NULL) DriverClientClose(Client);
    ReleaseSRWLockExclusive(&g_ApplyLock);
}

static void HandlePolicyClear(HANDLE Pipe, const USB_BFF_SVC_REQUEST *Request)
{
    DRIVER_CLIENT *Client = NULL;
    DWORD Error;

    AcquireSRWLockExclusive(&g_ApplyLock);
    if (!DeleteFileW(g_IpcConfig.PolicyPath) && GetLastError() != ERROR_FILE_NOT_FOUND)
    {
        SendTextError(Pipe, Request->Command, GetLastError(), L"Cannot delete the policy file.");
        ReleaseSRWLockExclusive(&g_ApplyLock);
        return;
    }
    Error = DriverClientOpen(&Client);
    if (Error == ERROR_SUCCESS)
    {
        Error = DriverClientRemovePolicy(Client);
        DriverClientClose(Client);
    }
    ReleaseSRWLockExclusive(&g_ApplyLock);

    if (Error == ERROR_SUCCESS)
        SendResponse(Pipe, Request->Command, ERROR_SUCCESS, NULL, 0);
    else
        SendTextError(Pipe, Request->Command, Error, L"Cannot remove the policy from the driver.");
}

// ---------------------------------------------------------------------------
// Status, inventory, events
// ---------------------------------------------------------------------------

static void HandleStatus(HANDLE Pipe, const USB_BFF_SVC_REQUEST *Request)
{
    DRIVER_CLIENT *Client = NULL;
    USB_BFF_POLICY_SUMMARY_V3 Summary;
    DWORD Error = DriverClientOpen(&Client);

    if (Error == ERROR_SUCCESS)
    {
        Error = DriverClientGetPolicy(Client, &Summary);
        DriverClientClose(Client);
    }
    if (Error != ERROR_SUCCESS)
        SendTextError(Pipe, Request->Command, Error, L"Cannot query the driver.");
    else
        SendResponse(Pipe, Request->Command, ERROR_SUCCESS, &Summary, sizeof(Summary));
}

static void HandleEnum(HANDLE Pipe, const USB_BFF_SVC_REQUEST *Request)
{
    DRIVER_CLIENT *Client = NULL;
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 Out = NULL;
    DWORD Error = DriverClientOpen(&Client);

    if (Error == ERROR_SUCCESS)
    {
        Error = DriverClientEnumDevices(Client, &Out);
        DriverClientClose(Client);
    }
    if (Error != ERROR_SUCCESS)
    {
        SendTextError(Pipe, Request->Command, Error, L"Cannot enumerate USB devices.");
    }
    else
    {
        DWORD Header = (DWORD)FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V2, Entries);
        DWORD MaxEntries = (USB_BFF_SERVICE_MAX_MESSAGE - (DWORD)sizeof(USB_BFF_SVC_RESPONSE) - Header) /
                           (DWORD)sizeof(USB_BFF_DEVICE_INFO_V2);

        // A reply larger than the protocol limit would be rejected by the client.
        if (Out->ReturnedCount > MaxEntries) Out->ReturnedCount = MaxEntries;
        SendResponse(Pipe, Request->Command, ERROR_SUCCESS, Out,
                     Header + Out->ReturnedCount * (DWORD)sizeof(USB_BFF_DEVICE_INFO_V2));
        free(Out);
    }
}

static void HandleEvents(HANDLE Pipe, const USB_BFF_SVC_REQUEST *Request)
{
    const ULONG Header = (ULONG)FIELD_OFFSET(USB_BFF_GET_EVENTS_OUTPUT_V3, Entries);
    ULONG Timeout = Request->TimeoutMs > 30000 ? 30000 : Request->TimeoutMs;   // 0 = do not wait
    ULONGLONG After = Request->Argument;
    ULONGLONG Deadline = GetTickCount64() + Timeout;
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 Out;
    BOOL Counted = FALSE;
    ULONG Count = 0;

    if (Timeout != 0)
    {
        if (InterlockedIncrement(&g_EventWaiters) > IPC_MAX_EVENT_WAITERS)
        {
            InterlockedDecrement(&g_EventWaiters);
            SendTextError(Pipe, Request->Command, ERROR_BUSY, L"Too many clients are following events.");
            return;
        }
        Counted = TRUE;
    }

    Out = (PUSB_BFF_GET_EVENTS_OUTPUT_V3)calloc(1, Header + USB_BFF_MAX_EVENTS_PER_CALL * sizeof(USB_BFF_EVENT_V3));
    if (Out == NULL)
    {
        if (Counted) InterlockedDecrement(&g_EventWaiters);
        SendTextError(Pipe, Request->Command, ERROR_OUTOFMEMORY, L"Out of memory.");
        return;
    }

    // One lock section covers the check and the sleep, so an event cannot slip in between.
    AcquireSRWLockShared(&g_Ring.Lock);
    for (;;)
    {
        ULONGLONG Start = g_Ring.Total > IPC_RING_SIZE ? g_Ring.Total - IPC_RING_SIZE : 0;
        ULONGLONG Pos;
        ULONGLONG Now;

        Count = 0;
        Out->LoadId = g_Ring.LoadId;
        if (g_Ring.Total != 0)
        {
            Out->FirstSequence = g_Ring.Entries[Start % IPC_RING_SIZE].Sequence;
            Out->NextSequence = g_Ring.Entries[(g_Ring.Total - 1) % IPC_RING_SIZE].Sequence + 1;
        }
        for (Pos = Start; Pos < g_Ring.Total && Count < USB_BFF_MAX_EVENTS_PER_CALL; Pos++)
        {
            const USB_BFF_EVENT_V3 *Event = &g_Ring.Entries[Pos % IPC_RING_SIZE];
            if (Event->Sequence > After) Out->Entries[Count++] = *Event;
        }
        if (Count != 0 || Timeout == 0 || Stopping()) break;

        Now = GetTickCount64();
        if (Now >= Deadline) break;
        SleepConditionVariableSRW(&g_Ring.Changed, &g_Ring.Lock,
                                  (DWORD)min(Deadline - Now, (ULONGLONG)IPC_WAIT_SLICE_MS),
                                  CONDITION_VARIABLE_LOCKMODE_SHARED);
    }
    ReleaseSRWLockShared(&g_Ring.Lock);

    Out->HeaderSize = Header;
    Out->Version = USB_BFF_STRUCTURE_VERSION_V3;
    Out->EntrySize = sizeof(USB_BFF_EVENT_V3);
    Out->ReturnedCount = Count;
    // Same meaning as the driver's LostCount: the gap between After and the first event returned.
    if (Count != 0 && After != MAXULONGLONG && Out->Entries[0].Sequence > After + 1)
        Out->LostCount = Out->Entries[0].Sequence - After - 1;

    SendResponse(Pipe, Request->Command, ERROR_SUCCESS, Out,
                 Header + Count * (ULONG)sizeof(USB_BFF_EVENT_V3));
    free(Out);
    if (Counted) InterlockedDecrement(&g_EventWaiters);
}

// ---------------------------------------------------------------------------
// Connections
// ---------------------------------------------------------------------------

static void ServeConnection(HANDLE Pipe)
{
    for (;;)
    {
        USB_BFF_SVC_REQUEST Request;
        BYTE *Payload = NULL;
        DWORD Bytes = 0;

        if (!PipeTransfer(Pipe, FALSE, &Request, sizeof(Request), &Bytes, IPC_IO_TIMEOUT_MS)) return;
        // PayloadSize is checked first: Size is computed from it and must not wrap.
        if (Bytes != sizeof(Request) ||
            Request.Version != USB_BFF_SERVICE_PROTOCOL ||
            Request.PayloadSize > USB_BFF_SERVICE_MAX_MESSAGE ||
            Request.Size != sizeof(Request) + Request.PayloadSize ||
            Request.Size > USB_BFF_SERVICE_MAX_MESSAGE)
        {
            SendTextError(Pipe, Request.Command, ERROR_INVALID_DATA, L"Invalid service request.");
            return;
        }
        if (Request.PayloadSize != 0)
        {
            Payload = (BYTE *)malloc(Request.PayloadSize);
            if (Payload == NULL)
            {
                SendTextError(Pipe, Request.Command, ERROR_OUTOFMEMORY, L"Out of memory.");
                return;
            }
            if (!PipeTransfer(Pipe, FALSE, Payload, Request.PayloadSize, &Bytes, IPC_IO_TIMEOUT_MS) ||
                Bytes != Request.PayloadSize)
            {
                free(Payload);
                SendTextError(Pipe, Request.Command, ERROR_INVALID_DATA,
                              L"Cannot read the service request payload.");
                return;
            }
        }

        switch (Request.Command)
        {
        case USB_BFF_SVC_GET_STATUS:
            HandleStatus(Pipe, &Request);
            break;
        case USB_BFF_SVC_ENUM_DEVICES:
            HandleEnum(Pipe, &Request);
            break;
        case USB_BFF_SVC_POLICY_APPLY:
            HandlePolicyApply(Pipe, &Request, Payload);
            break;
        case USB_BFF_SVC_POLICY_CLEAR:
            HandlePolicyClear(Pipe, &Request);
            break;
        case USB_BFF_SVC_EVENTS_AFTER:
            HandleEvents(Pipe, &Request);
            break;
        default:
            SendTextError(Pipe, Request.Command, ERROR_NOT_SUPPORTED, L"Unknown service command.");
            break;
        }
        free(Payload);
    }
}

static DWORD WINAPI IpcWorker(LPVOID Context)
{
    UNREFERENCED_PARAMETER(Context);

    while (!Stopping())
    {
        HANDLE Pipe;
        OVERLAPPED Overlapped;
        BOOL Connected = FALSE;

        Pipe = (HANDLE)InterlockedExchangePointer(
            (PVOID volatile *)&g_FirstPipe, INVALID_HANDLE_VALUE);
        if (Pipe == INVALID_HANDLE_VALUE)
        {
            Pipe = CreateNamedPipeW(
                USB_BFF_SERVICE_PIPE_NAME,
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                USB_BFF_SERVICE_MAX_MESSAGE,
                USB_BFF_SERVICE_MAX_MESSAGE,
                0,
                &g_PipeSecurity);
        }
        if (Pipe == INVALID_HANDLE_VALUE)
        {
            if (WaitForSingleObject(g_IpcStop, 100) == WAIT_OBJECT_0) break;
            continue;
        }

        ZeroMemory(&Overlapped, sizeof(Overlapped));
        Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (Overlapped.hEvent == NULL)
        {
            CloseHandle(Pipe);
            break;
        }

        if (ConnectNamedPipe(Pipe, &Overlapped))
        {
            Connected = TRUE;
        }
        else
        {
            DWORD ConnectError = GetLastError();

            if (ConnectError == ERROR_PIPE_CONNECTED)
            {
                // A client connected before ConnectNamedPipe; the event is not signaled then.
                Connected = TRUE;
            }
            else if (ConnectError == ERROR_IO_PENDING)
            {
                HANDLE Waits[2] = { Overlapped.hEvent, g_IpcStop };
                DWORD Wait = WaitForMultipleObjects(2, Waits, FALSE, INFINITE);
                DWORD Bytes;

                if (Wait == WAIT_OBJECT_0)
                {
                    Connected = GetOverlappedResult(Pipe, &Overlapped, &Bytes, FALSE);
                }
                else
                {
                    CancelIoEx(Pipe, &Overlapped);
                    GetOverlappedResult(Pipe, &Overlapped, &Bytes, TRUE);
                }
            }
        }

        if (Connected) ServeConnection(Pipe);

        DisconnectNamedPipe(Pipe);
        CloseHandle(Pipe);
        CloseHandle(Overlapped.hEvent);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Start and stop
// ---------------------------------------------------------------------------

DWORD IpcStart(HANDLE StopEvent)
{
    ULONG i;
    DWORD Error;

    // IPC has its own stop event so that a failed start cannot stop the whole service.
    UNREFERENCED_PARAMETER(StopEvent);

    ZeroMemory(&g_Ring, sizeof(g_Ring));
    InitializeSRWLock(&g_Ring.Lock);
    InitializeConditionVariable(&g_Ring.Changed);
    ConfigLoad(&g_IpcConfig);

    g_IpcStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_IpcStop == NULL) return GetLastError();

    ZeroMemory(&g_PipeSecurity, sizeof(g_PipeSecurity));
    g_PipeSecurity.nLength = sizeof(g_PipeSecurity);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1,
            &g_PipeSecurity.lpSecurityDescriptor, NULL))
    {
        Error = GetLastError();
        CloseHandle(g_IpcStop);
        g_IpcStop = NULL;
        return Error;
    }

    // Reserve the name with the first instance; a worker will accept connections on it.
    g_FirstPipe = CreateNamedPipeW(
        USB_BFF_SERVICE_PIPE_NAME,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        USB_BFF_SERVICE_MAX_MESSAGE,
        USB_BFF_SERVICE_MAX_MESSAGE,
        0,
        &g_PipeSecurity);
    if (g_FirstPipe == INVALID_HANDLE_VALUE)
    {
        Error = GetLastError();
        SvcLog(L"Cannot create the service pipe (error %lu); is the name already in use?", Error);
        LocalFree(g_PipeSecurity.lpSecurityDescriptor);
        g_PipeSecurity.lpSecurityDescriptor = NULL;
        CloseHandle(g_IpcStop);
        g_IpcStop = NULL;
        return Error;
    }

    g_IpcInitialized = TRUE;
    for (i = 0; i < IPC_WORKER_COUNT; i++)
    {
        g_Workers[i] = CreateThread(NULL, 0, IpcWorker, NULL, 0, NULL);
        if (g_Workers[i] == NULL)
        {
            Error = GetLastError();
            IpcStop();
            return Error;
        }
    }
    return ERROR_SUCCESS;
}

void IpcStop(void)
{
    HANDLE Running[IPC_WORKER_COUNT];
    DWORD Count = 0;
    DWORD i;
    BOOL AllStopped = TRUE;

    if (g_IpcStop == NULL) return;

    g_IpcInitialized = FALSE;
    SetEvent(g_IpcStop);
    WakeAllConditionVariable(&g_Ring.Changed);

    for (i = 0; i < IPC_WORKER_COUNT; i++)
    {
        if (g_Workers[i] != NULL) Running[Count++] = g_Workers[i];
    }
    if (Count != 0 &&
        WaitForMultipleObjects(Count, Running, TRUE, 5000) == WAIT_TIMEOUT)
    {
        SvcLog(L"IPC workers did not stop within 5 seconds.");
        AllStopped = FALSE;
    }
    for (i = 0; i < IPC_WORKER_COUNT; i++)
    {
        if (g_Workers[i] != NULL)
        {
            CloseHandle(g_Workers[i]);
            g_Workers[i] = NULL;
        }
    }

    if (g_FirstPipe != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_FirstPipe);
        g_FirstPipe = INVALID_HANDLE_VALUE;
    }
    if (AllStopped)
    {
        // A worker that did not stop may still use these.
        if (g_PipeSecurity.lpSecurityDescriptor != NULL)
        {
            LocalFree(g_PipeSecurity.lpSecurityDescriptor);
            g_PipeSecurity.lpSecurityDescriptor = NULL;
        }
        CloseHandle(g_IpcStop);
        g_IpcStop = NULL;
    }
}
