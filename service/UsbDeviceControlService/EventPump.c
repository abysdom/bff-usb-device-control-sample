#include "EventPump.h"
#include "DriverClient.h"
#include "EventSink.h"
#include "PolicySync.h"
#include "Ipc.h"
#include "Common.h"

#define EVENTS_PER_READ 32

// Stream state that must survive a reconnect, so that a reconnect to the same driver load
// continues where it stopped, and a different load id is recognised as a driver reload.
typedef struct _PUMP_STATE
{
    GUID LoadId;
    BOOL HaveLoadId;
    ULONGLONG After;
} PUMP_STATE;

typedef struct _POLICY_SYNC_THREAD_CONTEXT
{
    HANDLE StopEvent;
    const SERVICE_CONFIG *Config;
} POLICY_SYNC_THREAD_CONTEXT;

static DWORD WINAPI PolicySyncThreadEntry(LPVOID Context)
{
    POLICY_SYNC_THREAD_CONTEXT *Sync = (POLICY_SYNC_THREAD_CONTEXT *)Context;
    DWORD Result = PolicySyncStart(Sync->StopEvent, Sync->Config);
    free(Sync);
    return Result;
}

static ULONGLONG StartAfter(const USB_BFF_GET_EVENTS_OUTPUT_V3 *Header)
{
    // Start from the oldest event still in the ring.
    return Header->FirstSequence > 1 ? Header->FirstSequence - 1 : 0;
}

// Writes the inventory to the sink as a state snapshot. Failures are not fatal.
static void EmitSnapshot(DRIVER_CLIENT *Client, const EVENT_SINK *Sink, const GUID *LoadId)
{
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 Inventory = NULL;
    ULONG i;

    if (DriverClientEnumDevices(Client, &Inventory) != ERROR_SUCCESS) return;

    Sink->Note(Sink->Ctx, LoadId, L"snapshot", Inventory->TotalCount);
    for (i = 0; i < Inventory->ReturnedCount; i++)
    {
        Sink->Device(Sink->Ctx, LoadId, &Inventory->Entries[i]);
    }
    SvcLog(L"Inventory snapshot: %lu device(s).", Inventory->TotalCount);
    free(Inventory);
}

// Runs one connection. Returns the error that ended it (ERROR_OPERATION_ABORTED = stop).
// *Healthy is set once events have been read successfully, so the caller resets its backoff.
static DWORD RunConnection(
    DRIVER_CLIENT *Client,
    HANDLE StopEvent,
    const EVENT_SINK *Sink,
    PUMP_STATE *State,
    BOOL *Healthy,
    const SERVICE_CONFIG *Config)
{
    USB_BFF_VERSION_V1 Version;
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 Probe = NULL;
    DWORD Error;

    Error = DriverClientGetVersion(Client, &Version);
    if (Error != ERROR_SUCCESS) return Error;
    if (Version.ProtocolVersion < 3)
    {
        SvcLog(L"Driver protocol %lu is older than M3; the event pump cannot run.",
               Version.ProtocolVersion);
        return ERROR_REVISION_MISMATCH;
    }

    Error = DriverClientGetEvents(Client, 0, 0, StopEvent, &Probe);
    if (Error != ERROR_SUCCESS) return Error;

    if (!State->HaveLoadId || !IsEqualGUID(&Probe->LoadId, &State->LoadId))
    {
        if (State->HaveLoadId)
        {
            SvcLog(L"Driver load id changed (%08lX -> %08lX): the driver was reloaded.",
                   State->LoadId.Data1, Probe->LoadId.Data1);
        }
        State->LoadId = Probe->LoadId;
        State->HaveLoadId = TRUE;
        State->After = StartAfter(Probe);
    }
    free(Probe);

    *Healthy = TRUE;
    PolicySyncReconcileFile(Client, Config->PolicyPath);
    EmitSnapshot(Client, Sink, &State->LoadId);

    for (;;)
    {
        PUSB_BFF_GET_EVENTS_OUTPUT_V3 Out = NULL;
        ULONG i;

        Error = DriverClientGetEvents(Client, State->After, EVENTS_PER_READ, StopEvent, &Out);
        if (Error != ERROR_SUCCESS) return Error;

        if (!IsEqualGUID(&Out->LoadId, &State->LoadId))
        {
            // Events in this reply belong to another load: discard them and start over.
            SvcLog(L"Driver load id changed; restarting the event stream.");
            State->LoadId = Out->LoadId;
            State->After = StartAfter(Out);
            free(Out);
            EmitSnapshot(Client, Sink, &State->LoadId);
            continue;
        }

        if (Out->LostCount != 0)
        {
            SvcLog(L"Event loss detected: %I64u event(s).", Out->LostCount);
            Sink->Note(Sink->Ctx, &State->LoadId, L"events_lost", Out->LostCount);
            EmitSnapshot(Client, Sink, &State->LoadId);
        }

        for (i = 0; i < Out->ReturnedCount; i++)
        {
            Sink->Write(Sink->Ctx, &Out->LoadId, &Out->Entries[i]);
            IpcRecordEvent(&Out->LoadId, &Out->Entries[i]);
            State->After = Out->Entries[i].Sequence;
        }

        if (Out->ReturnedCount == 0)
        {
            // A waiting request should not return empty; avoid a tight loop if it does.
            free(Out);
            if (WaitForSingleObject(StopEvent, 50) == WAIT_OBJECT_0) return ERROR_OPERATION_ABORTED;
            continue;
        }
        free(Out);
    }
}

