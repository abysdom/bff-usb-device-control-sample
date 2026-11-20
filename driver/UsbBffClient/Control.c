/*++

Module Name:

    Control.c

Abstract:

    Minimal read-only control device (M1) so that the inventory can be observed from user mode.

      IOCTL_USB_BFF_GET_VERSION
      IOCTL_USB_BFF_ENUM_DEVICES

    The remaining IOCTLs of spec section 20 (policy, events, ...) belong to M2/M3.

Security:

    The device is a KMDF control device protected by an SDDL string that grants access to
    SYSTEM and the built-in Administrators group only. Requests are METHOD_BUFFERED, every
    input structure is validated for size and version, and nothing here blocks for long.

Environment:

    Kernel mode. The device and its queue run at PASSIVE_LEVEL because the inventory uses a
    wait lock.

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

#define USBBFF_DRIVER_VERSION_MAJOR     0
#define USBBFF_DRIVER_VERSION_MINOR     1

// The protocol header and the kernel types must agree.
C_ASSERT(USB_BFF_MAX_STRING == USBBFF_MAX_STRING);
C_ASSERT(USB_BFF_MAX_INTERFACES == USBBFF_MAX_IFACES);
C_ASSERT((ULONG)UsbBffNodeUnknown == USB_BFF_NODE_UNKNOWN);
C_ASSERT((ULONG)UsbBffNodeRootHub == USB_BFF_NODE_ROOT_HUB);
C_ASSERT((ULONG)UsbBffNodeHub == USB_BFF_NODE_HUB);
C_ASSERT((ULONG)UsbBffNodeDevice == USB_BFF_NODE_DEVICE);
C_ASSERT((ULONG)UsbBffCategoryUnknown == USB_BFF_CATEGORY_UNKNOWN);
C_ASSERT((ULONG)UsbBffCategoryMassStorage == USB_BFF_CATEGORY_MASS_STORAGE);
C_ASSERT((ULONG)UsbBffCategoryHid == USB_BFF_CATEGORY_HID);
C_ASSERT((ULONG)UsbBffCategoryAudio == USB_BFF_CATEGORY_AUDIO);
C_ASSERT((ULONG)UsbBffCategoryNetwork == USB_BFF_CATEGORY_NETWORK);
C_ASSERT((ULONG)UsbBffCategoryComposite == USB_BFF_CATEGORY_COMPOSITE);
C_ASSERT((ULONG)UsbBffCategoryOther == USB_BFF_CATEGORY_OTHER);
C_ASSERT((ULONG)UsbBffStateDiscovered == USB_BFF_STATE_DISCOVERED);
C_ASSERT((ULONG)UsbBffStateIdentityPending == USB_BFF_STATE_IDENTITY_PENDING);
C_ASSERT((ULONG)UsbBffStateIdentityReady == USB_BFF_STATE_IDENTITY_READY);
C_ASSERT((ULONG)UsbBffStateStarted == USB_BFF_STATE_STARTED);
C_ASSERT((ULONG)UsbBffStateRemoved == USB_BFF_STATE_REMOVED);
C_ASSERT(USBBFF_ID_SRC_HUB_CONFIG_INFO == USB_BFF_ID_SRC_HUB_CONFIG_INFO);
C_ASSERT(USBBFF_ID_SRC_DESCRIPTORS == USB_BFF_ID_SRC_DESCRIPTORS);
C_ASSERT(USBBFF_ID_SRC_DEVICE_PROPERTIES == USB_BFF_ID_SRC_DEVICE_PROPERTIES);
C_ASSERT(USBBFF_ID_DESCRIPTORS_UNAVAILABLE == USB_BFF_ID_DESCRIPTORS_UNAVAILABLE);

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL UsbBffEvtControlIoDeviceControl;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffControlDeviceCreate)
#pragma alloc_text(PAGE, UsbBffEvtControlIoDeviceControl)
#endif

// ---------------------------------------------------------------------------
// Kernel snapshot -> wire structure
// ---------------------------------------------------------------------------

static VOID
UsbBffpCopyString(
    _Out_writes_(USB_BFF_MAX_STRING) PWCHAR Dest,
    _In_reads_(USBBFF_MAX_STRING) const WCHAR *Src
    )
{
    RtlCopyMemory(Dest, Src, USB_BFF_MAX_STRING * sizeof(WCHAR));
    Dest[USB_BFF_MAX_STRING - 1] = L'\0';      // never trust the source to be terminated
}

static VOID
UsbBffpToWire(
    _In_ const USBBFF_DEVICE_SNAPSHOT *S,
    _Out_ PUSB_BFF_DEVICE_INFO_V1      D
    )
{
    ULONG i;

    RtlZeroMemory(D, sizeof(*D));

    D->NodeKind = (ULONG)S->NodeKind;
    D->State = (ULONG)S->State;
    D->IdentityFlags = S->IdentityFlags;
    D->IdentityComplete = S->IdentityComplete ? 1 : 0;
    D->Generation = S->Generation;

    D->VID = S->Identity.VID;
    D->PID = S->Identity.PID;
    D->BcdDevice = S->Identity.BcdDevice;
    D->HasSerial = S->Identity.HasSerial ? 1 : 0;
    D->iManufacturer = S->Identity.iManufacturer;
    D->iProduct = S->Identity.iProduct;
    D->iSerialNumber = S->Identity.iSerialNumber;
    D->ContainerId = S->Identity.ContainerId;

    D->PortNumber = S->Connection.PortNumber;

    D->Category = (ULONG)S->Classification.Category;
    D->IsComposite = S->Classification.IsComposite ? 1 : 0;
    D->DeviceClass = S->Classification.DeviceClass;
    D->DeviceSubClass = S->Classification.DeviceSubClass;
    D->DeviceProtocol = S->Classification.DeviceProtocol;
    D->InterfaceCategoryMask = S->Classification.InterfaceCategoryMask;
    D->InterfaceCount = S->Classification.InterfaceCount;

    for (i = 0; i < S->Classification.InterfaceCount && i < USB_BFF_MAX_INTERFACES; i++)
    {
        D->Interfaces[i].InterfaceNumber = S->Classification.Interfaces[i].InterfaceNumber;
        D->Interfaces[i].FirstInterface = S->Classification.Interfaces[i].FirstInterface;
        D->Interfaces[i].InterfaceClass = S->Classification.Interfaces[i].Class;
        D->Interfaces[i].InterfaceSubClass = S->Classification.Interfaces[i].SubClass;
        D->Interfaces[i].InterfaceProtocol = S->Classification.Interfaces[i].Protocol;
        D->Interfaces[i].Category = S->Classification.Interfaces[i].Category;
    }

    // Guard against a corrupted count; the wire structure never claims more than it carries.
    if (D->InterfaceCount > USB_BFF_MAX_INTERFACES)
    {
        D->InterfaceCount = USB_BFF_MAX_INTERFACES;
    }

    UsbBffpCopyString(D->InstanceId, S->Identity.InstanceId);
    UsbBffpCopyString(D->Serial, S->Identity.Serial);
    UsbBffpCopyString(D->Description, S->Identity.Description);
    UsbBffpCopyString(D->LocationInfo, S->Connection.LocationInfo);
}

// ---------------------------------------------------------------------------
// IOCTL handlers
// ---------------------------------------------------------------------------

static NTSTATUS
UsbBffpGetVersion(
    _In_ WDFREQUEST     Request,
    _Out_ PULONG_PTR    Information
    )
{
    PUSB_BFF_VERSION_V1 out;
    NTSTATUS status;

    *Information = 0;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    RtlZeroMemory(out, sizeof(*out));
    out->Size = sizeof(*out);
    out->Version = USB_BFF_PROTOCOL_VERSION;
    out->ProtocolVersion = USB_BFF_PROTOCOL_VERSION;
    out->DriverVersionMajor = USBBFF_DRIVER_VERSION_MAJOR;
    out->DriverVersionMinor = USBBFF_DRIVER_VERSION_MINOR;
    out->MaxStringChars = USB_BFF_MAX_STRING;

    *Information = sizeof(*out);
    return STATUS_SUCCESS;
}

static NTSTATUS
UsbBffpEnumDevices(
    _In_ WDFREQUEST     Request,
    _Out_ PULONG_PTR    Information
    )
{
    PUSB_BFF_ENUM_DEVICES_INPUT_V1 in;
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V1 out;
    size_t outLen = 0;
    const size_t headerSize = FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V1, Entries);
    PUSBBFF_DEVICE_SNAPSHOT snaps = NULL;
    ULONG capacity;
    ULONG copied = 0;
    ULONG total = 0;
    ULONG generation = 0;
    ULONG i;
    NTSTATUS status;
    NTSTATUS enumStatus;

    *Information = 0;

    //
    // The buffer is shared by input and output (METHOD_BUFFERED): validate the input first,
    // before anything is written to the output.
    //
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (in->Size != sizeof(*in) || in->Flags != 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (in->Version != USB_BFF_PROTOCOL_VERSION)
    {
        return STATUS_REVISION_MISMATCH;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, headerSize, (PVOID *)&out, &outLen);
    if (!NT_SUCCESS(status))
    {
        return status;      // STATUS_BUFFER_TOO_SMALL
    }

    // From here on "in" must not be used: it aliases "out".

    capacity = (ULONG)((outLen - headerSize) / sizeof(USB_BFF_DEVICE_INFO_V1));
    if (capacity > USB_BFF_MAX_ENUM_ENTRIES)
    {
        capacity = USB_BFF_MAX_ENUM_ENTRIES;
    }

    if (capacity > 0)
    {
        SIZE_T bytes;

        status = RtlSizeTMult(capacity, sizeof(USBBFF_DEVICE_SNAPSHOT), &bytes);
        if (!NT_SUCCESS(status))
        {
            return status;
        }

#if NTDDI_VERSION >= NTDDI_WIN10_VB
        snaps = (PUSBBFF_DEVICE_SNAPSHOT)ExAllocatePool2(POOL_FLAG_PAGED, bytes, USBBFF_TAG);
#else
        snaps = (PUSBBFF_DEVICE_SNAPSHOT)ExAllocatePoolWithTag(PagedPool, bytes, USBBFF_TAG);
#endif
        if (snaps == NULL)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    enumStatus = UsbBffInventorySnapshot(snaps, capacity, &copied, &total, &generation);

    RtlZeroMemory(out, headerSize);
    out->HeaderSize = (ULONG)headerSize;
    out->Version = USB_BFF_PROTOCOL_VERSION;
    out->TotalCount = total;
    out->ReturnedCount = copied;
    out->InventoryGeneration = generation;
    out->EntrySize = sizeof(USB_BFF_DEVICE_INFO_V1);

    for (i = 0; i < copied; i++)
    {
        UsbBffpToWire(&snaps[i], &out->Entries[i]);
    }

    if (snaps != NULL)
    {
        ExFreePoolWithTag(snaps, USBBFF_TAG);
    }

    *Information = headerSize + (size_t)copied * sizeof(USB_BFF_DEVICE_INFO_V1);

    // STATUS_BUFFER_OVERFLOW is a warning: the data copied so far still reaches the caller.
    return enumStatus;
}

VOID
UsbBffEvtControlIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
    )
{
    NTSTATUS status;
    ULONG_PTR information = 0;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    PAGED_CODE();

    switch (IoControlCode)
    {
    case IOCTL_USB_BFF_GET_VERSION:
        status = UsbBffpGetVersion(Request, &information);
        break;

    case IOCTL_USB_BFF_ENUM_DEVICES:
        status = UsbBffpEnumDevices(Request, &information);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, information);
}

// ---------------------------------------------------------------------------
// Control device creation
// ---------------------------------------------------------------------------

_Use_decl_annotations_
NTSTATUS
UsbBffControlDeviceCreate(
    WDFDRIVER Driver
    )
{
    DECLARE_CONST_UNICODE_STRING(deviceName, L"\\Device\\UsbBffClient");
    DECLARE_CONST_UNICODE_STRING(linkName, L"\\DosDevices\\UsbBffClient");
    // SYSTEM and Builtin\Administrators: full access; everyone else: none.
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

    PWDFDEVICE_INIT init;
    WDF_OBJECT_ATTRIBUTES deviceAttr;
    WDF_OBJECT_ATTRIBUTES queueAttr;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE device;
    WDFQUEUE queue;
    NTSTATUS status;

    PAGED_CODE();

    init = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (init == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfDeviceInitAssignName(init, &deviceName);
    if (!NT_SUCCESS(status))
    {
        goto Cleanup;
    }

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetCharacteristics(init, FILE_DEVICE_SECURE_OPEN, FALSE);

    // PASSIVE_LEVEL callbacks: the inventory uses a wait lock.
    WDF_OBJECT_ATTRIBUTES_INIT(&deviceAttr);
    deviceAttr.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&init, &deviceAttr, &device);
    if (!NT_SUCCESS(status))
    {
        goto Cleanup;       // on failure the framework has already freed (and NULLed) init
    }

    status = WdfDeviceCreateSymbolicLink(device, &linkName);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(device);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.PowerManaged = WdfFalse;            // control devices are not power managed
    queueConfig.EvtIoDeviceControl = UsbBffEvtControlIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttr);
    queueAttr.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfIoQueueCreate(device, &queueConfig, &queueAttr, &queue);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(device);
        return status;
    }

    WdfControlFinishInitializing(device);
    return STATUS_SUCCESS;

Cleanup:
    if (init != NULL)
    {
        WdfDeviceInitFree(init);
    }
    return status;
}
