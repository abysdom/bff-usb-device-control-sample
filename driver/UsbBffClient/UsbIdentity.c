/*++

Module Name:

    UsbIdentity.c

Abstract:

    Identity acquisition for BFF child devices.

    Path A (all devices):
        Send IOCTL_INTERNAL_USB_GET_DEVICE_CONFIG_INFO down the child stack and parse the
        returned hardware ids / compatible ids / device description.
        This request does NOT return the device descriptor, so VID/PID/REV come from the
        hardware id string and class information comes from the compatible id list.

    Path B (composite devices) lives in Pnp.c (USBC_START_DEVICE_CALLBACK) and uses
    UsbBffClassifyFromDescriptors() from UsbClassification.c.

    Locking rule: every function in this file writes into the device context without
    locking, so it must only be called from BFF_DEVICE_ADD, before the context is
    inserted into the inventory.

    Timing rule: BFF_DEVICE_ADD runs while BusRelations is being processed, before the child
    PDO has been reported to the PnP manager. The PDO has no devnode yet, so
    IoGetDeviceProperty / IoGetDevicePropertyData must NOT be used. Everything is obtained by
    sending requests down the child stack instead (internal IOCTL, PnP queries).

Environment:

    Kernel mode, PASSIVE_LEVEL only.

--*/

#include "UsbBffClient.h"
#include <ntstrsafe.h>

// TODO(S3): verify against the WDK 10.0.26100 usbioctl.h:
//   - the Version value expected in HUB_DEVICE_CONFIG_INFO
//   - the field names of HUB_DEVICE_CONFIG_INFO and USB_ID_STRING
//   - the routine that must free the USB_ID_STRING buffers
// All uses of those fields are isolated in the UsbBffp*IdString helpers and in
// UsbBffpSendHubConfigInfo() so that a header difference is fixed in one place.
#define USBBFF_HUB_CONFIG_INFO_VERSION  1

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffIdentityQueryHubConfigInfo)
#pragma alloc_text(PAGE, UsbBffIdentityQueryConnection)
#endif

static IO_COMPLETION_ROUTINE UsbBffpSyncCompletion;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// USB_ID_STRING accessors (see TODO(S3) above).
static BOOLEAN
UsbBffpGetIdString(
    _In_ const USB_ID_STRING *S,
    _Out_ const WCHAR       **Buffer,
    _Out_ PULONG              Chars
    )
{
    *Buffer = NULL;
    *Chars = 0;

    if (S->Buffer == NULL || S->LengthInBytes < sizeof(WCHAR))
    {
        return FALSE;
    }

    *Buffer = S->Buffer;
    *Chars = S->LengthInBytes / sizeof(WCHAR);
    return TRUE;
}

static VOID
UsbBffpFreeIdString(
    _Inout_ USB_ID_STRING *S
    )
{
    // The buffer was allocated by the hub driver; the caller is responsible for releasing it.
    if (S->Buffer != NULL)
    {
        ExFreePool(S->Buffer);
        S->Buffer = NULL;
        S->LengthInBytes = 0;
    }
}

// ---------------------------------------------------------------------------
// Synchronous internal IOCTL
// ---------------------------------------------------------------------------

static NTSTATUS
UsbBffpSyncCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp,
    _In_ PVOID          Context
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);

    // The issuer owns and frees the IRP.
    return STATUS_MORE_PROCESSING_REQUIRED;
}

