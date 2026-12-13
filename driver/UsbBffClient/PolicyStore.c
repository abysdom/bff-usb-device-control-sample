/*++

Module Name:

    PolicyStore.c

Abstract:

    Persists and restores the active policy (last known good, LKG) in the driver's Parameters
    registry key.

    Failure policy: nothing in this file may make the driver fail to load or break the filter.
    Every failure is recorded (LkgLastStatus) and reported once as a POLICY_ERROR event.

    Locking: persist lock -> policy lock (taken inside the Policy.c helpers).

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

extern ULONG NTAPI RtlComputeCrc32(
    _In_       ULONG       dwInitial,
    _In_ const UCHAR       *pData,
    _In_       INT         iLen
);

#define USBBFF_LKG_MAGIC            'GKLU'
#define USBBFF_LKG_FORMAT_VERSION   1

// CRC detects corruption, not tampering.
typedef struct _USBBFF_LKG_HEADER
{
    ULONG Magic;
    ULONG FormatVersion;
    ULONG PolicySize;
    ULONG Crc32;
} USBBFF_LKG_HEADER;

static WDFWAITLOCK UsbBffPolicyStorePersistLock;
static WDFKEY UsbBffPolicyStoreKey;

// Records a load failure and reports it once.
static VOID
UsbBffpReportLoadFailure(
    _In_ NTSTATUS Status
    )
{
    UsbBffPolicySetLkgPresent(0);
    UsbBffPolicySetLkgPersisted(0);
    UsbBffPolicySetLkgStatus(Status);
    UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_ERROR, Status);
}

// Records a persist failure and reports it once. The LKG value is not assumed to match the
// installed policy any more.
static VOID
UsbBffpReportPersistFailure(
    _In_ NTSTATUS Status
    )
{
    UsbBffPolicySetLkgPersisted(0);
    UsbBffPolicySetLkgStatus(Status);
    UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_ERROR, Status);
}

// The registry flushes lazily; without this a reboot right after SET_POLICY could lose the
// value and reopen the no-policy window.
static NTSTATUS
UsbBffpFlushKey(
    VOID
    )
{
    if (UsbBffPolicyStoreKey == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return ZwFlushKey(WdfRegistryWdmGetHandle(UsbBffPolicyStoreKey));
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicyStoreInitialize(
    WDFDRIVER Driver
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    PAGED_CODE();

    UsbBffPolicyStorePersistLock = NULL;
    UsbBffPolicyStoreKey = NULL;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Driver;
    status = WdfWaitLockCreate(&attributes, &UsbBffPolicyStorePersistLock);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = WdfDriverOpenParametersRegistryKey(
        Driver,
        KEY_READ | KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &UsbBffPolicyStoreKey);
    if (!NT_SUCCESS(status))
    {
        // Not fatal: Load and Persist report the missing key through their own failure paths.
        UsbBffPolicyStoreKey = NULL;
        USBBFF_LOG(("%s: cannot open the Parameters key: %x\n", __FUNCTION__, status));
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicyStoreLoad(VOID)
{
    DECLARE_CONST_UNICODE_STRING(lkgName, L"LastKnownGoodPolicy");
    PVOID stored = NULL;
    ULONG storedSize = 0;
    ULONG queriedSize = 0;
    ULONG valueType = 0;
    NTSTATUS status;

    PAGED_CODE();

    if (!UsbBffEnableLkg)
    {
        // Disabled by the administrator: reported so that a service can see why no policy is
        // in place after boot.
        UsbBffpReportLoadFailure(STATUS_NOT_SUPPORTED);
        return STATUS_SUCCESS;
    }

    if (UsbBffPolicyStoreKey == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
        UsbBffpReportLoadFailure(status);
        return status;
    }

    // Size query. Depending on the framework path the "too small" result is reported as either
    // status code; both carry the required size in queriedSize.
    status = WdfRegistryQueryValue(
        UsbBffPolicyStoreKey, &lkgName, 0, NULL, &queriedSize, &valueType);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
    {
        UsbBffPolicySetLkgPresent(0);
        UsbBffPolicySetLkgPersisted(0);
        UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    if ((status != STATUS_BUFFER_TOO_SMALL && status != STATUS_BUFFER_OVERFLOW) ||
        queriedSize < sizeof(USBBFF_LKG_HEADER) ||
        queriedSize > sizeof(USBBFF_LKG_HEADER) + USB_BFF_MAX_POLICY_SIZE)
    {
        status = STATUS_REVISION_MISMATCH;
        UsbBffpReportLoadFailure(status);
        return status;
    }

    stored = UsbBffAllocPagedZero(queriedSize);
    if (stored == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
        UsbBffpReportLoadFailure(status);
        return status;
    }

    storedSize = queriedSize;
    valueType = 0;
    status = WdfRegistryQueryValue(
        UsbBffPolicyStoreKey, &lkgName, storedSize, stored, &storedSize, &valueType);
    if (NT_SUCCESS(status) && valueType != REG_BINARY)
    {
        status = STATUS_REVISION_MISMATCH;
    }

    if (NT_SUCCESS(status))
    {
        USBBFF_LKG_HEADER *header = (USBBFF_LKG_HEADER *)stored;
        PVOID policyBlob = (PUCHAR)stored + sizeof(*header);

        if (storedSize < sizeof(*header) ||
            header->Magic != USBBFF_LKG_MAGIC ||
            header->FormatVersion != USBBFF_LKG_FORMAT_VERSION ||
            header->PolicySize > USB_BFF_MAX_POLICY_SIZE ||
            header->PolicySize != storedSize - sizeof(*header))
        {
            status = STATUS_REVISION_MISMATCH;
        }
        else if (RtlComputeCrc32(0, policyBlob, header->PolicySize) != header->Crc32)
        {
            status = STATUS_REVISION_MISMATCH;
        }
        else
        {
            // The same checks as SET_POLICY (SetEx validates again; it is cheap).
            status = UsbBffPolicyValidate(policyBlob, header->PolicySize);
            if (NT_SUCCESS(status))
            {
                status = UsbBffPolicySetEx(
                    policyBlob, header->PolicySize, USB_BFF_POLICY_SOURCE_LKG);
            }
        }
    }

    ExFreePoolWithTag(stored, USBBFF_TAG);

    if (NT_SUCCESS(status))
    {
        UsbBffPolicySetLkgPresent(1);
        UsbBffPolicySetLkgPersisted(1);
        UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
        UsbBffEventPostPolicy(USB_BFF_EVENT_POLICY_CHANGED, STATUS_SUCCESS);
    }
    else
    {
        UsbBffpReportLoadFailure(status);
    }

    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicyStorePersistCurrent(VOID)
{
    DECLARE_CONST_UNICODE_STRING(lkgName, L"LastKnownGoodPolicy");
    PVOID copy = NULL;
    ULONG length = 0;
    ULONG generation = 0;
    PVOID stored = NULL;
    ULONG storedSize;
    NTSTATUS status;

    PAGED_CODE();

    if (!UsbBffEnableLkg)
    {
        // Documented behaviour: with EnableLkg = 0 the stored value is neither written nor
        // removed.
        UsbBffPolicySetLkgPersisted(0);
        UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    WdfWaitLockAcquire(UsbBffPolicyStorePersistLock, NULL);

    status = UsbBffPolicyCopyCurrent(&copy, &length, &generation);
    if (!NT_SUCCESS(status))
    {
        UsbBffpReportPersistFailure(status);
        WdfWaitLockRelease(UsbBffPolicyStorePersistLock);
        return status;
    }

    if (copy == NULL)
    {
        // The policy was removed after SET_POLICY: keep the LKG consistent with it.
        if (UsbBffPolicyStoreKey == NULL)
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
        else
        {
            status = WdfRegistryRemoveValue(UsbBffPolicyStoreKey, &lkgName);
            if (status == STATUS_OBJECT_NAME_NOT_FOUND)
            {
                status = STATUS_SUCCESS;
            }
            if (NT_SUCCESS(status))
            {
                status = UsbBffpFlushKey();
            }
        }

        if (NT_SUCCESS(status))
        {
            UsbBffPolicySetLkgPresent(0);
            UsbBffPolicySetLkgPersisted(0);
            UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
        }
        else
        {
            UsbBffpReportPersistFailure(status);
        }
        WdfWaitLockRelease(UsbBffPolicyStorePersistLock);
        return status;
    }

    storedSize = sizeof(USBBFF_LKG_HEADER) + length;
    stored = UsbBffAllocPagedZero(storedSize);
    if (stored == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
        ExFreePoolWithTag(copy, USBBFF_TAG);
        UsbBffpReportPersistFailure(status);
        WdfWaitLockRelease(UsbBffPolicyStorePersistLock);
        return status;
    }

    {
        USBBFF_LKG_HEADER *header = (USBBFF_LKG_HEADER *)stored;
        header->Magic = USBBFF_LKG_MAGIC;
        header->FormatVersion = USBBFF_LKG_FORMAT_VERSION;
        header->PolicySize = length;
        header->Crc32 = RtlComputeCrc32(0, copy, length);
        RtlCopyMemory((PUCHAR)stored + sizeof(*header), copy, length);
    }
    ExFreePoolWithTag(copy, USBBFF_TAG);

    if (UsbBffPolicyStoreKey == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    else
    {
        status = WdfRegistryAssignValue(
            UsbBffPolicyStoreKey, &lkgName, REG_BINARY, storedSize, stored);
        if (NT_SUCCESS(status))
        {
            // A value that is written but not flushed is not durable yet.
            status = UsbBffpFlushKey();
        }
    }
    ExFreePoolWithTag(stored, USBBFF_TAG);

    if (NT_SUCCESS(status))
    {
        UsbBffPolicySetLkgPresent(1);
        // Only if the policy that was written is still the installed one.
        UsbBffPolicySetLkgPersistedIfGeneration(generation, 1);
        UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
    }
    else
    {
        UsbBffpReportPersistFailure(status);
    }

    WdfWaitLockRelease(UsbBffPolicyStorePersistLock);
    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicyStoreDelete(VOID)
{
    DECLARE_CONST_UNICODE_STRING(lkgName, L"LastKnownGoodPolicy");
    NTSTATUS status;

    PAGED_CODE();

    WdfWaitLockAcquire(UsbBffPolicyStorePersistLock, NULL);

    // In-memory policy first, then the stored value (M3-Design section 4.2).
    UsbBffPolicyRemove();

    if (UsbBffPolicyStoreKey == NULL)
    {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    else
    {
        status = WdfRegistryRemoveValue(UsbBffPolicyStoreKey, &lkgName);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        {
            status = STATUS_SUCCESS;
        }
        if (NT_SUCCESS(status))
        {
            status = UsbBffpFlushKey();
        }
    }

    if (NT_SUCCESS(status))
    {
        UsbBffPolicySetLkgPresent(0);
        UsbBffPolicySetLkgPersisted(0);
        UsbBffPolicySetLkgStatus(STATUS_SUCCESS);
    }
    else
    {
        // The stored value may still exist and would come back after a reboot. The caller
        // reports the error event.
        UsbBffPolicySetLkgPresent(1);
        UsbBffPolicySetLkgPersisted(0);
        UsbBffPolicySetLkgStatus(status);
    }

    WdfWaitLockRelease(UsbBffPolicyStorePersistLock);
    return status;
}
