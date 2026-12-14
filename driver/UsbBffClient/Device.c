/*++

Module Name:

    Device.c

Abstract:

    - UsbBffCreateDevice: creates the KMDF upper-filter WDFDEVICE for a USB hub stack and wires
      it to BFF (BusRelations preprocessing and BFF parent context).
    - UsbBffDeviceAdd / UsbBffDeviceRemove: BFF_DEVICE_ADD and BFF_DEVICE_REMOVE callbacks,
      the entry points of the client-owned child inventory.

Environment:

    Kernel mode, PASSIVE_LEVEL.

--*/

#include "UsbBffClient.h"
#include "..\..\shared\UsbBffProtocol.h"

// Marks the filter devices that hold a reference to the control device, so that a failed
// creation cannot release a reference that was never taken.
typedef struct _USBBFF_FILTER_CONTEXT
{
    BOOLEAN HoldsControlRef;
} USBBFF_FILTER_CONTEXT, *PUSBBFF_FILTER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USBBFF_FILTER_CONTEXT, UsbBffGetFilterContext)

static EVT_WDF_OBJECT_CONTEXT_CLEANUP UsbBffEvtFilterCleanup;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffCreateDevice)
#pragma alloc_text(PAGE, UsbBffDeviceAdd)
#pragma alloc_text(PAGE, UsbBffDeviceRemove)
#pragma alloc_text(PAGE, UsbBffEvtFilterCleanup)
#endif

_Use_decl_annotations_
static VOID
UsbBffEvtFilterCleanup(
    _In_ WDFOBJECT Object
    )
{
    PUSBBFF_FILTER_CONTEXT ctx = UsbBffGetFilterContext(Object);

    PAGED_CODE();

    USBBFF_LOG(("%s: holdsRef=%d\n", __FUNCTION__, ctx->HoldsControlRef));
    if (ctx->HoldsControlRef)
    {
        ctx->HoldsControlRef = FALSE;
        UsbBffControlDeviceRelease();
    }
}

_Use_decl_annotations_
NTSTATUS
UsbBffCreateDevice(
    PWDFDEVICE_INIT DeviceInit
    )
/*++

Routine Description:

    Called from EvtDriverDeviceAdd for the USB hub (bus) stack this filter is attached to.

    No I/O queue is created: this is a pure filter and the framework forwards requests it does
    not handle. Function-level I/O filtering is out of scope (spec sections 2.3 and 28).

--*/
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDEVICE device;
    UCHAR minorPnP = IRP_MN_QUERY_DEVICE_RELATIONS;
    NTSTATUS status;

    PAGED_CODE();

    // BFF sees BusRelations before KMDF does, so it can create child filter DOs
    // before the child function drivers are loaded.
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit,
                                                         BffPreprocessQueryBusRelations,
                                                         IRP_MJ_PNP,
                                                         &minorPnP,
                                                         1);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: WdfDeviceInitAssignWdmIrpPreprocessCallback failed: %x\n", __FUNCTION__, status));
        return status;
    }

    WdfFdoInitSetFilter(DeviceInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, USBBFF_FILTER_CONTEXT);
    attributes.EvtCleanupCallback = UsbBffEvtFilterCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: WdfDeviceCreate failed: %x\n", __FUNCTION__, status));
        return status;
    }

    // The control device exists only while a filter device does.
    UsbBffControlDeviceAcquire();
    UsbBffGetFilterContext(device)->HoldsControlRef = TRUE;

    // BFF needs a parent context (child list and lock) on the upper-filter device.
    status = BffAllocateContext(device);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: BffAllocateContext failed: %x\n", __FUNCTION__, status));
    }

    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffDeviceAdd(
    WDFDEVICE Device,
    BFFDEVICE BffDevice
    )