//
// IOCTL_INTERNAL_USB_GET_DEVICE_CONFIG_INFO is METHOD_NEITHER: the structure is passed in
// Parameters.Others.Argument1. IoBuildDeviceIoControlRequest would put the buffer in
// Type3InputBuffer instead, so the IRP is built by hand.
//
static NTSTATUS
UsbBffpSendHubConfigInfo(
    _In_ PDEVICE_OBJECT         Target,
    _Inout_ HUB_DEVICE_CONFIG_INFO *Info
    )
{
    KEVENT event;
    PIRP irp;
    PIO_STACK_LOCATION next;
    NTSTATUS status;

    irp = IoAllocateIrp(Target->StackSize, FALSE);
    if (irp == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;

    next = IoGetNextIrpStackLocation(irp);
    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_GET_DEVICE_CONFIG_INFO;
    next->Parameters.Others.Argument1 = Info;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(irp, UsbBffpSyncCompletion, &event, TRUE, TRUE, TRUE);

    status = IoCallDriver(Target, irp);
    if (status == STATUS_PENDING)
    {
        // KernelMode so the stack cannot be paged out while the IRP is outstanding.
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }

    IoFreeIrp(irp);
    return status;
}

// ---------------------------------------------------------------------------
// Path A
// ---------------------------------------------------------------------------

static NTSTATUS
UsbBffpApplyHubConfigInfo(
    _Inout_ PUSBBFF_DEVICE_CONTEXT  Ctx,
    _In_ const HUB_DEVICE_CONFIG_INFO *Info
    )
{
    const WCHAR *buf;
    ULONG chars;
    BOOLEAN haveVid = FALSE;

    // Hardware ids: take the first id that carries a VID/PID.
    if (UsbBffpGetIdString(&Info->HardwareIds, &buf, &chars))
    {
        ULONG cursor = 0;
        const WCHAR *str;
        ULONG len;

        while (UsbBffNextMultiSz(buf, chars, &cursor, &str, &len))
        {
            USHORT vid, pid, rev;
            BOOLEAN hasRev;

            if (UsbBffParseHardwareId(str, len, &vid, &pid, &rev, &hasRev))
            {
                Ctx->Identity.VID = vid;
                Ctx->Identity.PID = pid;
                Ctx->Identity.BcdDevice = hasRev ? rev : 0;
                haveVid = TRUE;
                break;
            }
        }
    }

    // Compatible ids: class information.
    if (UsbBffpGetIdString(&Info->CompatibleIds, &buf, &chars))
    {
        UsbBffClassifyFromIds(buf, chars, &Ctx->Classification);
    }

    // Device description. The string may not be NUL terminated, hence the bounded copy.
    if (UsbBffpGetIdString(&Info->DeviceDescription, &buf, &chars))
    {
        (VOID)RtlStringCchCopyNW(Ctx->Identity.Description,
                                 RTL_NUMBER_OF(Ctx->Identity.Description),
                                 buf,
                                 chars);
    }

    // Device class 09 is a hub: keep it apart from ordinary devices.
    if (Ctx->Classification.DeviceClass == 0x09)
    {
        Ctx->NodeKind = UsbBffNodeHub;
    }

    return haveVid ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

_Use_decl_annotations_
NTSTATUS
UsbBffIdentityQueryHubConfigInfo(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    HUB_DEVICE_CONFIG_INFO info;
    PDEVICE_OBJECT target;
    NTSTATUS status;

    PAGED_CODE();

    // The next lower device object: the PDO, or another filter above the PDO.
    target = BffDeviceWdmGetAttachedDevice(Ctx->BffDevice);
    if (target == NULL)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    RtlZeroMemory(&info, sizeof(info));
    info.Version = USBBFF_HUB_CONFIG_INFO_VERSION;
    info.Length = sizeof(info);

    status = UsbBffpSendHubConfigInfo(target, &info);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: GET_DEVICE_CONFIG_INFO failed: %x\n", __FUNCTION__, status));
        return status;
    }

    // From here on the id string buffers belong to this routine.
    status = UsbBffpApplyHubConfigInfo(Ctx, &info);
    Ctx->IdentityFlags |= USBBFF_ID_SRC_HUB_CONFIG_INFO;

    UsbBffpFreeIdString(&info.HardwareIds);
    UsbBffpFreeIdString(&info.CompatibleIds);
    UsbBffpFreeIdString(&info.DeviceDescription);

    return status;
}

// ---------------------------------------------------------------------------
// Instance id, serial number, container id, location and port
// ---------------------------------------------------------------------------

//
// UsbBffDeviceAdd runs while BusRelations is still being processed: the child PDO has not been
// reported to the PnP manager yet and has no devnode, so IoGetDeviceProperty and
// IoGetDevicePropertyData cannot be used here. The same information is obtained by sending the
// PnP queries to the next lower device object, which is what the PnP manager does later:
//
//   IRP_MN_QUERY_ID            DeviceID, InstanceID, ContainerID
//   IRP_MN_QUERY_DEVICE_TEXT   location information
//   IRP_MN_QUERY_CAPABILITIES  Address (the port number)
//
// ASSUMPTION (same nature as S1): the hub driver answers these requests for a PDO that has not
// been reported yet. Every query is optional; a failed one only leaves its fields empty.
//

static NTSTATUS
UsbBffpCallSync(
    _In_ PDEVICE_OBJECT Target,
    _In_ PIRP           Irp
    )
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(Irp, UsbBffpSyncCompletion, &event, TRUE, TRUE, TRUE);

    status = IoCallDriver(Target, Irp);
    if (status == STATUS_PENDING)
    {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    }

    return status;
}

