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
        always BFF parent lock -> inventory lock. Nothing in this file calls into BFF.

    Lifetime:
      - A context is removed from the list in BFF_DEVICE_REMOVE, which BFF invokes before it
        deletes the BFFDEVICE object that owns the context memory. Entries in the list are
        therefore always valid while the lock is held.
      - Snapshots are value copies; no live pointers leave this module.

--*/

#include "UsbBffClient.h"

// How long a started composite device may wait for the descriptor callback before its identity
// is reported as final without interface-level data. Unit: 100 ns.
#define USBBFF_DESCRIPTOR_WAIT_100NS    (10ULL * 10ULL * 1000ULL * 1000ULL)     // 10 seconds

typedef struct _USBBFF_INVENTORY
{
    WDFWAITLOCK Lock;
    LIST_ENTRY  Head;
    ULONG       Count;
    ULONG       Generation;     // incremented on every insert, remove and identity update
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

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Driver;     // freed together with the driver object

    return WdfWaitLockCreate(&attr, &UsbBffInventory.Lock);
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
    }

    WdfWaitLockRelease(UsbBffInventory.Lock);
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

    if (!Ctx->Classification.IsComposite)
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