/*++

Routine Description:

    BFF_DEVICE_ADD. Called at PASSIVE_LEVEL after BFF has created the child filter DO and
    attached it to the child PDO, and before the child is committed to BFF's own list.

    Policy never causes this routine to fail: blocking is done in
    IRP_MN_QUERY_CAPABILITIES (see Enforcement.c), and the device stays in the
    inventory. Only a context allocation failure is fatal here.

--*/
{
    WDF_OBJECT_ATTRIBUTES attr;
    PUSBBFF_DEVICE_CONTEXT ctx = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Device);

    PAGED_CODE();

    // Do not set ParentObject: WdfObjectAllocateContext forbids it (same rule as the BFF sample).
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, USBBFF_DEVICE_CONTEXT);
    status = WdfObjectAllocateContext(BffDevice, &attr, (PVOID *)&ctx);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: failed to allocate device context: %x\n", __FUNCTION__, status));
        return status;
    }

    // WDF zero-initialises context memory.
    ctx->BffDevice = BffDevice;
    ctx->PhysicalDeviceObject = BffDeviceWdmGetPhysicalDevice(BffDevice);
    InitializeListHead(&ctx->ListEntry);
    InterlockedExchange(&ctx->State, UsbBffStateDiscovered);

    //
    // This filter is installed on root hubs and on hubs (see the Extension INF), so a child is
    // always an ordinary device or a hub. A hub is recognised from its class during Path A.
    // No classification of the PDO is attempted here: the PDO has not been reported to the PnP
    // manager yet, so it has no devnode and the device-property APIs cannot be used.
    //
    ctx->NodeKind = UsbBffNodeDevice;

    InterlockedExchange(&ctx->State, UsbBffStateIdentityPending);

    // Path A: hub-provided identity (internal IOCTL sent down the child stack). A failure here is
    // logged and otherwise ignored.
    status = UsbBffIdentityQueryHubConfigInfo(ctx);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: PDO %p: hub config info incomplete: %x\n",
                    __FUNCTION__, ctx->PhysicalDeviceObject, status));
    }

    // Instance id, serial, container id, location and port, obtained by PnP queries sent down
    // the child stack (valid before the PDO is reported).
    status = UsbBffIdentityQueryConnection(ctx);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: PDO %p: connection properties incomplete: %x\n",
                    __FUNCTION__, ctx->PhysicalDeviceObject, status));
    }

    UsbBffIdentityCacheLookup(ctx);

    //
    // A non-composite device has all the identity it will ever get. A composite device stays in
    // IdentityPending until usbccgp asks for our interface and the start callback delivers the
    // descriptors (see Pnp.c), or until the inventory reports the identity as final by timeout.
    //
    if (!ctx->Classification.IsComposite)
    {
        InterlockedExchange(&ctx->State, UsbBffStateIdentityReady);
    }

    UsbBffInventoryEvaluateContext(ctx, NULL);
    UsbBffInventoryInsert(ctx);
    UsbBffEventPostDevice(USB_BFF_EVENT_DEVICE_ADDED, ctx);
    UsbBffContextNoteDecision(ctx);

    USBBFF_LOG(("%s: filter DO %p PDO %p VID_%04X&PID_%04X category %d composite %d\n",
                __FUNCTION__,
                BffDeviceWdmGetDeviceObject(BffDevice),
                ctx->PhysicalDeviceObject,
                ctx->Identity.VID,
                ctx->Identity.PID,
                (int)ctx->Classification.Category,
                (int)ctx->Classification.IsComposite));

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
UsbBffDeviceRemove(
    WDFDEVICE Device,
    BFFDEVICE BffDevice
    )
/*++

Routine Description:

    BFF_DEVICE_REMOVE. BFF holds its parent lock while calling this routine, so only the
    inventory lock may be taken here and no BFF API that takes the parent lock may be called.
    The context memory is released by BFF right after this routine returns.

--*/
{
    PUSBBFF_DEVICE_CONTEXT ctx;

    UNREFERENCED_PARAMETER(Device);

    PAGED_CODE();

    ctx = UsbBffGetDeviceContext(BffDevice);
    if (ctx == NULL)
    {
        return;
    }

    if (ctx->IfaceRefs != 0)
    {
        USBBFF_LOG(("%s: PDO %p removed with %d unreleased interface references\n",
                    __FUNCTION__, ctx->PhysicalDeviceObject, (int)ctx->IfaceRefs));
    }

    InterlockedExchange(&ctx->State, UsbBffStateRemoved);
    if (InterlockedCompareExchange(&ctx->RemovedEventSent, 1, 0) == 0)
    {
        UsbBffEventPostDevice(USB_BFF_EVENT_DEVICE_REMOVED, ctx);
    }
    UsbBffInventoryRemove(ctx);

    USBBFF_LOG(("%s: PDO %p removed\n", __FUNCTION__, ctx->PhysicalDeviceObject));
}
