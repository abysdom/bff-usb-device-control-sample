/*++

Module Name:

    Pnp.c

Abstract:

    BFF_DISPATCH_PNP handlers for the child filter device objects.

      - IRP_MN_START_DEVICE:      forwarded synchronously, then the device is marked Started.
                                  Fallback (D7): an enforced Block that still reaches START_DEVICE
                                  is failed with STATUS_ACCESS_DENIED before it is forwarded.
      - IRP_MN_SURPRISE_REMOVAL:  device is marked Removed, then the IRP is forwarded.
      - IRP_MN_QUERY_INTERFACE:   answers USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID (Path B),
                                  everything else is forwarded.
      - IRP_MN_QUERY_ID:          for hub children only, appends BFF\GENERIC_USB_HUB to the
                                  compatible ids so that the Extension INF loads this driver on
                                  the hub's own stack (see UsbBffPnpQueryId).

Path B (composite devices):

    The child filter DO sits directly above the child PDO and below the function driver. For a
    composite device that function driver is usbccgp. During its start it asks the stack for
    USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID; this module answers with an interface whose
    StartDeviceCallback receives the device and configuration descriptors. The callback copies
    the interface-level class information into the inventory.

    The callback supplies no function descriptors (*FunctionDescriptorBuffer = NULL, length 0).
    It normally returns STATUS_SUCCESS; M2 may return STATUS_NOT_SUPPORTED for an enforced Block
    when CompositeBlockAction is FailCallback.

    MEASURED (this is not documented behaviour): returning STATUS_NOT_SUPPORTED does NOT make
    usbccgp fall back to its default grouping; the PnP manager removes the whole composite
    device (Device Manager code 10). Returning STATUS_SUCCESS with an empty result lets the
    device start normally. The documentation only describes the success path as supplying
    USBC_FUNCTION_DESCRIPTOR entries, so this relies on usbccgp tolerating an empty result.
    The interface grouping that results has to be compared with and without this driver (see
    M1-Design.md section 10).

    Kill switch: registry value EnableCompositeCallback = 0 (see Driver.c) stops this module
    from offering the interface at all.

    Lifetime: the USBC callback has no context parameter, only the PDO, so the inventory entry is
    located by PDO. The interface reference count is diagnostic only. It deliberately does NOT hold
    the BFF remove lock: if the requester ever failed to dereference, IRP_MN_REMOVE_DEVICE would wait
    forever. The context lifetime is guaranteed by stack ordering instead: usbccgp, above this
    filter, is removed before the remove IRP reaches the child filter DO.

Handler contract (see bff.h): a handler must either complete the IRP or pass it to the next
lower driver. BFF releases the remove lock after the handler returns.

Environment:

    Kernel mode, PASSIVE_LEVEL for the IRPs handled here.

--*/

#include "UsbBffClient.h"
#include "..\..\shared\UsbBffProtocol.h"

// The id injected into the compatible id list of hub children. It is deliberately not a USB
// format (no "USB\" prefix): Inf2Cat rule B2.6.4.9 restricts USB compatible id matching.
#define USBBFF_GENERIC_HUB_ID       L"BFF\\GENERIC_USB_HUB"
#define USBBFF_GENERIC_HUB_ID_CHARS ((ULONG)(sizeof(USBBFF_GENERIC_HUB_ID) / sizeof(WCHAR)) - 1)

// Upper bound used when scanning the multi-sz returned by the lower drivers (see below).
#define USBBFF_MAX_COMPAT_SCAN      4096

// TODO(S3): verify against the USBC_DEVICE_CONFIGURATION_INTERFACE_VERSION_1 macro in usbbusif.h.
#define USBBFF_USBC_IFACE_VERSION   1

static NTSTATUS
UsbBffStartDeviceCallback(
    _In_ PUSB_DEVICE_DESCRIPTOR         DeviceDescriptor,
    _In_ PUSB_CONFIGURATION_DESCRIPTOR  ConfigurationDescriptor,
    _Out_ PUSBC_FUNCTION_DESCRIPTOR    *FunctionDescriptorBuffer,
    _Out_ PULONG                        FunctionDescriptorBufferLength,
    _In_ PDEVICE_OBJECT                 FdoDeviceObject,
    _In_ PDEVICE_OBJECT                 PdoDeviceObject
    );

