/*++

Module Name:

    Enforcement.c

Abstract:

    PnP-level enforcement for the USB BFF client (M2).

      - IRP_MN_QUERY_CAPABILITIES:   start-time block (HardwareDisabled + NoDisplayInUI).
      - IRP_MN_QUERY_PNP_DEVICE_STATE: optional Disable/Failed revoke flags.
      - IRP_MN_QUERY_/CANCEL_REMOVE_DEVICE: Revoked <-> RevokeRequested bookkeeping.
      - IOCTL_INTERNAL_USB_CYCLE_PORT: default revoke path, sent asynchronously while a
        BFF remove-lock reference (taken in Inventory.c) keeps the child device alive.

    The policy decision itself is made in Policy.c; this file only turns a decision into the
    PnP-defined response. The client never deletes, hides or removes a PDO on its own.

Environment:

    Kernel mode, PASSIVE_LEVEL (the cycle-port completion routine may run at DISPATCH_LEVEL
    and only uses non-blocking calls).

--*/

#include "UsbBffClient.h"
#include "..\..\shared\UsbBffProtocol.h"

static IO_COMPLETION_ROUTINE UsbBffpCyclePortCompletion;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, UsbBffPnpQueryCapabilities)
#pragma alloc_text(PAGE, UsbBffPnpQueryPnpDeviceState)
#pragma alloc_text(PAGE, UsbBffPnpQueryRemoveDevice)
#pragma alloc_text(PAGE, UsbBffPnpCancelRemoveDevice)
#pragma alloc_text(PAGE, UsbBffEnforcementReevaluateAll)
#pragma alloc_text(PAGE, UsbBffEnforcementReevaluateByPdo)
#pragma alloc_text(PAGE, UsbBffEnforcementSendCycleTargets)
#endif

_Use_decl_annotations_
NTSTATUS
UsbBffPnpQueryCapabilities(
    BFFDEVICE BffDevice,
    PIRP Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_CAPABILITIES capabilities = stack->Parameters.DeviceCapabilities.Capabilities;
    USBBFF_POLICY_RESULT result;
    NTSTATUS status;

    PAGED_CODE();

    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }
    else if (NT_SUCCESS(Irp->IoStatus.Status) &&
             ctx != NULL &&
             capabilities != NULL &&
             capabilities->Size >= sizeof(DEVICE_CAPABILITIES))
    {
        UsbBffInventoryEvaluateContext(ctx, &result);

        if (result.Decision == UsbBffDecisionBlock && result.Enforced)
        {
            capabilities->HardwareDisabled = TRUE;
            if (result.HideBlockedDevices)
            {
                capabilities->NoDisplayInUI = TRUE;
            }
            // A running device is revoked by the revoke path; do not hide that state.
            if (ctx->State != UsbBffStateStarted)
            {
                InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementHwDisabled);
            }
        }
        else
        {
            InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementNotEnforced);
            // The stack is being built again without the flags, so nothing is left to restart.
        }
        InterlockedExchange(&ctx->RestartRequired, FALSE);
    }

    status = Irp->IoStatus.Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static BOOLEAN
