/*++

Module Name:

    Event.c

Abstract:

    Nonpaged event ring and asynchronous GET_EVENTS request handling.

    Locking: the event lock is a leaf spin lock. Nothing is called while it is held, so events
    may be posted while the inventory lock is held and from DISPATCH_LEVEL completion routines.

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

#define USBBFF_EVENT_WAIT_LIMIT 8

typedef struct _USBBFF_EVENT_STORE
{
    WDFSPINLOCK Lock;
    GUID LoadId;
    ULONGLONG NextSequence;
    ULONG Head;
    ULONG Count;
    USB_BFF_EVENT_V3 Ring[USB_BFF_EVENT_RING_SIZE];
    WDFQUEUE WaitQueue;
    WDFWORKITEM DrainItem;
    volatile LONG DrainQueued;
} USBBFF_EVENT_STORE;

static USBBFF_EVENT_STORE UsbBffEvents;

EVT_WDF_WORKITEM UsbBffEvtDrainEvents;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffEventInitialize)
#pragma alloc_text(PAGE, UsbBffEventSetWaitQueue)
#pragma alloc_text(PAGE, UsbBffEventGet)
#pragma alloc_text(PAGE, UsbBffEvtDrainEvents)
#pragma alloc_text(PAGE, UsbBffEventShutdown)
#endif

static VOID
UsbBffpQueueDrain(
    VOID
    )
{
    if (UsbBffEvents.Lock == NULL)
    {
        return;
    }

    WdfSpinLockAcquire(UsbBffEvents.Lock);
    if (UsbBffEvents.DrainItem != NULL &&
        InterlockedCompareExchange(&UsbBffEvents.DrainQueued, 1, 0) == 0)
    {
        WdfWorkItemEnqueue(UsbBffEvents.DrainItem);
    }
    WdfSpinLockRelease(UsbBffEvents.Lock);
}

static VOID
UsbBffpFillDeviceEvent(
    _Out_ PUSB_BFF_EVENT_V3 Event,
    _In_ ULONG Type,
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx
    )
{
    LARGE_INTEGER systemTime;

    RtlZeroMemory(Event, sizeof(*Event));
    Event->Size = sizeof(*Event);
    Event->Type = Type;
    Event->Decision = (ULONG)InterlockedCompareExchange((volatile LONG *)&Ctx->Decision, 0, 0);
    Event->Enforcement = (ULONG)InterlockedCompareExchange((volatile LONG *)&Ctx->Enforcement, 0, 0);
    Event->Reason = Ctx->Reason;
    Event->ReasonCode = Ctx->ReasonCode;
    Event->RestartRequired = (ULONG)InterlockedCompareExchange(
        (volatile LONG *)&Ctx->RestartRequired, 0, 0);
    Event->PolicyId = Ctx->PolicyId;
    Event->PolicyVersion = Ctx->PolicyVersion;
    Event->RuleIndex = Ctx->RuleIndex;
    Event->VID = Ctx->Identity.VID;
    Event->PID = Ctx->Identity.PID;
    Event->BcdDevice = Ctx->Identity.BcdDevice;
    Event->NodeKind = (ULONG)Ctx->NodeKind;
    Event->Category = (ULONG)Ctx->Classification.Category;
    Event->IsComposite = Ctx->Classification.IsComposite ? 1 : 0;
    Event->InterfaceCategoryMask = Ctx->Classification.InterfaceCategoryMask;
    Event->HasSerial = Ctx->Identity.HasSerial ? 1 : 0;
    Event->PortNumber = Ctx->Connection.PortNumber;
    Event->ContainerId = Ctx->Identity.ContainerId;
    RtlCopyMemory(Event->InstanceId, Ctx->Identity.InstanceId, sizeof(Event->InstanceId));
    Event->InstanceId[RTL_NUMBER_OF(Event->InstanceId) - 1] = L'\0';

    KeQuerySystemTime(&systemTime);
    Event->Time100ns = (ULONGLONG)systemTime.QuadPart;
}

static VOID
UsbBffpPost(
    _In_ PUSB_BFF_EVENT_V3 Event
    )
{
    ULONG index;

    if (UsbBffEvents.Lock == NULL)
    {
        return;
    }

    WdfSpinLockAcquire(UsbBffEvents.Lock);
    Event->Sequence = UsbBffEvents.NextSequence++;
    index = (UsbBffEvents.Head + UsbBffEvents.Count) % USB_BFF_EVENT_RING_SIZE;
    if (UsbBffEvents.Count == USB_BFF_EVENT_RING_SIZE)
    {
        // Full: the oldest entry is overwritten by the new one.
        UsbBffEvents.Head = (UsbBffEvents.Head + 1) % USB_BFF_EVENT_RING_SIZE;
        index = (UsbBffEvents.Head + UsbBffEvents.Count - 1) % USB_BFF_EVENT_RING_SIZE;
    }
    else
    {
        UsbBffEvents.Count++;
    }
    USBBFF_LOG(("%s: Event posted@%lu: seq=%llu type=%lu vid=%04X pid=%04X category=%lu enforcement=%lu decision=%lu restartRequired=%lu\n", __FUNCTION__, index,
        Event->Sequence, Event->Type, Event->VID, Event->PID, Event->Category,
        Event->Enforcement, Event->Decision, Event->RestartRequired));
    UsbBffEvents.Ring[index] = *Event;
    WdfSpinLockRelease(UsbBffEvents.Lock);

    UsbBffpQueueDrain();
}

_Use_decl_annotations_
VOID
UsbBffEventPostDevice(
    ULONG Type,
    const USBBFF_DEVICE_CONTEXT *Ctx
    )
{
    USB_BFF_EVENT_V3 event;

    if (Ctx == NULL)
    {
        return;
    }

    UsbBffpFillDeviceEvent(&event, Type, Ctx);
    UsbBffpPost(&event);
}

_Use_decl_annotations_
VOID
UsbBffEventPostPolicy(
    ULONG Type,
    NTSTATUS Status
    )
{
    USB_BFF_EVENT_V3 event;
    LARGE_INTEGER systemTime;

    RtlZeroMemory(&event, sizeof(event));
    event.Size = sizeof(event);
    event.Type = Type;
    event.Status = Status;
    event.RuleIndex = MAXULONG;
    KeQuerySystemTime(&systemTime);
    event.Time100ns = (ULONGLONG)systemTime.QuadPart;
    UsbBffpPost(&event);
}

_Use_decl_annotations_
NTSTATUS
UsbBffEventInitialize(
    WDFDRIVER Driver
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    PAGED_CODE();

    RtlZeroMemory(&UsbBffEvents, sizeof(UsbBffEvents));
    UsbBffEvents.NextSequence = 1;

    status = ExUuidCreate(&UsbBffEvents.LoadId);
    if (!NT_SUCCESS(status))
    {
        // ExUuidCreate can fail early in boot. The load id only has to differ between loads,
        // so build one from the system time and the performance counter instead.
        LARGE_INTEGER time;
        LARGE_INTEGER counter;

        KeQuerySystemTime(&time);
        counter = KeQueryPerformanceCounter(NULL);
        RtlCopyMemory(&UsbBffEvents.LoadId, &time.QuadPart, sizeof(time.QuadPart));
        RtlCopyMemory((PUCHAR)&UsbBffEvents.LoadId + sizeof(time.QuadPart),
                      &counter.QuadPart,
                      sizeof(counter.QuadPart));
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Driver;
    return WdfSpinLockCreate(&attributes, &UsbBffEvents.Lock);
}

_Use_decl_annotations_
NTSTATUS
UsbBffEventSetWaitQueue(
    WDFQUEUE WaitQueue
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_WORKITEM_CONFIG config;
    WDFWORKITEM item;
    NTSTATUS status;

    PAGED_CODE();

    // A KMDF work item must have a device (or a descendant of a device) as its parent, so it
    // cannot be created in DriverEntry with the driver object as parent. It is created here,
    // under the control device that owns the wait queue.
    WDF_WORKITEM_CONFIG_INIT(&config, UsbBffEvtDrainEvents);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = WdfIoQueueGetDevice(WaitQueue);

    status = WdfWorkItemCreate(&config, &attributes, &item);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    WdfSpinLockAcquire(UsbBffEvents.Lock);
    UsbBffEvents.WaitQueue = WaitQueue;
    InterlockedExchange(&UsbBffEvents.DrainQueued, 0);
    UsbBffEvents.DrainItem = item;
    WdfSpinLockRelease(UsbBffEvents.Lock);
    UsbBffpQueueDrain();
    return STATUS_SUCCESS;
}

static NTSTATUS
UsbBffpCopyEventsToRequest(
    _In_ WDFREQUEST Request,
    _Out_ PULONG_PTR Information
    )
{
    USB_BFF_GET_EVENTS_INPUT_V3 input;
    PUSB_BFF_GET_EVENTS_INPUT_V3 inputBuffer;
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 output;
    size_t inputLength;
    size_t outputLength;
    size_t headerSize = FIELD_OFFSET(USB_BFF_GET_EVENTS_OUTPUT_V3, Entries);
    ULONG capacity;
    ULONG requested;
    ULONG count = 0;
    ULONG i;
    ULONGLONG after;
    ULONGLONG lost = 0;
    ULONGLONG firstSequence;
    ULONGLONG nextSequence;
    GUID loadId;
    ULONG flags;
    NTSTATUS status;

    *Information = 0;
    status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(input), (PVOID *)&inputBuffer, &inputLength);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    if (inputLength != sizeof(input))
    {
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    RtlCopyMemory(&input, inputBuffer, sizeof(input));
    if (input.Size != sizeof(input) ||
        input.Version != USB_BFF_STRUCTURE_VERSION_V3 ||
        (input.Flags & ~USB_BFF_GET_EVENTS_WAIT) != 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request, headerSize, (PVOID *)&output, &outputLength);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    flags = input.Flags;
    after = input.AfterSequence;
    requested = input.MaxEvents;
    capacity = (ULONG)((outputLength - headerSize) / sizeof(USB_BFF_EVENT_V3));
    if (capacity > USB_BFF_MAX_EVENTS_PER_CALL)
    {
        capacity = USB_BFF_MAX_EVENTS_PER_CALL;
    }
    if (capacity > requested)
    {
        capacity = requested;
    }
    if (requested != 0 && capacity == 0)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    //
    // METHOD_BUFFERED: the output header overlaps the input structure. Until it is certain
    // that a reply is returned, nothing in the first headerSize bytes may be written, because a
    // request that has to wait is parked and its input is read again later. Entries lie behind
    // the header, so they are copied first.
    //
    WdfSpinLockAcquire(UsbBffEvents.Lock);
    loadId = UsbBffEvents.LoadId;
    firstSequence = UsbBffEvents.Count == 0 ? 0 :
        UsbBffEvents.Ring[UsbBffEvents.Head].Sequence;
    nextSequence = UsbBffEvents.NextSequence;

    for (i = 0; i < UsbBffEvents.Count && count < capacity; i++)
    {
        ULONG index = (UsbBffEvents.Head + i) % USB_BFF_EVENT_RING_SIZE;
        const USB_BFF_EVENT_V3 *event = &UsbBffEvents.Ring[index];
        if (event->Sequence > after)
        {
            output->Entries[count++] = *event;
        }
    }
    WdfSpinLockRelease(UsbBffEvents.Lock);

    if (count == 0 && requested != 0 && (flags & USB_BFF_GET_EVENTS_WAIT) != 0)
    {
        return STATUS_NO_MORE_ENTRIES;      // input left untouched
    }

    if (count != 0 && after != MAXULONGLONG && output->Entries[0].Sequence > after + 1)
    {
        lost = output->Entries[0].Sequence - after - 1;
    }

    RtlZeroMemory(output, headerSize);
    output->HeaderSize = (ULONG)headerSize;
    output->Version = USB_BFF_STRUCTURE_VERSION_V3;
    output->EntrySize = sizeof(USB_BFF_EVENT_V3);
    output->ReturnedCount = count;
    output->LoadId = loadId;
    output->FirstSequence = firstSequence;
    output->NextSequence = nextSequence;
    output->LostCount = lost;

    *Information = headerSize + (size_t)count * sizeof(USB_BFF_EVENT_V3);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
UsbBffEventGet(
    WDFREQUEST Request,
    PULONG_PTR Information
    )
{
    USB_BFF_GET_EVENTS_INPUT_V3 input;
    PUSB_BFF_GET_EVENTS_INPUT_V3 inputBuffer;
    size_t inputLength;
    ULONG queued = 0;
    NTSTATUS status;

    PAGED_CODE();

    status = WdfRequestRetrieveInputBuffer(
        Request, sizeof(input), (PVOID *)&inputBuffer, &inputLength);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    if (inputLength != sizeof(input))
    {
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    RtlCopyMemory(&input, inputBuffer, sizeof(input));
    if (input.Size != sizeof(input) ||
        input.Version != USB_BFF_STRUCTURE_VERSION_V3 ||
        (input.Flags & ~USB_BFF_GET_EVENTS_WAIT) != 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    status = UsbBffpCopyEventsToRequest(Request, Information);
    if (status != STATUS_NO_MORE_ENTRIES || !(input.Flags & USB_BFF_GET_EVENTS_WAIT))
    {
        return status;
    }

    if (UsbBffEvents.WaitQueue == NULL)
    {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfIoQueueGetState(UsbBffEvents.WaitQueue, &queued, NULL);
    if (queued >= USBBFF_EVENT_WAIT_LIMIT)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfRequestForwardToIoQueue(Request, UsbBffEvents.WaitQueue);
    if (NT_SUCCESS(status))
    {
        // An event may have been posted between the check above and the forward.
        UsbBffpQueueDrain();
        return STATUS_PENDING;
    }
    return status;
}

_Use_decl_annotations_
VOID
UsbBffEvtDrainEvents(
    WDFWORKITEM WorkItem
    )
{
    ULONG queued = 0;
    ULONG requeued = 0;
    ULONG i;
    ULONGLONG observedNext;
    BOOLEAN sequenceChanged;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(WorkItem);

    WdfSpinLockAcquire(UsbBffEvents.Lock);
    observedNext = UsbBffEvents.NextSequence;
    WdfSpinLockRelease(UsbBffEvents.Lock);

    if (UsbBffEvents.WaitQueue != NULL)
    {
        WdfIoQueueGetState(UsbBffEvents.WaitQueue, &queued, NULL);
        for (i = 0; i < queued; i++)
        {
            WDFREQUEST request;
            ULONG_PTR information = 0;
            NTSTATUS status = WdfIoQueueRetrieveNextRequest(UsbBffEvents.WaitQueue, &request);
            if (!NT_SUCCESS(status))
            {
                break;
            }

            status = UsbBffpCopyEventsToRequest(request, &information);
            if (status == STATUS_NO_MORE_ENTRIES)
            {
                status = WdfRequestRequeue(request);
                if (!NT_SUCCESS(status))
                {
                    WdfRequestComplete(request, status);
                }
                else
                {
                    requeued++;
                }
            }
            else
            {
                WdfRequestCompleteWithInformation(request, status, information);
            }
        }
        USBBFF_LOG(("%s: queued=%lu requeued=%lu\n", __FUNCTION__, queued, requeued));
    }

    // Events posted while this item was running could not queue it again; look for them now.
    InterlockedExchange(&UsbBffEvents.DrainQueued, 0);
    KeMemoryBarrier();
    WdfSpinLockAcquire(UsbBffEvents.Lock);
    sequenceChanged = (UsbBffEvents.NextSequence != observedNext);
    WdfSpinLockRelease(UsbBffEvents.Lock);
    if (UsbBffEvents.WaitQueue != NULL)
    {
        ULONG pending = 0;
        WdfIoQueueGetState(UsbBffEvents.WaitQueue, &pending, NULL);
        if (pending > requeued || (sequenceChanged && pending != 0))
        {
            UsbBffpQueueDrain();
        }
        USBBFF_LOG(("%s: pending=%lu requeued=%lu sequenceChanged=%d\n", __FUNCTION__, pending, requeued, sequenceChanged));
    }
}

VOID
UsbBffContextNoteDecision(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    LONG decision;
    LONG enforcement;
    LONG restartRequired;
    BOOLEAN enforced;
    LONG key;
    ULONG type;

    if (Ctx == NULL)
    {
        return;
    }

    decision = InterlockedCompareExchange(&Ctx->Decision, 0, 0);
    enforcement = InterlockedCompareExchange(&Ctx->Enforcement, 0, 0);
    restartRequired = InterlockedCompareExchange(&Ctx->RestartRequired, 0, 0);
    enforced = InterlockedCompareExchange(&Ctx->PolicyEnforced, 0, 0) != 0;

    // An enforced Block whose enforcement has not started yet is pending. The Blocked or
    // Revoked event follows when the enforcement state changes; reporting it now would show a
    // Block decision as "allowed".
    if (decision == UsbBffDecisionBlock && enforced &&
        (enforcement == UsbBffEnforcementNotEvaluated ||
         enforcement == UsbBffEnforcementNotEnforced))
    {
        return;
    }

    key = (decision << 16) | (enforcement << 8) | (restartRequired != 0);
    if (InterlockedExchange(&Ctx->LastEventKey, key) == key)
    {
        return;
    }

    if (restartRequired != 0)
    {
        // The policy now permits the device, but PnP still treats it as blocked until it is
        // plugged in again. Report the decision, not the stale enforcement state.
        type = (decision == UsbBffDecisionAllow) ?
            USB_BFF_EVENT_DEVICE_ALLOWED : USB_BFF_EVENT_DEVICE_AUDIT;
    }
    else if (enforcement == UsbBffEnforcementHwDisabled ||
             enforcement == UsbBffEnforcementCallbackFailed)
    {
        type = USB_BFF_EVENT_DEVICE_BLOCKED;
    }
    else if (enforcement == UsbBffEnforcementRevokeRequested ||
             enforcement == UsbBffEnforcementCyclePending ||
             enforcement == UsbBffEnforcementRevoked ||
             enforcement == UsbBffEnforcementCycleFailed)
    {
        type = USB_BFF_EVENT_POLICY_REVOKED;
    }
    else if (decision == UsbBffDecisionAudit || decision == UsbBffDecisionBlock)
    {
        // A Block that is not enforced (audit-only mode, kill switch).
        type = USB_BFF_EVENT_DEVICE_AUDIT;
    }
    else
    {
        type = USB_BFF_EVENT_DEVICE_ALLOWED;
    }

    UsbBffEventPostDevice(type, Ctx);
}

LONG
UsbBffContextSetEnforcement(
    PUSBBFF_DEVICE_CONTEXT Ctx,
    LONG New
    )
{
    LONG previous = InterlockedExchange(&Ctx->Enforcement, New);
    UsbBffContextNoteDecision(Ctx);
    return previous;
}

LONG
UsbBffContextCasEnforcement(
    PUSBBFF_DEVICE_CONTEXT Ctx,
    LONG New,
    LONG Expected
    )
{
    LONG previous = InterlockedCompareExchange(&Ctx->Enforcement, New, Expected);
    if (previous == Expected)
    {
        UsbBffContextNoteDecision(Ctx);
    }
    return previous;
}

_Use_decl_annotations_
VOID
UsbBffEventShutdown(
    VOID
    )
{
    WDFWORKITEM item;
    WDFQUEUE queue;

    PAGED_CODE();

    if (UsbBffEvents.Lock == NULL)
    {
        return;
    }

    // After this, posting an event only writes to the ring, and a new waiting GET_EVENTS is
    // refused (UsbBffEventGet returns STATUS_DEVICE_NOT_READY).
    WdfSpinLockAcquire(UsbBffEvents.Lock);
    item = UsbBffEvents.DrainItem;
    UsbBffEvents.DrainItem = NULL;
    queue = UsbBffEvents.WaitQueue;
    UsbBffEvents.WaitQueue = NULL;
    WdfSpinLockRelease(UsbBffEvents.Lock);

    if (item != NULL)
    {
        WdfWorkItemFlush(item);
    }

    if (queue != NULL)
    {
        // Completes every pended GET_EVENTS with STATUS_CANCELLED, so that a blocked client
        // closes its handle instead of keeping the control device (and the driver) alive.
        WdfIoQueuePurgeSynchronously(queue);
    }
}