static VOID UsbBffIfaceReference(_In_ PVOID Context);
static VOID UsbBffIfaceDereference(_In_ PVOID Context);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffPnpStart)
#pragma alloc_text(PAGE, UsbBffPnpSurpriseRemoval)
#pragma alloc_text(PAGE, UsbBffPnpQueryId)
#pragma alloc_text(PAGE, UsbBffPnpQueryInterface)
#pragma alloc_text(PAGE, UsbBffStartDeviceCallback)
#endif

// Passes the IRP to the next lower device object without touching it.
static NTSTATUS
UsbBffpForward(
    _In_ BFFDEVICE BffDevice,
    _Inout_ PIRP   Irp
    )
{
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(BffDeviceWdmGetAttachedDevice(BffDevice), Irp);
}

// ---------------------------------------------------------------------------
// START_DEVICE / SURPRISE_REMOVAL
// ---------------------------------------------------------------------------

_Use_decl_annotations_
NTSTATUS
UsbBffPnpStart(
    BFFDEVICE BffDevice,
    PIRP      Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    NTSTATUS status;

    PAGED_CODE();

    if (ctx != NULL &&
        InterlockedCompareExchange(&ctx->Decision, 0, 0) == UsbBffDecisionBlock &&
        InterlockedCompareExchange(&ctx->PolicyEnforced, 0, 0))
    {
        // Reaching this point means the capabilities path did not stop the device.
        USBBFF_LOG(("%s: PDO %p: START_DEVICE denied by enforced Block (fallback path)\n",
                    __FUNCTION__, ctx->PhysicalDeviceObject));

        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_ACCESS_DENIED;
    }

    // START_DEVICE must be handled by the lower drivers first.
    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }
    else if (NT_SUCCESS(Irp->IoStatus.Status) && ctx != NULL)
    {
        // Records the start time used by the lazy identity timeout. Without it a composite
        // device would be reported as "descriptors unavailable" immediately.
        UsbBffInventoryMarkStarted(ctx);
    }

    status = Irp->IoStatus.Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpSurpriseRemoval(
    BFFDEVICE BffDevice,
    PIRP      Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);

    PAGED_CODE();

    // The device stays in the inventory until IRP_MN_REMOVE_DEVICE (UsbBffDeviceRemove), but is
    // no longer reported as running.
    if (ctx != NULL)
    {
        InterlockedExchange(&ctx->State, UsbBffStateRemoved);
        if (InterlockedCompareExchange(&ctx->Decision, 0, 0) == UsbBffDecisionBlock &&
            (InterlockedCompareExchange(&ctx->Enforcement, 0, 0) ==
                 UsbBffEnforcementRevokeRequested ||
             InterlockedCompareExchange(&ctx->Enforcement, 0, 0) ==
                 UsbBffEnforcementCyclePending))
        {
            UsbBffContextSetEnforcement(ctx, UsbBffEnforcementRevoked);
        }
        if (InterlockedCompareExchange(&ctx->RemovedEventSent, 1, 0) == 0)
        {
            UsbBffEventPostDevice(USB_BFF_EVENT_DEVICE_REMOVED, ctx);
        }
    }

    // The IRP must be forwarded with STATUS_SUCCESS; nothing else to do here.
    Irp->IoStatus.Status = STATUS_SUCCESS;
    return UsbBffpForward(BffDevice, Irp);
}

// ---------------------------------------------------------------------------
// Path B: composite configuration interface
// ---------------------------------------------------------------------------

static VOID
UsbBffIfaceReference(
    _In_ PVOID Context
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext((BFFDEVICE)Context);

    if (ctx != NULL)
    {
        InterlockedIncrement(&ctx->IfaceRefs);
    }
}

static VOID
UsbBffIfaceDereference(
    _In_ PVOID Context
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext((BFFDEVICE)Context);

    if (ctx != NULL)
    {
        InterlockedDecrement(&ctx->IfaceRefs);
    }
}

static NTSTATUS
UsbBffStartDeviceCallback(
    _In_ PUSB_DEVICE_DESCRIPTOR         DeviceDescriptor,
    _In_ PUSB_CONFIGURATION_DESCRIPTOR  ConfigurationDescriptor,
    _Out_ PUSBC_FUNCTION_DESCRIPTOR    *FunctionDescriptorBuffer,
    _Out_ PULONG                        FunctionDescriptorBufferLength,
    _In_ PDEVICE_OBJECT                 FdoDeviceObject,
    _In_ PDEVICE_OBJECT                 PdoDeviceObject
    )