// Allocates a PnP IRP for the next lower device. PnP IRPs must start as STATUS_NOT_SUPPORTED.
static PIRP
UsbBffpAllocPnpIrp(
    _In_ PDEVICE_OBJECT          Target,
    _In_ UCHAR                   Minor,
    _Outptr_ PIO_STACK_LOCATION *Next
    )
{
    PIRP irp = IoAllocateIrp(Target->StackSize, FALSE);

    *Next = NULL;
    if (irp == NULL)
    {
        return NULL;
    }

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;

    *Next = IoGetNextIrpStackLocation(irp);
    (*Next)->MajorFunction = IRP_MJ_PNP;
    (*Next)->MinorFunction = Minor;
    return irp;
}

// Copies the string returned in Irp->IoStatus.Status/Information into Out and releases it.
// The returned buffer is only valid (and only owned by this driver) when the query succeeded.
static NTSTATUS
UsbBffpTakeString(
    _In_ PIRP    Irp,
    _In_ NTSTATUS QueryStatus,
    _Out_writes_(OutChars) PWCHAR Out,
    _In_ ULONG   OutChars
    )
{
    PWCHAR result;
    NTSTATUS status = QueryStatus;

    Out[0] = L'\0';

    if (!NT_SUCCESS(QueryStatus))
    {
        return QueryStatus;
    }

    result = (PWCHAR)Irp->IoStatus.Information;
    if (result == NULL)
    {
        return STATUS_NOT_FOUND;
    }

    status = RtlStringCchCopyW(Out, OutChars, result);
    if (status == STATUS_BUFFER_OVERFLOW)
    {
        status = STATUS_SUCCESS;        // truncated to the buffer, still NUL terminated
    }

    ExFreePoolWithTag(result, 0);       // allocated by the lower driver; tag unknown
    Irp->IoStatus.Information = 0;
    return status;
}

