/*++

Module Name:

    Control.c

Abstract:

    Versioned control device for inventory and policy management.

      IOCTL_USB_BFF_GET_VERSION
      IOCTL_USB_BFF_GET_CAPABILITIES
      IOCTL_USB_BFF_ENUM_DEVICES (V1 and V2)
      IOCTL_USB_BFF_GET_POLICY
      IOCTL_USB_BFF_SET_POLICY
      IOCTL_USB_BFF_REMOVE_POLICY

Security:

    The device is a KMDF control device protected by an SDDL string that grants access to
    SYSTEM and the built-in Administrators group only. Requests are METHOD_BUFFERED, every
    input structure is validated for size and version, and nothing here blocks for long.

Environment:

    Kernel mode. The device and its queue run at PASSIVE_LEVEL because the inventory uses a
    wait lock.

Life cycle:

    The control device is created when the first hub filter device is added and destroyed when
    the last one is removed. The driver can be unloaded only when no hub filter devices exist.

Known risk (BFF coupling):

    BffInitialize replaces every entry of the driver object's MajorFunction table with
    BffDispatchAny, so IRPs for this WDF control device are dispatched there too.
    BffDispatchAny checks DeviceObject->Size against the size of the BFF device extension
    before it reads the signature, which narrows the window. Whether Size always covers the
    allocated extension of a KMDF control device has not been verified. No fault has been
    observed in testing.

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

#define USBBFF_DRIVER_VERSION_MAJOR     0
#define USBBFF_DRIVER_VERSION_MINOR     1

// The protocol header and the kernel types must agree.
C_ASSERT(USB_BFF_MAX_STRING == USBBFF_MAX_STRING);
C_ASSERT(USB_BFF_MAX_INTERFACES == USBBFF_MAX_IFACES);
C_ASSERT((ULONG)UsbBffReasonNone == USB_BFF_REASON_NONE);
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
C_ASSERT((ULONG)UsbBffDecisionAllow == USB_BFF_DECISION_ALLOW);
C_ASSERT((ULONG)UsbBffDecisionBlock == USB_BFF_DECISION_BLOCK);
C_ASSERT((ULONG)UsbBffDecisionAudit == USB_BFF_DECISION_AUDIT);
C_ASSERT((ULONG)UsbBffReasonRule == USB_BFF_REASON_RULE);
C_ASSERT((ULONG)UsbBffReasonDefault == USB_BFF_REASON_DEFAULT);
C_ASSERT((ULONG)UsbBffReasonNoPolicy == USB_BFF_REASON_NO_POLICY);
C_ASSERT((ULONG)UsbBffReasonProtected == USB_BFF_REASON_PROTECTED);
C_ASSERT((ULONG)UsbBffReasonIdentityUnavailable == USB_BFF_REASON_IDENTITY_UNAVAILABLE);
C_ASSERT((ULONG)UsbBffReasonAuditOnly == USB_BFF_REASON_AUDIT_ONLY);
C_ASSERT((ULONG)UsbBffReasonEnforcementOff == USB_BFF_REASON_ENFORCEMENT_OFF);
C_ASSERT((ULONG)UsbBffEnforcementNotEnforced == USB_BFF_ENFORCEMENT_NOT_ENFORCED);
C_ASSERT((ULONG)UsbBffEnforcementHwDisabled == USB_BFF_ENFORCEMENT_HW_DISABLED);
C_ASSERT((ULONG)UsbBffEnforcementRevokeRequested == USB_BFF_ENFORCEMENT_REVOKE_REQUESTED);
C_ASSERT((ULONG)UsbBffEnforcementRevoked == USB_BFF_ENFORCEMENT_REVOKED);
C_ASSERT((ULONG)UsbBffEnforcementCallbackFailed == USB_BFF_ENFORCEMENT_CALLBACK_FAILED);
C_ASSERT((ULONG)UsbBffEnforcementCyclePending == USB_BFF_ENFORCEMENT_CYCLE_PENDING);
C_ASSERT((ULONG)UsbBffEnforcementNotEvaluated == USB_BFF_ENFORCEMENT_NOT_EVALUATED);
C_ASSERT((ULONG)UsbBffEnforcementCycleFailed == USB_BFF_ENFORCEMENT_CYCLE_FAILED);
C_ASSERT(USBBFF_ID_SRC_HUB_CONFIG_INFO == USB_BFF_ID_SRC_HUB_CONFIG_INFO);
C_ASSERT(USBBFF_ID_SRC_DESCRIPTORS == USB_BFF_ID_SRC_DESCRIPTORS);
C_ASSERT(USBBFF_ID_SRC_DEVICE_PROPERTIES == USB_BFF_ID_SRC_DEVICE_PROPERTIES);
C_ASSERT(USBBFF_ID_DESCRIPTORS_UNAVAILABLE == USB_BFF_ID_DESCRIPTORS_UNAVAILABLE);
C_ASSERT(FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) +
         USB_BFF_MAX_RULES * sizeof(USB_BFF_POLICY_RULE_V2) <= USB_BFF_MAX_POLICY_SIZE);
C_ASSERT(USB_BFF_EVENT_RING_SIZE == 256);
C_ASSERT((sizeof(USB_BFF_EVENT_V3) % 4) == 0);
C_ASSERT(USB_BFF_EVENT_DEVICE_ADDED == 1);
C_ASSERT(USB_BFF_EVENT_POLICY_ERROR == 9);

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL UsbBffEvtControlIoDeviceControl;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP UsbBffEvtControlCleanup;
static EVT_WDF_OBJECT_CONTEXT_DESTROY UsbBffEvtControlDestroy;
static NTSTATUS UsbBffpControlDeviceCreate(_In_ WDFDRIVER Driver, _Out_ WDFDEVICE *Device);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffControlInitialize)
#pragma alloc_text(PAGE, UsbBffControlDeviceAcquire)
#pragma alloc_text(PAGE, UsbBffControlDeviceRelease)
#pragma alloc_text(PAGE, UsbBffEvtControlCleanup)
#pragma alloc_text(PAGE, UsbBffEvtControlDestroy)
#pragma alloc_text(PAGE, UsbBffpControlDeviceCreate)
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

static VOID
UsbBffpToWireV2(
    _In_ const USBBFF_DEVICE_SNAPSHOT *S,
    _Out_ PUSB_BFF_DEVICE_INFO_V2 D
    )
{
    UsbBffpToWire(S, &D->V1);
    D->Decision = (ULONG)S->Decision;
    D->Enforcement = (ULONG)S->Enforcement;
    D->Reason = S->Reason;
    D->ReasonCode = S->ReasonCode;
    D->PolicyId = S->PolicyId;
    D->PolicyVersion = S->PolicyVersion;
    D->RuleIndex = S->RuleIndex;
    D->DecisionTime100ns = S->DecisionTime100ns;
    D->RestartRequired = S->RestartRequired ? 1 : 0;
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
    out->Version = USB_BFF_STRUCTURE_VERSION_V1;
    out->ProtocolVersion = USB_BFF_PROTOCOL_VERSION;
    out->DriverVersionMajor = USBBFF_DRIVER_VERSION_MAJOR;
    out->DriverVersionMinor = USBBFF_DRIVER_VERSION_MINOR;
    out->MaxStringChars = USB_BFF_MAX_STRING;

    *Information = sizeof(*out);
    return STATUS_SUCCESS;
}

static NTSTATUS
UsbBffpGetCapabilities(
    _In_ WDFREQUEST Request,
    _In_ size_t InputBufferLength,
    _Out_ PULONG_PTR Information
    )
{
    ULONG requestedVersion = USB_BFF_STRUCTURE_VERSION_V2;
    PUSB_BFF_CAPABILITIES_V2 outV2;
    NTSTATUS status;

    *Information = 0;
    if (InputBufferLength != 0)
    {
        size_t inputLength = 0;
        PULONG input = NULL;
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(ULONG) * 2, (PVOID *)&input, &inputLength);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        if (inputLength != InputBufferLength || inputLength != sizeof(ULONG) * 2)
        {
            return STATUS_INFO_LENGTH_MISMATCH;
        }
        {
            ULONG header[2];
            RtlCopyMemory(header, input, sizeof(header));
            requestedVersion = header[1];
            if (header[0] != sizeof(header) ||
                (requestedVersion != USB_BFF_STRUCTURE_VERSION_V2 &&
                 requestedVersion != USB_BFF_STRUCTURE_VERSION_V3))
            {
                return STATUS_REVISION_MISMATCH;
            }
        }
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        requestedVersion == USB_BFF_STRUCTURE_VERSION_V3 ?
            sizeof(USB_BFF_CAPABILITIES_V3) : sizeof(USB_BFF_CAPABILITIES_V2),
        (PVOID *)&outV2,
        NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    RtlZeroMemory(outV2,
        requestedVersion == USB_BFF_STRUCTURE_VERSION_V3 ?
            sizeof(USB_BFF_CAPABILITIES_V3) : sizeof(USB_BFF_CAPABILITIES_V2));
    outV2->Size = requestedVersion == USB_BFF_STRUCTURE_VERSION_V3 ?
        sizeof(USB_BFF_CAPABILITIES_V3) : sizeof(USB_BFF_CAPABILITIES_V2);
    outV2->Version = requestedVersion;
    outV2->ProtocolVersion = USB_BFF_PROTOCOL_VERSION;
    outV2->MaxRules = USB_BFF_MAX_RULES;
    outV2->MaxPolicySize = USB_BFF_MAX_POLICY_SIZE;
    outV2->SupportedMatchFlags = USB_BFF_MATCH_ALL;
    outV2->EnableEnforcement = UsbBffEnableEnforcement ? 1 : 0;
    if (requestedVersion == USB_BFF_STRUCTURE_VERSION_V3)
    {
        PUSB_BFF_CAPABILITIES_V3 outV3 = (PUSB_BFF_CAPABILITIES_V3)outV2;
        outV3->EventRingSize = USB_BFF_EVENT_RING_SIZE;
        outV3->EventEntrySize = sizeof(USB_BFF_EVENT_V3);
        outV3->Features = USB_BFF_FEATURE_EVENTS | USB_BFF_FEATURE_LKG;
        outV3->LkgEnabled = UsbBffEnableLkg ? 1 : 0;
    }
    *Information = outV2->Size;
    return STATUS_SUCCESS;
}

static NTSTATUS
UsbBffpGetPolicy(
    _In_ WDFREQUEST Request,
    _In_ size_t InputBufferLength,
    _Out_ PULONG_PTR Information
    )
{
    ULONG requestedVersion = USB_BFF_STRUCTURE_VERSION_V2;
    PUSB_BFF_POLICY_SUMMARY_V2 outV2;
    NTSTATUS status;

    *Information = 0;
    if (InputBufferLength != 0)
    {
        size_t inputLength = 0;
        PULONG input = NULL;
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(ULONG) * 2, (PVOID *)&input, &inputLength);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
        if (inputLength != InputBufferLength || inputLength != sizeof(ULONG) * 2)
        {
            return STATUS_INFO_LENGTH_MISMATCH;
        }
        {
            ULONG header[2];
            RtlCopyMemory(header, input, sizeof(header));
            requestedVersion = header[1];
            if (header[0] != sizeof(header) ||
                (requestedVersion != USB_BFF_STRUCTURE_VERSION_V2 &&
                 requestedVersion != USB_BFF_STRUCTURE_VERSION_V3))
            {
                return STATUS_REVISION_MISMATCH;
            }
        }
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        requestedVersion == USB_BFF_STRUCTURE_VERSION_V3 ?
            sizeof(USB_BFF_POLICY_SUMMARY_V3) : sizeof(USB_BFF_POLICY_SUMMARY_V2),
        (PVOID *)&outV2,
        NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (requestedVersion == USB_BFF_STRUCTURE_VERSION_V3)
    {
        UsbBffPolicyGetSummaryV3(outV2);
        *Information = sizeof(USB_BFF_POLICY_SUMMARY_V3);
    }
    else
    {
        UsbBffPolicyGetSummary(outV2);
        *Information = sizeof(*outV2);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
UsbBffpSetPolicy(
    _In_ WDFREQUEST Request
    )
{
    PVOID input;
    size_t inputLength;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(
        Request,
        FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules),
        &input,
        &inputLength);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    if (inputLength > MAXULONG)
    {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    status = UsbBffPolicySet(input, (ULONG)inputLength);
    if (NT_SUCCESS(status))
    {
        UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_CHANGED, status);
        UsbBffInventoryReevaluateAll();
        (VOID)UsbBffPolicyStorePersistCurrent();
    }
    else
    {
        UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_ERROR, status);
    }
    return status;
}

static NTSTATUS
UsbBffpRemovePolicy(VOID)
{
    NTSTATUS status = UsbBffPolicyStoreDelete();
    UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_CHANGED, STATUS_SUCCESS);
    UsbBffInventoryReevaluateAll();
    if (!NT_SUCCESS(status))
    {
        UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_ERROR, status);
    }
    return status;
}

static NTSTATUS
UsbBffpEnumDevices(
    _In_ WDFREQUEST     Request,
    _Out_ PULONG_PTR    Information
    )
{
    PUSB_BFF_ENUM_DEVICES_INPUT_V1 in;
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V1 outV1;
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 outV2;
    size_t outLen = 0;
    size_t headerSize;
    size_t entrySize;
    PUSBBFF_DEVICE_SNAPSHOT snaps = NULL;
    ULONG capacity;
    ULONG copied = 0;
    ULONG total = 0;
    ULONG generation = 0;
    ULONG i;
    ULONG version;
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

    if (in->Version != USB_BFF_STRUCTURE_VERSION_V1 &&
        in->Version != USB_BFF_STRUCTURE_VERSION_V2)
    {
        return STATUS_REVISION_MISMATCH;
    }

    version = in->Version;
    headerSize = version == USB_BFF_STRUCTURE_VERSION_V1 ?
        FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V1, Entries) :
        FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V2, Entries);
    entrySize = version == USB_BFF_STRUCTURE_VERSION_V1 ?
        sizeof(USB_BFF_DEVICE_INFO_V1) : sizeof(USB_BFF_DEVICE_INFO_V2);

    status = WdfRequestRetrieveOutputBuffer(Request, headerSize, (PVOID *)&outV1, &outLen);
    if (!NT_SUCCESS(status))
    {
        return status;      // STATUS_BUFFER_TOO_SMALL
    }
    outV2 = (PUSB_BFF_ENUM_DEVICES_OUTPUT_V2)outV1;

    // From here on "in" must not be used: it aliases "out".

    capacity = (ULONG)((outLen - headerSize) / entrySize);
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

    if (version == USB_BFF_STRUCTURE_VERSION_V1)
    {
        RtlZeroMemory(outV1, headerSize);
        outV1->HeaderSize = (ULONG)headerSize;
        outV1->Version = USB_BFF_STRUCTURE_VERSION_V1;
        outV1->TotalCount = total;
        outV1->ReturnedCount = copied;
        outV1->InventoryGeneration = generation;
        outV1->EntrySize = sizeof(USB_BFF_DEVICE_INFO_V1);
        for (i = 0; i < copied; i++)
        {
            UsbBffpToWire(&snaps[i], &outV1->Entries[i]);
        }
    }
    else
    {
        RtlZeroMemory(outV2, headerSize);
        outV2->HeaderSize = (ULONG)headerSize;
        outV2->Version = USB_BFF_STRUCTURE_VERSION_V2;
        outV2->TotalCount = total;
        outV2->ReturnedCount = copied;
        outV2->InventoryGeneration = generation;
        outV2->EntrySize = sizeof(USB_BFF_DEVICE_INFO_V2);
        for (i = 0; i < copied; i++)
        {
            UsbBffpToWireV2(&snaps[i], &outV2->Entries[i]);
        }
    }

    if (snaps != NULL)
    {
        ExFreePoolWithTag(snaps, USBBFF_TAG);
    }

    *Information = headerSize + (size_t)copied * entrySize;

    // STATUS_BUFFER_OVERFLOW is a warning: the data copied so far still reaches the caller.
    return enumStatus;
}

static volatile LONG UsbBffControlStopping;     // set while the control device is being deleted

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

    if (InterlockedCompareExchange(&UsbBffControlStopping, 0, 0) != 0)
    {
        WdfRequestComplete(Request, STATUS_DEVICE_REMOVED);
        return;
    }

    switch (IoControlCode)
    {
    case IOCTL_USB_BFF_GET_VERSION:
        status = UsbBffpGetVersion(Request, &information);
        break;

    case IOCTL_USB_BFF_ENUM_DEVICES:
        status = UsbBffpEnumDevices(Request, &information);
        break;

    case IOCTL_USB_BFF_GET_CAPABILITIES:
        status = UsbBffpGetCapabilities(Request, InputBufferLength, &information);
        break;

    case IOCTL_USB_BFF_GET_POLICY:
        status = UsbBffpGetPolicy(Request, InputBufferLength, &information);
        break;

    case IOCTL_USB_BFF_SET_POLICY:
        status = UsbBffpSetPolicy(Request);
        break;

    case IOCTL_USB_BFF_REMOVE_POLICY:
        status = UsbBffpRemovePolicy();
        break;

    case IOCTL_USB_BFF_GET_EVENTS:
        status = UsbBffEventGet(Request, &information);
        if (status == STATUS_PENDING)
        {
            return;
        }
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

static WDFWAITLOCK UsbBffControlLock;
static WDFDRIVER UsbBffControlDriver;
static WDFDEVICE UsbBffControlDevice;
static LONG UsbBffControlRefs;
static KEVENT UsbBffControlGoneEvent;   // signaled while no control device exists

_Use_decl_annotations_
NTSTATUS
UsbBffControlInitialize(
    WDFDRIVER Driver
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;

    PAGED_CODE();

    UsbBffControlDriver = Driver;
    UsbBffControlDevice = NULL;
    UsbBffControlRefs = 0;
    KeInitializeEvent(&UsbBffControlGoneEvent, NotificationEvent, TRUE);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Driver;
    return WdfWaitLockCreate(&attributes, &UsbBffControlLock);
}

_Use_decl_annotations_
VOID
UsbBffControlDeviceAcquire(
    VOID
    )
{
    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffControlLock, NULL);
    UsbBffControlRefs++;
    if (UsbBffControlDevice == NULL)
    {
        // Not fatal: the filter works without the control device. A later filter device
        // retries the creation.
        NTSTATUS status = UsbBffpControlDeviceCreate(UsbBffControlDriver, &UsbBffControlDevice);
        if (NT_SUCCESS(status))
        {
            KeClearEvent(&UsbBffControlGoneEvent);
            InterlockedExchange(&UsbBffControlStopping, 0);
        }
        else
        {
            UsbBffControlDevice = NULL;
            USBBFF_LOG(("%s: control device creation failed: %x\n", __FUNCTION__, status));
        }
    }
    if (UsbBffControlDevice != NULL)
    {
        USBBFF_LOG(("%s: refs=%ld device=%p\n", __FUNCTION__, UsbBffControlRefs, UsbBffControlDevice));
    }
    WdfWaitLockRelease(UsbBffControlLock);
}

_Use_decl_annotations_
VOID
UsbBffControlDeviceRelease(
    VOID
    )
{
    WDFDEVICE device = NULL;

    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffControlLock, NULL);
    if (--UsbBffControlRefs == 0)
    {
        device = UsbBffControlDevice;
        UsbBffControlDevice = NULL;
    }
    USBBFF_LOG(("%s: refs=%ld, deleting=%d\n", __FUNCTION__, UsbBffControlRefs, device != NULL));
    WdfWaitLockRelease(UsbBffControlLock);

    // The OS cannot unload the driver until the control device is deleted. Delete it outside
    // the lock: the cleanup callback below must not wait for it.
    if (device != NULL)
    {
        LARGE_INTEGER timeout;

        // From now on every IOCTL fails, so that clients that poll (for example a console in
        // watch mode) notice the removal and close their handles.
        InterlockedExchange(&UsbBffControlStopping, 1);

        // Pended GET_EVENTS requests are completed first, so that blocked clients close
        // their handles. The OS cannot unload the driver while the control device exists,
        // and the unload decision is taken when the last device is removed.
        UsbBffEventShutdown();
        WdfObjectDelete(device);
        USBBFF_LOG(("%s: WdfObjectDelete returned\n", __FUNCTION__));

        // Bounded wait: if a client keeps its handle open, the device is destroyed later and
        // the driver stays loaded (without devices) until then.
        timeout.QuadPart = -(3LL * 10LL * 1000LL * 1000LL);     // 3 seconds
        if (KeWaitForSingleObject(&UsbBffControlGoneEvent, Executive, KernelMode,
                                  FALSE, &timeout) == STATUS_TIMEOUT)
        {
            USBBFF_LOG(("%s: control device still referenced; driver unload is deferred\n",
                        __FUNCTION__));
        }
    }
}

_Use_decl_annotations_
static VOID
UsbBffEvtControlCleanup(
    _In_ WDFOBJECT Object
    )
{
    USBBFF_LOG(("%s: enter\n", __FUNCTION__));
    UNREFERENCED_PARAMETER(Object);

    PAGED_CODE();

    // Stops the event subsystem from touching the work item and queue that are children of
    // this device.
    UsbBffEventShutdown();
    USBBFF_LOG(("%s: leave\n", __FUNCTION__));
}

_Use_decl_annotations_
static VOID
UsbBffEvtControlDestroy(
    _In_ WDFOBJECT Object
    )
{
    UNREFERENCED_PARAMETER(Object);

    USBBFF_LOG(("%s\n", __FUNCTION__));
    KeSetEvent(&UsbBffControlGoneEvent, IO_NO_INCREMENT, FALSE);
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
UsbBffpControlDeviceCreate(
    _In_ WDFDRIVER Driver,
    _Out_ WDFDEVICE *Out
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
    WDF_IO_QUEUE_CONFIG waitQueueConfig;
    WDFDEVICE device;
    WDFQUEUE queue;
    WDFQUEUE waitQueue;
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
    deviceAttr.EvtCleanupCallback = UsbBffEvtControlCleanup;
    deviceAttr.EvtDestroyCallback = UsbBffEvtControlDestroy;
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

    WDF_IO_QUEUE_CONFIG_INIT(&waitQueueConfig, WdfIoQueueDispatchManual);
    waitQueueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &waitQueueConfig, &queueAttr, &waitQueue);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(device);
        return status;
    }

    status = UsbBffEventSetWaitQueue(waitQueue);
    if (!NT_SUCCESS(status))
    {
        WdfObjectDelete(device);
        return status;
    }

    WdfControlFinishInitializing(device);
    *Out = device;
    return STATUS_SUCCESS;

Cleanup:
    if (init != NULL)
    {
        WdfDeviceInitFree(init);
    }
    return status;
}