/*++

Routine Description:

    USBC_START_DEVICE_CALLBACK. Called by usbccgp at PASSIVE_LEVEL while it starts a composite
    device. The descriptor buffers belong to usbccgp: everything needed is copied out during the
    call and no pointer is kept.

    Observation failures are fail-open. The only intentional failure is an enforced Block using
    the FailCallback composite action. No custom function descriptors are provided.

--*/
{
    USBBFF_CLASSIFICATION classification;

    UNREFERENCED_PARAMETER(FdoDeviceObject);

    PAGED_CODE();

    // No custom interface collections are provided.
    if (FunctionDescriptorBuffer != NULL)
    {
        *FunctionDescriptorBuffer = NULL;
    }

    if (FunctionDescriptorBufferLength != NULL)
    {
        *FunctionDescriptorBufferLength = 0;
    }

    if (DeviceDescriptor == NULL || ConfigurationDescriptor == NULL)
    {
        return STATUS_SUCCESS;
    }

    if (!UsbBffClassifyFromDescriptors(DeviceDescriptor, ConfigurationDescriptor, &classification))
    {
        USBBFF_LOG(("%s: PDO %p: malformed descriptors, ignored\n", __FUNCTION__, PdoDeviceObject));
        return STATUS_SUCCESS;
    }

    if (!UsbBffInventoryApplyDescriptorsByPdo(PdoDeviceObject, DeviceDescriptor, &classification))
    {
        USBBFF_LOG(("%s: PDO %p is not in the inventory\n", __FUNCTION__, PdoDeviceObject));
    }
    else
    {
        ULONG compositeAction;
        ULONG revokeMode;
        BOOLEAN block = UsbBffInventoryEvaluateByPdo(PdoDeviceObject, &compositeAction, &revokeMode);

        USBBFF_LOG(("%s: PDO %p VID_%04X&PID_%04X: %u interfaces, category mask %x\n",
                    __FUNCTION__,
                    PdoDeviceObject,
                    DeviceDescriptor->idVendor,
                    DeviceDescriptor->idProduct,
                    (unsigned)classification.InterfaceCount,
                    (unsigned)classification.InterfaceCategoryMask));

        if (block && compositeAction == USB_BFF_COMPOSITE_FAIL_CALLBACK)
        {
            return STATUS_NOT_SUPPORTED;
        }
        if (block && compositeAction == USB_BFF_COMPOSITE_REVOKE)
        {
            if (revokeMode == USB_BFF_REVOKE_CYCLE_PORT)
            {
                UsbBffEnforcementReevaluateByPdo(PdoDeviceObject);
            }
            else
            {
                ObReferenceObject(PdoDeviceObject);
                IoInvalidateDeviceState(PdoDeviceObject);
                ObDereferenceObject(PdoDeviceObject);
            }
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpQueryInterface(
    BFFDEVICE BffDevice,
    PIRP      Irp
    )
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);

    PAGED_CODE();

    if (UsbBffEnableCompositeCallback &&
        ctx != NULL &&
        ctx->NodeKind == UsbBffNodeDevice &&
        sp->Parameters.QueryInterface.Interface != NULL &&
        sp->Parameters.QueryInterface.Version == USBBFF_USBC_IFACE_VERSION &&
        sp->Parameters.QueryInterface.Size >= sizeof(USBC_DEVICE_CONFIGURATION_INTERFACE_V1) &&
        IsEqualGUID(sp->Parameters.QueryInterface.InterfaceType,
                    &USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID))
    {
        // The interface structure is allocated by the requester (usbccgp); this driver fills it in.
        PUSBC_DEVICE_CONFIGURATION_INTERFACE_V1 iface =
            (PUSBC_DEVICE_CONFIGURATION_INTERFACE_V1)sp->Parameters.QueryInterface.Interface;

        RtlZeroMemory(iface, sizeof(*iface));
        iface->Size = sizeof(*iface);
        iface->Version = USBBFF_USBC_IFACE_VERSION;
        iface->Context = BffDevice;
        iface->InterfaceReference = UsbBffIfaceReference;
        iface->InterfaceDereference = UsbBffIfaceDereference;
        iface->StartDeviceCallback = UsbBffStartDeviceCallback;

        // The provider references the interface on behalf of the requester, which releases it
        // through InterfaceDereference.
        iface->InterfaceReference(iface->Context);

        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    // Any other interface request: forward untouched.
    return UsbBffpForward(BffDevice, Irp);
}

// ---------------------------------------------------------------------------
// Hub compatible id injection
// ---------------------------------------------------------------------------

//
// Measures a multi-sz list: Chars receives the number of WCHARs including every string
// terminator and the final empty string (an empty list is 1). The size of the buffer is not
// known, so the scan is capped; a list that is not terminated within the cap is reported as
// malformed and left untouched by the caller. A well-formed list always terminates inside its
// own allocation, so the cap is only reached for corrupt input.
//
static BOOLEAN
UsbBffpMultiSzChars(
    _In_ const WCHAR *Buf,
    _In_ ULONG        Max,
    _Out_ PULONG      Chars
    )
{
    ULONG i = 0;

    *Chars = 0;

    for (;;)
    {
        if (i >= Max)
        {
            return FALSE;
        }

        if (Buf[i] == L'\0')
        {
            *Chars = i + 1;     // the final empty string
            return TRUE;
        }

        while (i < Max && Buf[i] != L'\0')
        {
            i++;
        }

        if (i >= Max)
        {
            return FALSE;
        }

        i++;                    // skip the terminator of this string
    }
}

//
// Appends USBBFF_GENERIC_HUB_ID to the compatible id list returned in Irp->IoStatus.Information.
// The list is replaced only when everything needed succeeded; on any failure the original list
// is left exactly as the lower drivers produced it.
//
static VOID
UsbBffpAppendHubId(
    _In_ PUSBBFF_DEVICE_CONTEXT Ctx,
    _Inout_ PIRP                Irp
    )
{
    WCHAR *old = (WCHAR *)Irp->IoStatus.Information;
    WCHAR *fresh;
    ULONG oldTotal = 1;             // an absent list behaves like an empty one
    ULONG newTotal;
    const ULONG ourLen = USBBFF_GENERIC_HUB_ID_CHARS;

    if (old != NULL)
    {
        ULONG cursor = 0;
        const WCHAR *str;
        ULONG len;

        if (!UsbBffpMultiSzChars(old, USBBFF_MAX_COMPAT_SCAN, &oldTotal))
        {
            USBBFF_LOG(("%s: PDO %p: malformed compatible id list, left unchanged\n",
                        __FUNCTION__, Ctx->PhysicalDeviceObject));
            return;
        }

        // Idempotent: another BFF-based filter (or an earlier pass) may already have added it.
        while (UsbBffNextMultiSz(old, oldTotal, &cursor, &str, &len))
        {
            if (len == ourLen && UsbBffStringStartsWithCI(str, len, USBBFF_GENERIC_HUB_ID))
            {
                return;
            }
        }
    }

    // Old strings (without the final empty string) + our string + its terminator + final empty string.
    newTotal = oldTotal + ourLen + 1;
    if (newTotal > USBBFF_MAX_COMPAT_SCAN)
    {
        return;
    }

    fresh = (WCHAR *)UsbBffAllocPagedZero((SIZE_T)newTotal * sizeof(WCHAR));
    if (fresh == NULL)
    {
        return;
    }

    if (old != NULL)
    {
        RtlCopyMemory(fresh, old, (SIZE_T)(oldTotal - 1) * sizeof(WCHAR));
    }

    // Appended last: every id that was listed before keeps its position, so the ranking of any
    // vendor-specific match is not disturbed.
    RtlCopyMemory(fresh + (oldTotal - 1), USBBFF_GENERIC_HUB_ID, (SIZE_T)(ourLen + 1) * sizeof(WCHAR));
    // fresh[newTotal - 1] is already zero (final empty string).

    if (old != NULL)
    {
        ExFreePoolWithTag(old, 0);          // allocated by a lower driver; tag unknown
    }

    Irp->IoStatus.Information = (ULONG_PTR)fresh;

    USBBFF_LOG(("%s: PDO %p: compatible id %ws added\n",
                __FUNCTION__, Ctx->PhysicalDeviceObject, USBBFF_GENERIC_HUB_ID));
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpQueryId(
    BFFDEVICE BffDevice,
    PIRP      Irp
    )
/*++

Routine Description:

    IRP_MN_QUERY_ID for a child PDO. Only BusQueryCompatibleIDs of hub children is modified; every
    other request is forwarded untouched. The Device ID and the Instance ID are never changed:
    they define the identity of the devnode.

--*/
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    NTSTATUS status;

    PAGED_CODE();

    if (!UsbBffEnableHubIdInjection ||
        ctx == NULL ||
        ctx->NodeKind != UsbBffNodeHub ||
        sp->Parameters.QueryId.IdType != BusQueryCompatibleIDs)
    {
        return UsbBffpForward(BffDevice, Irp);
    }

    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }
    else if (NT_SUCCESS(Irp->IoStatus.Status))
    {
        UsbBffpAppendHubId(ctx, Irp);
    }

    status = Irp->IoStatus.Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}