UsbBffpIsEnforcedBlock(
    _In_ PUSBBFF_DEVICE_CONTEXT Ctx
    )
{
    return InterlockedCompareExchange(&Ctx->Decision, 0, 0) == UsbBffDecisionBlock &&
           InterlockedCompareExchange(&Ctx->PolicyEnforced, 0, 0) != 0;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpQueryPnpDeviceState(
    BFFDEVICE BffDevice,
    PIRP Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    NTSTATUS status;
    PNP_DEVICE_STATE flags;

    PAGED_CODE();

    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }

    status = Irp->IoStatus.Status;

    // STATUS_NOT_SUPPORTED means "the lower drivers report no flags", which is a valid
    // starting point; any other failure is passed through untouched.
    if (NT_SUCCESS(status) || status == STATUS_NOT_SUPPORTED)
    {
        // Only the Disable/Failed revoke modes use this query. In CyclePort mode (default)
        // the device is revoked by re-enumeration; reporting DISABLED here would race
        // with the port cycle that is already in flight.
        if (ctx != NULL &&
            UsbBffpIsEnforcedBlock(ctx) &&
            InterlockedCompareExchange(&ctx->RevokeMode, 0, 0) != USB_BFF_REVOKE_CYCLE_PORT)
        {
            flags = NT_SUCCESS(status) ? (PNP_DEVICE_STATE)Irp->IoStatus.Information : 0;

            if (InterlockedCompareExchange(&ctx->RevokeMode, 0, 0) == USB_BFF_REVOKE_FAILED)
            {
                flags |= PNP_DEVICE_FAILED;
            }
            else
            {
                flags |= PNP_DEVICE_DISABLED;
            }

            if (InterlockedCompareExchange(&ctx->HideBlockedDevices, 0, 0))
            {
                flags |= PNP_DEVICE_DONT_DISPLAY_IN_UI;
            }

            Irp->IoStatus.Information = flags;
            Irp->IoStatus.Status = STATUS_SUCCESS;
            status = STATUS_SUCCESS;
        }
    }

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpQueryRemoveDevice(
    BFFDEVICE BffDevice,
    PIRP Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    NTSTATUS status;

    PAGED_CODE();

    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }

    status = Irp->IoStatus.Status;

    // REMOVE_DEVICE is consumed inside BFF and never reaches the client. A successful
    // query is the last observable step before the Disable/Failed stack is torn down.
    if (NT_SUCCESS(status) && ctx != NULL && UsbBffpIsEnforcedBlock(ctx))
    {
        (VOID)InterlockedCompareExchange(&ctx->Enforcement,
                                         UsbBffEnforcementRevoked,
                                         UsbBffEnforcementRevokeRequested);
    }

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPnpCancelRemoveDevice(
    BFFDEVICE BffDevice,
    PIRP Irp
    )
{
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(BffDevice);
    NTSTATUS status;

    PAGED_CODE();

    if (!IoForwardIrpSynchronously(BffDeviceWdmGetAttachedDevice(BffDevice), Irp))
    {
        Irp->IoStatus.Status = STATUS_NO_SUCH_DEVICE;
    }

    status = Irp->IoStatus.Status;

    if (ctx != NULL &&
        ctx->State != UsbBffStateRemoved &&
        UsbBffpIsEnforcedBlock(ctx))
    {
        (VOID)InterlockedCompareExchange(&ctx->Enforcement,
                                         UsbBffEnforcementRevokeRequested,
                                         UsbBffEnforcementRevoked);
    }

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

_Use_decl_annotations_
static NTSTATUS
UsbBffpCyclePortCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp,
    _In_ PVOID Context
    )
{
    BFFDEVICE bffDevice = (BFFDEVICE)Context;
    PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(bffDevice);

    UNREFERENCED_PARAMETER(DeviceObject);

    if (ctx != NULL && !NT_SUCCESS(Irp->IoStatus.Status))
    {
        // Only a request that is still pending may be reported as failed. Never overwrite
        // Revoked, which SURPRISE_REMOVAL sets once the hub has re-enumerated the device.
        (VOID)InterlockedCompareExchange(&ctx->Enforcement,
                                         UsbBffEnforcementCycleFailed,
                                         UsbBffEnforcementCyclePending);
        USBBFF_LOG(("%s: cycle-port IOCTL failed for PDO %p: %x\n",
                    __FUNCTION__, ctx->PhysicalDeviceObject, Irp->IoStatus.Status));
    }

    BffDeviceWdmReleaseRemoveLock(bffDevice, Irp);
    IoFreeIrp(Irp);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

_Use_decl_annotations_
VOID
UsbBffEnforcementSendCycleTargets(
    PUSBBFF_CYCLE_TARGET Targets,
    ULONG TargetCount
    )
{
    ULONG i;

    PAGED_CODE();

    for (i = 0; i < TargetCount; i++)
    {
        if (!Targets[i].CyclePort)
        {
            IoInvalidateDeviceState(Targets[i].Pdo);
            ObDereferenceObject(Targets[i].Pdo);
            continue;
        }

        {
            PDEVICE_OBJECT target = BffDeviceWdmGetAttachedDevice(Targets[i].BffDevice);
            PIO_STACK_LOCATION next;
            PIRP irp = Targets[i].Irp;

            if (target == NULL)
            {
                PUSBBFF_DEVICE_CONTEXT ctx = UsbBffGetDeviceContext(Targets[i].BffDevice);
                if (ctx != NULL)
                {
                    InterlockedExchange(&ctx->Enforcement, UsbBffEnforcementCycleFailed);
                    USBBFF_LOG(("%s: attached target disappeared for BFF device %p\n",
                                __FUNCTION__, Targets[i].BffDevice));
                }
                BffDeviceWdmReleaseRemoveLock(Targets[i].BffDevice, irp);
                IoFreeIrp(irp);
                continue;
            }

            irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
            irp->IoStatus.Information = 0;
            next = IoGetNextIrpStackLocation(irp);
            next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
            next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_CYCLE_PORT;
            IoSetCompletionRoutine(irp,
                                   UsbBffpCyclePortCompletion,
                                   Targets[i].BffDevice,
                                   TRUE,
                                   TRUE,
                                   TRUE);
            IoCallDriver(target, irp);
        }
    }

    if (Targets != NULL)
    {
        ExFreePoolWithTag(Targets, USBBFF_TAG);
    }
}

_Use_decl_annotations_
VOID
UsbBffEnforcementReevaluateAll(
    VOID
    )
{
    PUSBBFF_CYCLE_TARGET targets;
    ULONG targetCount;
    NTSTATUS status;

    PAGED_CODE();
    status = UsbBffInventoryCollectCycleTargets(NULL, &targets, &targetCount);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: failed to collect revoke targets: %x\n", __FUNCTION__, status));
        return;
    }

    UsbBffEnforcementSendCycleTargets(targets, targetCount);
}

_Use_decl_annotations_
VOID
UsbBffEnforcementReevaluateByPdo(
    PDEVICE_OBJECT Pdo
    )
{
    PUSBBFF_CYCLE_TARGET targets;
    ULONG targetCount;
    NTSTATUS status;

    PAGED_CODE();
    status = UsbBffInventoryCollectCycleTargets(Pdo, &targets, &targetCount);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: failed to collect revoke target for PDO %p: %x\n",
                    __FUNCTION__, Pdo, status));
        return;
    }

    if (targetCount == 0)
    {
        USBBFF_LOG(("%s: no cycle target for PDO %p\n", __FUNCTION__, Pdo));
    }

    UsbBffEnforcementSendCycleTargets(targets, targetCount);
}
