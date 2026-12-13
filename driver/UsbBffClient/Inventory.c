/*++

Module Name:

    Inventory.c

Abstract:

    The client-owned list of BFF child devices (spec section 9: the client maintains its own
    child list from BFF_DEVICE_ADD / BFF_DEVICE_REMOVE).

    Locking:
      - One WDFWAITLOCK protects the list and every mutable identity field of the entries.
        All users run at PASSIVE_LEVEL (BFF_DEVICE_ADD/REMOVE, the composite start callback,
        and IOCTL dispatch), so a wait lock is sufficient.
      - BFF calls BFF_DEVICE_REMOVE while holding its own parent lock. The order is therefore
        always BFF parent lock -> inventory lock.
      - Full lock order: BFF parent lock -> inventory lock -> policy lock -> event lock.
        The event lock (a spin lock in Event.c) is a leaf lock, so events may be posted
        while the inventory lock is held and from DISPATCH_LEVEL completion routines.
      - Event posting reads the Identity and Connection strings without the inventory lock.
        They must not change after UsbBffInventoryInsert(); only numeric fields and the
        classification are updated later (see UsbBffpApplyDescriptorsLocked).

    Lifetime:
      - A context is removed from the list in BFF_DEVICE_REMOVE, which BFF invokes before it
        deletes the BFFDEVICE object that owns the context memory. Entries in the list are
        therefore always valid while the lock is held.
      - Snapshots are value copies; no live pointers leave this module.

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

// How long a started composite device may wait for the descriptor callback before its identity
// is reported as final without interface-level data. Unit: 100 ns.
#define USBBFF_DESCRIPTOR_WAIT_100NS    (10ULL * 10ULL * 1000ULL * 1000ULL)     // 10 seconds
#define USBBFF_IDENTITY_CACHE_SIZE      64

typedef struct _USBBFF_IDENTITY_CACHE_ENTRY
{
    BOOLEAN Valid;
    USHORT VID;
    USHORT PID;
    USHORT BcdDevice;
    ULONGLONG LastUse100ns;
    WCHAR InstanceId[USBBFF_MAX_STRING];
    USBBFF_CLASSIFICATION Classification;
} USBBFF_IDENTITY_CACHE_ENTRY;

typedef struct _USBBFF_INVENTORY
{
    WDFWAITLOCK Lock;
    LIST_ENTRY  Head;
    ULONG       Count;
    ULONG       Generation;     // incremented on every insert, remove and identity update
    USBBFF_IDENTITY_CACHE_ENTRY IdentityCache[USBBFF_IDENTITY_CACHE_SIZE];
} USBBFF_INVENTORY;

static USBBFF_INVENTORY UsbBffInventory;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffInventoryInitialize)
#pragma alloc_text(PAGE, UsbBffInventoryInsert)
#pragma alloc_text(PAGE, UsbBffInventoryRemove)
#pragma alloc_text(PAGE, UsbBffInventoryApplyDescriptorsByPdo)
#pragma alloc_text(PAGE, UsbBffInventoryMarkStarted)
#pragma alloc_text(PAGE, UsbBffInventorySnapshot)
#endif

// A list entry that links to itself is not in the list.
static BOOLEAN
UsbBffpIsLinked(
    _In_ PLIST_ENTRY Entry
    )
{
    return Entry->Flink != Entry;
}

static ULONGLONG
UsbBffpSystemTime100ns(
    VOID
    )
{
    LARGE_INTEGER time;

    KeQuerySystemTime(&time);
    return (ULONGLONG)time.QuadPart;
}

static ULONG
UsbBffpStringLength(
    _In_reads_(Capacity) const WCHAR *String,
    _In_ ULONG Capacity
    )
{
    ULONG length;
    for (length = 0; length < Capacity && String[length] != L'\0'; length++)
    {
    }
    return length;
}

static BOOLEAN
UsbBffpIdentityKeyMatches(
    _In_ const USBBFF_IDENTITY_CACHE_ENTRY *Entry,
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx
    )
{
    UNICODE_STRING cached;
    UNICODE_STRING current;

    if (!Entry->Valid ||
        Entry->VID != Ctx->Identity.VID ||
        Entry->PID != Ctx->Identity.PID ||
        Entry->BcdDevice != Ctx->Identity.BcdDevice)
    {
        return FALSE;
    }

    cached.Buffer = (PWCHAR)Entry->InstanceId;
    cached.Length = (USHORT)(UsbBffpStringLength(Entry->InstanceId, USBBFF_MAX_STRING) * sizeof(WCHAR));
    cached.MaximumLength = cached.Length;
    current.Buffer = (PWCHAR)Ctx->Identity.InstanceId;
    current.Length = (USHORT)(UsbBffpStringLength(Ctx->Identity.InstanceId, USBBFF_MAX_STRING) * sizeof(WCHAR));
    current.MaximumLength = current.Length;
    return cached.Length != 0 && RtlEqualUnicodeString(&cached, &current, TRUE);
}

_Use_decl_annotations_
NTSTATUS
UsbBffInventoryInitialize(
    WDFDRIVER Driver
    )
{
    WDF_OBJECT_ATTRIBUTES attr;

    PAGED_CODE();

    InitializeListHead(&UsbBffInventory.Head);
    UsbBffInventory.Count = 0;
    UsbBffInventory.Generation = 0;
    RtlZeroMemory(UsbBffInventory.IdentityCache, sizeof(UsbBffInventory.IdentityCache));

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Driver;     // freed together with the driver object

    return WdfWaitLockCreate(&attr, &UsbBffInventory.Lock);
}

_Use_decl_annotations_
VOID
UsbBffIdentityCacheLookup(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    ULONG i;
    ULONGLONG now = KeQueryInterruptTime();

    PAGED_CODE();
    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);
    for (i = 0; i < USBBFF_IDENTITY_CACHE_SIZE; i++)
    {
        USBBFF_IDENTITY_CACHE_ENTRY *entry = &UsbBffInventory.IdentityCache[i];
        if (UsbBffpIdentityKeyMatches(entry, Ctx))
        {
            Ctx->Classification = entry->Classification;
            Ctx->IdentityFlags |= USBBFF_ID_SRC_DESCRIPTORS;
            entry->LastUse100ns = now;
            InterlockedExchange(&Ctx->State, UsbBffStateIdentityReady);
            break;
        }
    }
    WdfWaitLockRelease(UsbBffInventory.Lock);
}

_Use_decl_annotations_
VOID
UsbBffInventoryInsert(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    if (!UsbBffpIsLinked(&Ctx->ListEntry))
    {
        InsertTailList(&UsbBffInventory.Head, &Ctx->ListEntry);
        UsbBffInventory.Count++;
        UsbBffInventory.Generation++;
        Ctx->Generation = UsbBffInventory.Generation;
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
}

_Use_decl_annotations_
VOID
UsbBffInventoryRemove(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    if (UsbBffpIsLinked(&Ctx->ListEntry))
    {
        RemoveEntryList(&Ctx->ListEntry);
        InitializeListHead(&Ctx->ListEntry);    // makes a second remove a no-op
        UsbBffInventory.Count--;
        UsbBffInventory.Generation++;
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
}

// Applies the Path B result to one entry. The caller holds the inventory lock.
static VOID
UsbBffpApplyDescriptorsLocked(
    _Inout_ PUSBBFF_DEVICE_CONTEXT       Ctx,
    _In_ const USB_DEVICE_DESCRIPTOR    *DeviceDescriptor,
    _In_ const USBBFF_CLASSIFICATION    *Classification
    )
{
    Ctx->Classification = *Classification;

    Ctx->Identity.BcdDevice = DeviceDescriptor->bcdDevice;
    Ctx->Identity.iManufacturer = DeviceDescriptor->iManufacturer;
    Ctx->Identity.iProduct = DeviceDescriptor->iProduct;
    Ctx->Identity.iSerialNumber = DeviceDescriptor->iSerialNumber;

    // The descriptor is authoritative; fill VID/PID only if the hardware id could not be parsed.
    if (Ctx->Identity.VID == 0 && Ctx->Identity.PID == 0)
    {
        Ctx->Identity.VID = DeviceDescriptor->idVendor;
        Ctx->Identity.PID = DeviceDescriptor->idProduct;
    }

    Ctx->IdentityFlags |= USBBFF_ID_SRC_DESCRIPTORS;

    if (UsbBffpStringLength(Ctx->Identity.InstanceId, USBBFF_MAX_STRING) != 0)
    {
        ULONG i;
        ULONG selected = 0;
        ULONGLONG oldest = (ULONGLONG)-1;

        for (i = 0; i < USBBFF_IDENTITY_CACHE_SIZE; i++)
        {
            USBBFF_IDENTITY_CACHE_ENTRY *entry = &UsbBffInventory.IdentityCache[i];
            if (UsbBffpIdentityKeyMatches(entry, Ctx))
            {
                selected = i;
                oldest = 0;
                break;
            }
            if (!entry->Valid)
            {
                selected = i;
                oldest = 0;
                break;
            }
            if (entry->LastUse100ns < oldest)
            {
                oldest = entry->LastUse100ns;
                selected = i;
            }
        }

        {
            USBBFF_IDENTITY_CACHE_ENTRY *entry = &UsbBffInventory.IdentityCache[selected];
            entry->Valid = TRUE;
            entry->VID = Ctx->Identity.VID;
            entry->PID = Ctx->Identity.PID;
            entry->BcdDevice = Ctx->Identity.BcdDevice;
            entry->LastUse100ns = KeQueryInterruptTime();
            RtlCopyMemory(entry->InstanceId, Ctx->Identity.InstanceId, sizeof(entry->InstanceId));
            entry->Classification = *Classification;
        }
    }

    // IdentityPending -> IdentityReady. A device that already started keeps its Started state.
    (VOID)InterlockedCompareExchange(&Ctx->State, UsbBffStateIdentityReady, UsbBffStateIdentityPending);

    UsbBffInventory.Generation++;
    Ctx->Generation = UsbBffInventory.Generation;
}

_Use_decl_annotations_
BOOLEAN
UsbBffInventoryApplyDescriptorsByPdo(
    PDEVICE_OBJECT                  Pdo,
    const USB_DEVICE_DESCRIPTOR    *DeviceDescriptor,
    const USBBFF_CLASSIFICATION    *Classification
    )
{
    PLIST_ENTRY entry;
    BOOLEAN found = FALSE;

    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    for (entry = UsbBffInventory.Head.Flink; entry != &UsbBffInventory.Head; entry = entry->Flink)
    {
        PUSBBFF_DEVICE_CONTEXT ctx = CONTAINING_RECORD(entry, USBBFF_DEVICE_CONTEXT, ListEntry);

        if (ctx->PhysicalDeviceObject == Pdo)
        {
            UsbBffpApplyDescriptorsLocked(ctx, DeviceDescriptor, Classification);
            found = TRUE;
            break;
        }
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
    return found;
}

_Use_decl_annotations_
VOID
UsbBffInventoryMarkStarted(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    BOOLEAN started = FALSE;

    PAGED_CODE();

    // StartTime100ns is a 64-bit value that the snapshot reader also uses, so both sides go
    // through the inventory lock (a plain 64-bit store can tear on x86).
    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    if (Ctx->State != UsbBffStateRemoved)
    {
        Ctx->StartTime100ns = KeQueryInterruptTime();
        InterlockedExchange(&Ctx->State, UsbBffStateStarted);

        UsbBffInventory.Generation++;
        Ctx->Generation = UsbBffInventory.Generation;
        started = TRUE;
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
    if (started)
    {
        UsbBffEventPostDevice(USB_BFF_EVENT_DEVICE_STARTED, Ctx);
    }
}

// Fills one snapshot entry. The caller holds the inventory lock.
static VOID
UsbBffpFillSnapshot(
    _In_ PUSBBFF_DEVICE_CONTEXT  Ctx,
    _In_ ULONGLONG               Now,
    _Out_ PUSBBFF_DEVICE_SNAPSHOT Out
    )
{
    LONG state = Ctx->State;
    ULONG flags = Ctx->IdentityFlags;
    BOOLEAN complete;

    if ((flags & (USBBFF_ID_SRC_HUB_CONFIG_INFO |
                  USBBFF_ID_SRC_DEVICE_PROPERTIES |
                  USBBFF_ID_SRC_DESCRIPTORS)) == 0)
    {
        // A PDO no identity source could describe (for example a delete-pending
        // PDO still reported by the hub): report it as incomplete.
        complete = FALSE;
    }
    else if (!Ctx->Classification.IsComposite)
    {
        complete = TRUE;
    }
    else if (flags & USBBFF_ID_SRC_DESCRIPTORS)
    {
        complete = TRUE;
    }
    else if (state == UsbBffStateStarted &&
             Now - Ctx->StartTime100ns > USBBFF_DESCRIPTOR_WAIT_100NS)
    {
        // Nobody asked for (or answered) the composite interface in time. Report the identity as
        // final, but make the missing interface-level data explicit.
        flags |= USBBFF_ID_DESCRIPTORS_UNAVAILABLE;
        complete = TRUE;
    }
    else
    {
        complete = FALSE;
    }

    Out->NodeKind = Ctx->NodeKind;
    Out->State = (USBBFF_STATE)state;
    Out->IdentityFlags = flags;
    Out->IdentityComplete = complete;
    Out->Generation = Ctx->Generation;
    Out->Identity = Ctx->Identity;
    Out->Connection = Ctx->Connection;
    Out->Classification = Ctx->Classification;
    Out->Decision = (USBBFF_DECISION)Ctx->Decision;
    Out->Enforcement = (USBBFF_ENFORCEMENT)Ctx->Enforcement;
    Out->RestartRequired = Ctx->RestartRequired ? TRUE : FALSE;
    Out->Reason = Ctx->Reason;
    Out->ReasonCode = Ctx->ReasonCode;
    Out->PolicyId = Ctx->PolicyId;
    Out->PolicyVersion = Ctx->PolicyVersion;
    Out->RuleIndex = Ctx->RuleIndex;
    Out->DecisionTime100ns = Ctx->DecisionTime100ns;
}

_Use_decl_annotations_
VOID
UsbBffInventoryEvaluateContext(
    PUSBBFF_DEVICE_CONTEXT Ctx,
    PUSBBFF_POLICY_RESULT Result
    )
{
    USBBFF_POLICY_RESULT result;
    LONG oldEnforcement;

    PAGED_CODE();
    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);
    UsbBffPolicyEvaluate(Ctx, &result);

    oldEnforcement = Ctx->Enforcement;
    InterlockedExchange(&Ctx->Decision, result.Decision);
    Ctx->Reason = result.Reason;
    Ctx->ReasonCode = result.ReasonCode;
    Ctx->PolicyId = result.PolicyId;
    Ctx->PolicyVersion = result.PolicyVersion;
    Ctx->RuleIndex = result.RuleIndex;
    InterlockedExchange(&Ctx->RevokeMode, (LONG)result.RevokeMode);
    InterlockedExchange(&Ctx->HideBlockedDevices, result.HideBlockedDevices ? 1 : 0);
    InterlockedExchange(&Ctx->CompositeBlockAction, (LONG)result.CompositeBlockAction);
    Ctx->DecisionTime100ns = UsbBffpSystemTime100ns();
    InterlockedExchange(&Ctx->PolicyEnforced, result.Enforced ? TRUE : FALSE);

    if (result.Enforced)
    {
        InterlockedExchange(&Ctx->RestartRequired, FALSE);
    }
    else
    {
        if (oldEnforcement == UsbBffEnforcementHwDisabled ||
            oldEnforcement == UsbBffEnforcementRevoked ||
            oldEnforcement == UsbBffEnforcementCallbackFailed ||
            oldEnforcement == UsbBffEnforcementCycleFailed)
        {
            InterlockedExchange(&Ctx->RestartRequired, TRUE);
        }
        else if (oldEnforcement == UsbBffEnforcementNotEvaluated)
        {
            // Keep this direct: DeviceAdd must publish Added before its first NoteDecision event.
            InterlockedExchange(&Ctx->Enforcement, UsbBffEnforcementNotEnforced);
        }
    }

    UsbBffInventory.Generation++;
    Ctx->Generation = UsbBffInventory.Generation;
    if (Result != NULL)
    {
        *Result = result;
    }
    WdfWaitLockRelease(UsbBffInventory.Lock);
}

_Use_decl_annotations_
BOOLEAN
UsbBffInventoryEvaluateByPdo(
    PDEVICE_OBJECT Pdo,
    PULONG CompositeBlockAction,
    PULONG RevokeMode
    )
{
    PLIST_ENTRY entry;
    BOOLEAN blocked = FALSE;

    PAGED_CODE();
    *CompositeBlockAction = USB_BFF_COMPOSITE_FAIL_CALLBACK;
    *RevokeMode = USB_BFF_REVOKE_DISABLE;
    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    for (entry = UsbBffInventory.Head.Flink; entry != &UsbBffInventory.Head; entry = entry->Flink)
    {
        PUSBBFF_DEVICE_CONTEXT ctx = CONTAINING_RECORD(entry, USBBFF_DEVICE_CONTEXT, ListEntry);
        USBBFF_POLICY_RESULT result;
        LONG oldEnforcement = ctx->Enforcement;

        if (ctx->PhysicalDeviceObject != Pdo)
        {
            continue;
        }

        UsbBffPolicyEvaluate(ctx, &result);
        InterlockedExchange(&ctx->Decision, result.Decision);
        InterlockedExchange(&ctx->PolicyEnforced, result.Enforced ? TRUE : FALSE);
        ctx->Reason = result.Reason;
        ctx->ReasonCode = result.ReasonCode;
        ctx->PolicyId = result.PolicyId;
        ctx->PolicyVersion = result.PolicyVersion;
        ctx->RuleIndex = result.RuleIndex;
        InterlockedExchange(&ctx->RevokeMode, (LONG)result.RevokeMode);
        InterlockedExchange(&ctx->HideBlockedDevices, result.HideBlockedDevices ? 1 : 0);
        InterlockedExchange(&ctx->CompositeBlockAction, (LONG)result.CompositeBlockAction);
        ctx->DecisionTime100ns = UsbBffpSystemTime100ns();
        if (result.Enforced &&
            result.CompositeBlockAction == USB_BFF_COMPOSITE_FAIL_CALLBACK)
        {
            InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementCallbackFailed);
        }
        else if (result.Enforced)
        {
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementRevokeRequested);
        }
        else
        {
            InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementNotEnforced);
        }
        if (result.Enforced)
        {
            InterlockedExchange(&ctx->RestartRequired, FALSE);
        }
        else if (oldEnforcement == UsbBffEnforcementHwDisabled ||
                 oldEnforcement == UsbBffEnforcementRevoked ||
                 oldEnforcement == UsbBffEnforcementCallbackFailed ||
                 oldEnforcement == UsbBffEnforcementCycleFailed)
        {
            InterlockedExchange(&ctx->RestartRequired, TRUE);
        }
        *CompositeBlockAction = result.CompositeBlockAction;
        *RevokeMode = result.RevokeMode;
        blocked = (result.Decision == UsbBffDecisionBlock && result.Enforced);
        UsbBffInventory.Generation++;
        ctx->Generation = UsbBffInventory.Generation;
        UsbBffContextNoteDecision(ctx);
        break;
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
    return blocked;
}

_Use_decl_annotations_
VOID
UsbBffInventoryReevaluateAll(
    VOID
    )
{
    PLIST_ENTRY entry;
    PDEVICE_OBJECT *invalidateTargets = NULL;
    ULONG invalidateCapacity;
    ULONG invalidateCount = 0;
    ULONG i;

    PAGED_CODE();
    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);
    invalidateCapacity = UsbBffInventory.Count;
    if (invalidateCapacity != 0)
    {
        invalidateTargets = (PDEVICE_OBJECT *)UsbBffAllocPagedZero(
            (SIZE_T)invalidateCapacity * sizeof(PDEVICE_OBJECT));
    }

    for (entry = UsbBffInventory.Head.Flink; entry != &UsbBffInventory.Head; entry = entry->Flink)
    {
        PUSBBFF_DEVICE_CONTEXT ctx = CONTAINING_RECORD(entry, USBBFF_DEVICE_CONTEXT, ListEntry);
        USBBFF_POLICY_RESULT result;
        LONG oldEnforcement = ctx->Enforcement;

        UsbBffPolicyEvaluate(ctx, &result);
        InterlockedExchange(&ctx->Decision, result.Decision);
        ctx->Reason = result.Reason;
        ctx->ReasonCode = result.ReasonCode;
        ctx->PolicyId = result.PolicyId;
        ctx->PolicyVersion = result.PolicyVersion;
        ctx->RuleIndex = result.RuleIndex;
        InterlockedExchange(&ctx->RevokeMode, (LONG)result.RevokeMode);
        InterlockedExchange(&ctx->HideBlockedDevices, result.HideBlockedDevices ? 1 : 0);
        InterlockedExchange(&ctx->CompositeBlockAction, (LONG)result.CompositeBlockAction);
        ctx->DecisionTime100ns = UsbBffpSystemTime100ns();
        InterlockedExchange(&ctx->PolicyEnforced, result.Enforced ? TRUE : FALSE);

        if (result.Enforced)
        {
            InterlockedExchange(&ctx->RestartRequired, FALSE);
        }
        else
        {
            if (oldEnforcement == UsbBffEnforcementHwDisabled ||
                oldEnforcement == UsbBffEnforcementRevoked ||
                oldEnforcement == UsbBffEnforcementCallbackFailed ||
                oldEnforcement == UsbBffEnforcementCycleFailed)
            {
                InterlockedExchange(&ctx->RestartRequired, TRUE);
            }
            else if (oldEnforcement == UsbBffEnforcementNotEvaluated)
            {
                InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementNotEnforced);
            }
            else if (oldEnforcement == UsbBffEnforcementRevokeRequested)
            {
                InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementNotEnforced);
                if (invalidateTargets != NULL && invalidateCount < invalidateCapacity)
                {
                    ObReferenceObject(ctx->PhysicalDeviceObject);
                    invalidateTargets[invalidateCount++] = ctx->PhysicalDeviceObject;
                }
                else
                {
                    USBBFF_LOG(("%s: cannot schedule state refresh for PDO %p\n",
                                __FUNCTION__, ctx->PhysicalDeviceObject));
                }
            }
        }
        UsbBffInventory.Generation++;
        ctx->Generation = UsbBffInventory.Generation;
        UsbBffContextNoteDecision(ctx);
    }
    WdfWaitLockRelease(UsbBffInventory.Lock);

    for (i = 0; i < invalidateCount; i++)
    {
        IoInvalidateDeviceState(invalidateTargets[i]);
        ObDereferenceObject(invalidateTargets[i]);
    }
    if (invalidateTargets != NULL)
    {
        ExFreePoolWithTag(invalidateTargets, USBBFF_TAG);
    }

    UsbBffEnforcementReevaluateAll();
}

_Use_decl_annotations_
NTSTATUS
UsbBffInventoryCollectCycleTargets(
    PDEVICE_OBJECT TargetPdo,
    PUSBBFF_CYCLE_TARGET *Targets,
    PULONG TargetCount
    )
{
    PUSBBFF_CYCLE_TARGET targets = NULL;
    ULONG capacity;
    ULONG count = 0;
    PLIST_ENTRY entry;

    PAGED_CODE();
    *Targets = NULL;
    *TargetCount = 0;

    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);
    capacity = UsbBffInventory.Count;
    if (capacity != 0)
    {
        targets = (PUSBBFF_CYCLE_TARGET)UsbBffAllocPagedZero(
            (SIZE_T)capacity * sizeof(USBBFF_CYCLE_TARGET));
        if (targets == NULL)
        {
            WdfWaitLockRelease(UsbBffInventory.Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    for (entry = UsbBffInventory.Head.Flink;
         entry != &UsbBffInventory.Head && count < capacity;
         entry = entry->Flink)
    {
        PUSBBFF_DEVICE_CONTEXT ctx = CONTAINING_RECORD(entry, USBBFF_DEVICE_CONTEXT, ListEntry);
        PDEVICE_OBJECT target;
        PIRP irp;
        NTSTATUS status;
        LONG revokeMode = InterlockedCompareExchange(&ctx->RevokeMode, 0, 0);

        if ((TargetPdo == NULL && ctx->State != UsbBffStateStarted) ||
            (TargetPdo != NULL &&
             (ctx->PhysicalDeviceObject != TargetPdo || ctx->State == UsbBffStateRemoved)) ||
            InterlockedCompareExchange(&ctx->Decision, 0, 0) != UsbBffDecisionBlock ||
            !InterlockedCompareExchange(&ctx->PolicyEnforced, 0, 0) ||
            ctx->Enforcement == UsbBffEnforcementCyclePending ||
            ctx->Enforcement == UsbBffEnforcementHwDisabled ||
            // Already revoked by PnP: nothing left to request, and re-requesting would
            // regress the reported state.
            ctx->Enforcement == UsbBffEnforcementRevoked ||
            (ctx->Enforcement == UsbBffEnforcementRevokeRequested &&
             revokeMode != USB_BFF_REVOKE_CYCLE_PORT))
        {
            continue;
        }

        if (revokeMode != USB_BFF_REVOKE_CYCLE_PORT)
        {
            ObReferenceObject(ctx->PhysicalDeviceObject);
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementRevokeRequested);
            targets[count].BffDevice = NULL;
            targets[count].Irp = NULL;
            targets[count].Pdo = ctx->PhysicalDeviceObject;
            targets[count].CyclePort = FALSE;
            count++;
            continue;
        }

        target = BffDeviceWdmGetAttachedDevice(ctx->BffDevice);
        if (target == NULL)
        {
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementCycleFailed);
            USBBFF_LOG(("%s: no attached target for PDO %p\n",
                        __FUNCTION__, ctx->PhysicalDeviceObject));
            continue;
        }

        irp = IoAllocateIrp(target->StackSize, FALSE);
        if (irp == NULL)
        {
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementCycleFailed);
            USBBFF_LOG(("%s: IoAllocateIrp failed for PDO %p\n",
                        __FUNCTION__, ctx->PhysicalDeviceObject));
            continue;
        }

        status = BffDeviceWdmAcquireRemoveLock(ctx->BffDevice, irp);
        if (!NT_SUCCESS(status))
        {
            IoFreeIrp(irp);
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementCycleFailed);
            USBBFF_LOG(("%s: remove lock acquisition failed for PDO %p: %x\n",
                        __FUNCTION__, ctx->PhysicalDeviceObject, status));
            continue;
        }

        UsbBffContextSetEnforcement(ctx, UsbBffEnforcementCyclePending);
        targets[count].BffDevice = ctx->BffDevice;
        targets[count].Irp = irp;
        targets[count].Pdo = NULL;
        targets[count].CyclePort = TRUE;
        count++;
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);

    if (count == 0 && targets != NULL)
    {
        ExFreePoolWithTag(targets, USBBFF_TAG);
        targets = NULL;
    }

    *Targets = targets;
    *TargetCount = count;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
UsbBffInventorySnapshot(
    PUSBBFF_DEVICE_SNAPSHOT Out,
    ULONG                   Capacity,
    PULONG                  Copied,
    PULONG                  Total,
    PULONG                  Generation
    )
{
    PLIST_ENTRY entry;
    ULONG copied = 0;
    ULONGLONG now;

    PAGED_CODE();

    now = KeQueryInterruptTime();

    WdfWaitLockAcquire(UsbBffInventory.Lock, NULL);

    for (entry = UsbBffInventory.Head.Flink;
         entry != &UsbBffInventory.Head && copied < Capacity && Out != NULL;
         entry = entry->Flink)
    {
        PUSBBFF_DEVICE_CONTEXT ctx = CONTAINING_RECORD(entry, USBBFF_DEVICE_CONTEXT, ListEntry);

        UsbBffpFillSnapshot(ctx, now, &Out[copied]);
        copied++;
    }

    *Total = UsbBffInventory.Count;
    *Generation = UsbBffInventory.Generation;

    WdfWaitLockRelease(UsbBffInventory.Lock);

    *Copied = copied;
    return (copied < *Total) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}