static NTSTATUS
UsbBffpQueryIdString(
    _In_ PDEVICE_OBJECT Target,
    _In_ BUS_QUERY_ID_TYPE Type,
    _Out_writes_(OutChars) PWCHAR Out,
    _In_ ULONG OutChars
    )
{
    PIO_STACK_LOCATION next;
    PIRP irp;
    NTSTATUS status;

    Out[0] = L'\0';

    irp = UsbBffpAllocPnpIrp(Target, IRP_MN_QUERY_ID, &next);
    if (irp == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    next->Parameters.QueryId.IdType = Type;

    status = UsbBffpCallSync(Target, irp);
    status = UsbBffpTakeString(irp, status, Out, OutChars);

    IoFreeIrp(irp);
    return status;
}

static NTSTATUS
UsbBffpQueryLocationText(
    _In_ PDEVICE_OBJECT Target,
    _Out_writes_(OutChars) PWCHAR Out,
    _In_ ULONG OutChars
    )
{
    PIO_STACK_LOCATION next;
    PIRP irp;
    NTSTATUS status;

    Out[0] = L'\0';

    irp = UsbBffpAllocPnpIrp(Target, IRP_MN_QUERY_DEVICE_TEXT, &next);
    if (irp == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    next->Parameters.QueryDeviceText.DeviceTextType = DeviceTextLocationInformation;
    next->Parameters.QueryDeviceText.LocaleId = 0x0409;     // en-US

    status = UsbBffpCallSync(Target, irp);
    status = UsbBffpTakeString(irp, status, Out, OutChars);

    IoFreeIrp(irp);
    return status;
}

static NTSTATUS
UsbBffpQueryAddress(
    _In_ PDEVICE_OBJECT Target,
    _Out_ PULONG        Address
    )
{
    DEVICE_CAPABILITIES caps;
    PIO_STACK_LOCATION next;
    PIRP irp;
    NTSTATUS status;

    *Address = (ULONG)-1;

    irp = UsbBffpAllocPnpIrp(Target, IRP_MN_QUERY_CAPABILITIES, &next);
    if (irp == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(&caps, sizeof(caps));
    caps.Size = sizeof(caps);
    caps.Version = 1;
    caps.Address = (ULONG)-1;
    caps.UINumber = (ULONG)-1;
    next->Parameters.DeviceCapabilities.Capabilities = &caps;

    status = UsbBffpCallSync(Target, irp);
    if (NT_SUCCESS(status))
    {
        *Address = caps.Address;
    }

    IoFreeIrp(irp);
    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffIdentityQueryConnection(
    PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    PDEVICE_OBJECT target;
    WCHAR deviceId[USBBFF_MAX_STRING];
    WCHAR instanceId[USBBFF_MAX_STRING];
    WCHAR container[64];
    ULONG address = (ULONG)-1;
    NTSTATUS deviceIdStatus;
    NTSTATUS status;
    NTSTATUS result = STATUS_UNSUCCESSFUL;

    PAGED_CODE();

    // The next lower device object: the PDO, or another filter above the PDO.
    target = BffDeviceWdmGetAttachedDevice(Ctx->BffDevice);
    if (target == NULL)
    {
        return STATUS_NO_SUCH_DEVICE;
    }

    //
    // Device instance id = "<DeviceID>\<InstanceID>", e.g. "USB\VID_0781&PID_5567\4C5300012305".
    // The InstanceID is the serial number only if the device has one; otherwise the hub generates
    // an id that contains '&'.
    //
    deviceIdStatus = UsbBffpQueryIdString(target, BusQueryDeviceID, deviceId, RTL_NUMBER_OF(deviceId));
    status = UsbBffpQueryIdString(target, BusQueryInstanceID, instanceId, RTL_NUMBER_OF(instanceId));

    if (NT_SUCCESS(status) && instanceId[0] != L'\0')
    {
        PWCHAR c;
        BOOLEAN generated = FALSE;

        if (NT_SUCCESS(deviceIdStatus) && deviceId[0] != L'\0')
        {
            (VOID)RtlStringCchPrintfW(Ctx->Identity.InstanceId,
                                      RTL_NUMBER_OF(Ctx->Identity.InstanceId),
                                      L"%ls\\%ls", deviceId, instanceId);
        }
        else
        {
            (VOID)RtlStringCchCopyW(Ctx->Identity.InstanceId,
                                    RTL_NUMBER_OF(Ctx->Identity.InstanceId),
                                    instanceId);
        }

        for (c = instanceId; *c != L'\0'; c++)
        {
            if (*c == L'&')
            {
                generated = TRUE;
                break;
            }
        }

        if (!generated)
        {
            Ctx->Identity.HasSerial = TRUE;
            (VOID)RtlStringCchCopyW(Ctx->Identity.Serial, RTL_NUMBER_OF(Ctx->Identity.Serial), instanceId);
        }

        result = STATUS_SUCCESS;
    }

    //
    // Container id, returned as the string "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}".
    //
    status = UsbBffpQueryIdString(target, BusQueryContainerID, container, RTL_NUMBER_OF(container));
    if (NT_SUCCESS(status) && container[0] != L'\0')
    {
        UNICODE_STRING text;
        GUID guid;

        RtlInitUnicodeString(&text, container);
        if (NT_SUCCESS(RtlGUIDFromString(&text, &guid)))
        {
            Ctx->Identity.ContainerId = guid;
        }
    }

    //
    // Location information, e.g. "Port_#0003.Hub_#0001".
    //
    (VOID)UsbBffpQueryLocationText(target,
                                   Ctx->Connection.LocationInfo,
                                   RTL_NUMBER_OF(Ctx->Connection.LocationInfo));

    //
    // Port number: the Address member of the device capabilities.
    //
    status = UsbBffpQueryAddress(target, &address);
    if (NT_SUCCESS(status) && address != (ULONG)-1)
    {
        Ctx->Connection.PortNumber = address;
    }

    if (NT_SUCCESS(result))
    {
        Ctx->IdentityFlags |= USBBFF_ID_SRC_DEVICE_PROPERTIES;
    }
    else
    {
        USBBFF_LOG(("%s: instance id query failed\n", __FUNCTION__));
    }

    return result;
}