DWORD EventPumpStart(HANDLE StopEvent, const SERVICE_CONFIG *Config)
{
    DWORD Backoff = 1000;
    JSONL_SINK Jsonl;
    EVENT_SINK Sink;
    PUMP_STATE State;
    HANDLE PolicySyncThread;
    POLICY_SYNC_THREAD_CONTEXT *SyncContext;

    ZeroMemory(&State, sizeof(State));
    if (JsonlSinkOpen(&Jsonl, Config->EventLogPath,
                      Config->EventLogMaxBytes, Config->EventLogKeep) != ERROR_SUCCESS)
    {
        // The sink stays usable: writes to a disabled sink are ignored.
        SvcLog(L"Cannot open the event log; event output continues without a file.");
    }
    JsonlSinkGetInterface(&Jsonl, &Sink);
    SyncContext = (POLICY_SYNC_THREAD_CONTEXT *)calloc(1, sizeof(*SyncContext));
    if (SyncContext == NULL)
    {
        PolicySyncThread = NULL;
    }
    else
    {
        SyncContext->StopEvent = StopEvent;
        SyncContext->Config = Config;
        PolicySyncThread = CreateThread(
            NULL, 0, PolicySyncThreadEntry, SyncContext, 0, NULL);
        if (PolicySyncThread == NULL) free(SyncContext);
    }

    for (;;)
    {
        DRIVER_CLIENT *Client = NULL;
        BOOL Healthy = FALSE;
        DWORD Error = DriverClientOpen(&Client);

        if (Error == ERROR_SUCCESS)
        {
            Error = RunConnection(Client, StopEvent, &Sink, &State, &Healthy, Config);
            DriverClientClose(Client);
        }

        if (WaitForSingleObject(StopEvent, 0) == WAIT_OBJECT_0) break;

        if (Healthy)
        {
            Backoff = 1000;     // the driver was reachable: retry quickly after a reload
        }
        SvcLog(L"Driver unavailable (error %lu); retrying in %lu ms.", Error, Backoff);
        if (WaitForSingleObject(StopEvent, Backoff) == WAIT_OBJECT_0) break;
        Backoff *= 2;
        if (Backoff > Config->ReconnectMaxMs) Backoff = Config->ReconnectMaxMs;
    }

    if (PolicySyncThread != NULL)
    {
        if (WaitForSingleObject(PolicySyncThread, 10000) == WAIT_TIMEOUT)
            SvcLog(L"Policy sync thread did not stop within 10 seconds.");
        CloseHandle(PolicySyncThread);
    }
    Sink.Close(Sink.Ctx);
    return ERROR_SUCCESS;
}
