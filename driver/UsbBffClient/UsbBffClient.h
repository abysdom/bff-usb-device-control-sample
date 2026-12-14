/*++

Module Name:

    UsbBffClient.h

Abstract:

    Shared types, constants and prototypes for the USB BFF client driver (M1: Discovery).

Notes:

    - All types are prefixed with USBBFF_ to avoid collisions with names already
      defined by the WDK USB headers (for example USB_DEVICE_STATE).
    - Include order matters: usbspec.h / usbdi.h must precede usbioctl.h / usbbusif.h.
      Verify this on the first build against WDK 10.0.26100.
    - "bff.h" is resolved through the project include path (BFF is a git submodule).

--*/

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <usbspec.h>
#include <usbdi.h>
#include <usbioctl.h>
#include <usbbusif.h>
#include "../../bus-filter-framework/bff/bff.h"

EXTERN_C_START

#define USBBFF_TAG                  'cBsU'
#define USBBFF_MAX_STRING           128
#define USBBFF_MAX_IFACES           32
#define USBBFF_MAX_CFG_DESC         4096    // upper bound accepted for wTotalLength

#ifndef NTDDI_WIN10_VB
#define NTDDI_WIN10_VB 0x0A000008           // Windows 10, version 2004
#endif

// Zero-initialised paged pool allocation that works for both pool APIs.
// Memory handed to the PnP manager (for example the IRP_MN_QUERY_ID result) must be paged pool.
static __forceinline PVOID
UsbBffAllocPagedZero(
    _In_ SIZE_T Size
    )
{
    PVOID p;

#if NTDDI_VERSION >= NTDDI_WIN10_VB
    p = ExAllocatePool2(POOL_FLAG_PAGED, Size, USBBFF_TAG);
#else
    p = ExAllocatePoolWithTag(PagedPool, Size, USBBFF_TAG);
    if (p != NULL)
    {
        RtlZeroMemory(p, Size);
    }
#endif

    return p;
}

// Temporary logging hook. Replace with WPP TraceEvents once Trace.h is wired in.
// Usage: USBBFF_LOG(("%s: status %x\n", __FUNCTION__, status));
#define USBBFF_LOG(Args)            KdPrint(Args)

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

typedef enum _USBBFF_NODE_KIND
{
    UsbBffNodeUnknown = 0,
    UsbBffNodeRootHub,      // reserved: never assigned (the filter is not installed on host controllers)
    UsbBffNodeHub,          // external hub (device class 09)
    UsbBffNodeDevice        // any other USB device
} USBBFF_NODE_KIND;

typedef enum _USBBFF_CATEGORY
{
    UsbBffCategoryUnknown = 0,
    UsbBffCategoryMassStorage,
    UsbBffCategoryHid,
    UsbBffCategoryAudio,
    UsbBffCategoryNetwork,
    UsbBffCategoryComposite,
    UsbBffCategoryOther,
    UsbBffCategoryMax
} USBBFF_CATEGORY;

// Bit mask helper used for USBBFF_CLASSIFICATION::InterfaceCategoryMask.
#define USBBFF_CAT_MASK(c)          (1UL << (c))

// Lifecycle states; policy state is tracked by Decision/Enforcement/RestartRequired.
typedef enum _USBBFF_STATE
{
    UsbBffStateDiscovered = 0,
    UsbBffStateIdentityPending,
    UsbBffStateIdentityReady,
    UsbBffStateStarted,
    UsbBffStateRemoved
} USBBFF_STATE;

typedef enum _USBBFF_DECISION
{
    UsbBffDecisionNone = 0,
    UsbBffDecisionAllow,
    UsbBffDecisionAudit,
    UsbBffDecisionBlock
} USBBFF_DECISION;

typedef enum _USBBFF_REASON
{
    UsbBffReasonNone = 0,
    UsbBffReasonRule,
    UsbBffReasonDefault,
    UsbBffReasonNoPolicy,
    UsbBffReasonProtected,
    UsbBffReasonIdentityUnavailable,
    UsbBffReasonAuditOnly,
    UsbBffReasonEnforcementOff
} USBBFF_REASON;

typedef enum _USBBFF_ENFORCEMENT
{
    UsbBffEnforcementNotEvaluated = 0,
    UsbBffEnforcementNotEnforced,
    UsbBffEnforcementHwDisabled,
    UsbBffEnforcementRevokeRequested,
    UsbBffEnforcementRevoked,
    UsbBffEnforcementCallbackFailed,
    UsbBffEnforcementCyclePending,
    UsbBffEnforcementCycleFailed
} USBBFF_ENFORCEMENT;

// IdentityFlags bits: which sources contributed to the identity.
#define USBBFF_ID_SRC_HUB_CONFIG_INFO       0x00000001  // Path A: IOCTL_INTERNAL_USB_GET_DEVICE_CONFIG_INFO
#define USBBFF_ID_SRC_DESCRIPTORS           0x00000002  // Path B: USBC_START_DEVICE_CALLBACK delivered the descriptors
#define USBBFF_ID_SRC_DEVICE_PROPERTIES     0x00000004  // instance id / container id / location properties
#define USBBFF_ID_DESCRIPTORS_UNAVAILABLE   0x00000008  // composite, but nobody called our callback in time

// ---------------------------------------------------------------------------
// Identity / classification records
// ---------------------------------------------------------------------------

typedef struct _USBBFF_INTERFACE_INFO
{
    UCHAR InterfaceNumber;
    UCHAR FirstInterface;       // IAD bFirstInterface, or InterfaceNumber when no IAD covers it
    UCHAR Class;
    UCHAR SubClass;
    UCHAR Protocol;
    UCHAR Category;             // USBBFF_CATEGORY
} USBBFF_INTERFACE_INFO;

// "What is it" (spec section 10.1)
typedef struct _USBBFF_DEVICE_IDENTITY
{
    USHORT  VID;
    USHORT  PID;
    USHORT  BcdDevice;
    BOOLEAN HasSerial;                          // FALSE when the instance id is hub-generated
    WCHAR   Serial[USBBFF_MAX_STRING];
    WCHAR   InstanceId[USBBFF_MAX_STRING];
    WCHAR   Description[USBBFF_MAX_STRING];     // HUB_DEVICE_CONFIG_INFO.DeviceDescription
    GUID    ContainerId;
    UCHAR   iManufacturer;                      // string indexes only; strings need URBs (out of M1)
    UCHAR   iProduct;
    UCHAR   iSerialNumber;
} USBBFF_DEVICE_IDENTITY;

// "Where is it connected" (spec section 10.2)
typedef struct _USBBFF_CONNECTION_IDENTITY
{
    WCHAR LocationInfo[USBBFF_MAX_STRING];      // e.g. "Port_#0003.Hub_#0001"
    ULONG PortNumber;                           // DevicePropertyAddress
    WCHAR LocationPath[USBBFF_MAX_STRING];      // reserved; not populated by M1
} USBBFF_CONNECTION_IDENTITY;

// "What kind is it" (spec section 10.3)
typedef struct _USBBFF_CLASSIFICATION
{
    USBBFF_CATEGORY Category;                   // whole-device category
    UCHAR           DeviceClass;
    UCHAR           DeviceSubClass;
    UCHAR           DeviceProtocol;
    BOOLEAN         IsComposite;
    ULONG           InterfaceCategoryMask;      // OR of USBBFF_CAT_MASK() over all interfaces
    ULONG           InterfaceCount;             // number of valid entries in Interfaces[]
    USBBFF_INTERFACE_INFO Interfaces[USBBFF_MAX_IFACES];
} USBBFF_CLASSIFICATION;

// ---------------------------------------------------------------------------
// Per-child context (allocated on the BFFDEVICE object in BFF_DEVICE_ADD)
// ---------------------------------------------------------------------------

typedef struct _USBBFF_DEVICE_CONTEXT
{
    BFFDEVICE                   BffDevice;
    PDEVICE_OBJECT              PhysicalDeviceObject;
    LIST_ENTRY                  ListEntry;          // inventory linkage
    volatile LONG               State;              // USBBFF_STATE, use Interlocked*
    USBBFF_NODE_KIND            NodeKind;
    ULONG                       IdentityFlags;      // USBBFF_ID_*
    ULONG                       Generation;         // inventory generation of the last change
    ULONGLONG                   StartTime100ns;     // KeQueryInterruptTime() when START_DEVICE succeeded
    volatile LONG               Decision;            // USBBFF_DECISION
    volatile LONG               Enforcement;         // USBBFF_ENFORCEMENT
    volatile LONG               PolicyEnforced;
    volatile LONG               RestartRequired;
    volatile LONG               LastEventKey;
    volatile LONG               RemovedEventSent;
    ULONG                       Reason;
    ULONG                       ReasonCode;
    GUID                        PolicyId;
    ULONG                       PolicyVersion;
    ULONG                       RuleIndex;
    volatile LONG               RevokeMode;
    volatile LONG               HideBlockedDevices;
    volatile LONG               CompositeBlockAction;
    ULONGLONG                   DecisionTime100ns;

    USBBFF_DEVICE_IDENTITY      Identity;
    USBBFF_CONNECTION_IDENTITY  Connection;
    USBBFF_CLASSIFICATION       Classification;

    // Outstanding InterfaceReference calls on the composite configuration interface (diagnostic).
    volatile LONG               IfaceRefs;
} USBBFF_DEVICE_CONTEXT, *PUSBBFF_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USBBFF_DEVICE_CONTEXT, UsbBffGetDeviceContext)

// ---------------------------------------------------------------------------
// UsbClassification.c -- pure parsing, no I/O, no allocation
// ---------------------------------------------------------------------------

BOOLEAN
UsbBffStringStartsWithCI(
    _In_reads_(Len) const WCHAR *S,
    _In_ ULONG                   Len,
    _In_ const WCHAR            *Prefix
    );

// Iterates a REG_MULTI_SZ buffer. Returns FALSE at the terminating empty string or at the end of
// the buffer. *Cursor must be initialised to 0 by the caller.
BOOLEAN
UsbBffNextMultiSz(
    _In_reads_(TotalChars) const WCHAR *Base,
    _In_ ULONG                          TotalChars,
    _Inout_ PULONG                      Cursor,
    _Out_ const WCHAR                 **Str,
    _Out_ PULONG                        Len
    );

// Parses "USB\VID_xxxx&PID_xxxx[&REV_xxxx]".
BOOLEAN
UsbBffParseHardwareId(
    _In_reads_(Len) const WCHAR *Id,
    _In_ ULONG                   Len,
    _Out_ PUSHORT                Vid,
    _Out_ PUSHORT                Pid,
    _Out_ PUSHORT                Rev,
    _Out_ PBOOLEAN               HasRev
    );

USBBFF_CATEGORY
UsbBffCategoryFromClass(
    _In_ UCHAR Class,
    _In_ UCHAR SubClass,
    _In_ UCHAR Protocol
    );

// Classification from the device's compatible id list (multi-sz).
// Returns TRUE if anything useful was recognised.
BOOLEAN
UsbBffClassifyFromIds(
    _In_reads_(TotalChars) const WCHAR *CompatibleIds,
    _In_ ULONG                          TotalChars,
    _Out_ USBBFF_CLASSIFICATION        *Out
    );

// Classification from raw descriptors (composite path). Never keeps the descriptor pointers.
// Returns FALSE if the descriptors are malformed.
BOOLEAN
UsbBffClassifyFromDescriptors(
    _In_ const USB_DEVICE_DESCRIPTOR        *DeviceDescriptor,
    _In_ const USB_CONFIGURATION_DESCRIPTOR *ConfigurationDescriptor,
    _Out_ USBBFF_CLASSIFICATION             *Out
    );

// ---------------------------------------------------------------------------
// UsbIdentity.c
// ---------------------------------------------------------------------------

// Path A. Must be called before the context is published to the inventory (no locking here).
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffIdentityQueryHubConfigInfo(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// Instance id, serial, container id, location and port. Obtained with PnP queries sent down the
// child stack, because the PDO has no devnode yet when BFF_DEVICE_ADD runs. Same locking rule
// as above.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffIdentityQueryConnection(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// ---------------------------------------------------------------------------
// Inventory.c -- client-owned child list
// ---------------------------------------------------------------------------

// Value copy of one inventory entry. Never exposes live context pointers.
typedef struct _USBBFF_DEVICE_SNAPSHOT
{
    USBBFF_NODE_KIND            NodeKind;
    USBBFF_STATE                State;              // stored lifecycle state
    ULONG                       IdentityFlags;      // may include USBBFF_ID_DESCRIPTORS_UNAVAILABLE
    BOOLEAN                     IdentityComplete;   // see UsbBffInventorySnapshot()
    ULONG                       Generation;
    USBBFF_DEVICE_IDENTITY      Identity;
    USBBFF_CONNECTION_IDENTITY  Connection;
    USBBFF_CLASSIFICATION       Classification;
    USBBFF_DECISION             Decision;
    USBBFF_ENFORCEMENT          Enforcement;
    BOOLEAN                     RestartRequired;
    ULONG                       Reason;
    ULONG                       ReasonCode;
    GUID                        PolicyId;
    ULONG                       PolicyVersion;
    ULONG                       RuleIndex;
    ULONGLONG                   DecisionTime100ns;
} USBBFF_DEVICE_SNAPSHOT, *PUSBBFF_DEVICE_SNAPSHOT;

typedef struct _USBBFF_POLICY_RESULT
{
    USBBFF_DECISION Decision;
    USBBFF_REASON Reason;
    ULONG ReasonCode;
    ULONG RuleIndex;
    BOOLEAN Enforced;
    BOOLEAN HideBlockedDevices;
    ULONG RevokeMode;
    ULONG CompositeBlockAction;
    GUID PolicyId;
    ULONG PolicyVersion;
} USBBFF_POLICY_RESULT, *PUSBBFF_POLICY_RESULT;

typedef struct _USBBFF_CYCLE_TARGET
{
    BFFDEVICE BffDevice;
    PIRP Irp;
    PDEVICE_OBJECT Pdo;
    BOOLEAN CyclePort;
} USBBFF_CYCLE_TARGET, *PUSBBFF_CYCLE_TARGET;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffInventoryInitialize(
    _In_ WDFDRIVER Driver
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffIdentityCacheLookup(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// Lock order: the BFF parent lock (held around BFF_DEVICE_REMOVE) is always taken BEFORE the
// inventory lock. Never call a BFF API that takes the parent lock while holding the inventory lock.
_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffInventoryInsert(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// Safe to call for a context that was never inserted.
_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffInventoryRemove(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// Applies interface-level descriptor data to the entry that owns this PDO and updates the
// identity cache. Returns FALSE if no entry has this PDO.
_IRQL_requires_(PASSIVE_LEVEL)
BOOLEAN
UsbBffInventoryApplyDescriptorsByPdo(
    _In_ PDEVICE_OBJECT                  Pdo,
    _In_ const USB_DEVICE_DESCRIPTOR    *DeviceDescriptor,
    _In_ const USBBFF_CLASSIFICATION    *Classification
    );

// Called when IRP_MN_START_DEVICE has completed successfully. Records the start time used by the
// lazy identity timeout and moves the device to Started (unless it is already Removed).
_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffInventoryMarkStarted(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

// Copies up to Capacity entries. *Total is the number of entries in the inventory.
// Returns STATUS_BUFFER_OVERFLOW when Capacity < *Total (the first Capacity entries are still copied).
//
// IdentityComplete is computed here, lazily, from the stored state:
//   - non-composite device                     -> TRUE
//   - composite with descriptors received      -> TRUE
//   - composite, started, no descriptors for more than 10 seconds
//                                              -> TRUE, and USBBFF_ID_DESCRIPTORS_UNAVAILABLE is set
//   - otherwise                                -> FALSE
// The stored state and flags are never modified by this routine.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffInventorySnapshot(
    _Out_writes_to_opt_(Capacity, *Copied) PUSBBFF_DEVICE_SNAPSHOT Out,
    _In_ ULONG                  Capacity,
    _Out_ PULONG                Copied,
    _Out_ PULONG                Total,
    _Out_ PULONG                Generation
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffInventoryEvaluateContext(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx,
    _Out_opt_ PUSBBFF_POLICY_RESULT Result
    );

_IRQL_requires_(PASSIVE_LEVEL)
BOOLEAN
UsbBffInventoryEvaluateByPdo(
    _In_ PDEVICE_OBJECT Pdo,
    _Out_ PULONG CompositeBlockAction,
    _Out_ PULONG RevokeMode
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffInventoryReevaluateAll(
    VOID
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffInventoryCollectCycleTargets(
    _In_opt_ PDEVICE_OBJECT TargetPdo,
    _Outptr_result_buffer_maybenull_(*TargetCount) PUSBBFF_CYCLE_TARGET *Targets,
    _Out_ PULONG TargetCount
    );

VOID
UsbBffEnforcementSendCycleTargets(
    _In_reads_(TargetCount) PUSBBFF_CYCLE_TARGET Targets,
    _In_ ULONG TargetCount
    );

// ---------------------------------------------------------------------------
// Device.c
// ---------------------------------------------------------------------------

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffCreateDevice(
    _Inout_ PWDFDEVICE_INIT DeviceInit
    );

BFF_DEVICE_ADD    UsbBffDeviceAdd;
BFF_DEVICE_REMOVE UsbBffDeviceRemove;

// ---------------------------------------------------------------------------
// Policy.c
// ---------------------------------------------------------------------------

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyInitialize(
    _In_ WDFDRIVER Driver
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffPolicyEvaluate(
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx,
    _Out_ PUSBBFF_POLICY_RESULT Result
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicySet(
    _In_reads_bytes_(InputLength) const VOID *Input,
    _In_ ULONG InputLength
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyValidate(
    _In_reads_bytes_(InputLength) const VOID *Input,
    _In_ ULONG InputLength
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicySetEx(
    _In_reads_bytes_(InputLength) const VOID *Input,
    _In_ ULONG InputLength,
    _In_ ULONG Source
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyCopyCurrent(
    _Outptr_result_maybenull_ PVOID *Copy,
    _Out_ PULONG Length,
    _Out_ PULONG Generation
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffPolicyRemove(
    VOID
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffPolicyGetSummary(
    _Out_ PVOID Summary
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffPolicyGetSummaryV3(
    _Out_ PVOID Summary
    );

VOID
UsbBffPolicySetLkgPresent(
    _In_ ULONG Present
    );

VOID
UsbBffPolicySetLkgPersisted(
    _In_ ULONG Persisted
    );

VOID
UsbBffPolicySetLkgPersistedIfGeneration(
    _In_ ULONG Generation,
    _In_ ULONG Persisted
    );

VOID
UsbBffPolicySetLkgStatus(
    _In_ NTSTATUS Status
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyStoreInitialize(
    _In_ WDFDRIVER Driver
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyStoreLoad(VOID);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyStorePersistCurrent(VOID);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffPolicyStoreDelete(VOID);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffEventInitialize(
    _In_ WDFDRIVER Driver
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffEventSetWaitQueue(
    _In_ WDFQUEUE WaitQueue
    );

_IRQL_requires_max_(DISPATCH_LEVEL)
VOID
UsbBffEventPostDevice(
    _In_ ULONG Type,
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx
    );

_IRQL_requires_max_(DISPATCH_LEVEL)
VOID
UsbBffEventPostPolicy(
    _In_ ULONG Type,
    _In_ NTSTATUS Status
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffEventGet(
    _In_ WDFREQUEST Request,
    _Out_ PULONG_PTR Information
    );

VOID
UsbBffContextNoteDecision(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx
    );

LONG
UsbBffContextSetEnforcement(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx,
    _In_ LONG New
    );

LONG
UsbBffContextCasEnforcement(
    _Inout_ PUSBBFF_DEVICE_CONTEXT Ctx,
    _In_ LONG New,
    _In_ LONG Expected
    );

extern BOOLEAN UsbBffEnableEnforcement;
extern ULONG UsbBffNoPolicyDecision;
extern BOOLEAN UsbBffEnableLkg;

// ---------------------------------------------------------------------------
// Enforcement.c
// ---------------------------------------------------------------------------

BFF_DISPATCH_PNP UsbBffPnpQueryCapabilities;
BFF_DISPATCH_PNP UsbBffPnpQueryPnpDeviceState;
BFF_DISPATCH_PNP UsbBffPnpQueryRemoveDevice;
BFF_DISPATCH_PNP UsbBffPnpCancelRemoveDevice;

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffEnforcementReevaluateAll(
    VOID
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffEnforcementReevaluateByPdo(
    _In_ PDEVICE_OBJECT Pdo
    );

// ---------------------------------------------------------------------------
// Control.c -- control device
// ---------------------------------------------------------------------------

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
UsbBffControlInitialize(
    _In_ WDFDRIVER Driver
    );

// Called when a hub filter device is created and when it is cleaned up. The control device
// exists only while at least one filter device does, so the driver can be unloaded.
_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffControlDeviceAcquire(
    VOID
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffControlDeviceRelease(
    VOID
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
UsbBffEventShutdown(
    VOID
    );

// ---------------------------------------------------------------------------
// Driver.c -- settings
// ---------------------------------------------------------------------------

// Registry kill switch for the hub compatible-id injection
// (HKLM\SYSTEM\CurrentControlSet\Services\UsbBffClient\Parameters, DWORD "EnableHubIdInjection", default 1).
// When 0 the compatible id list of hub children is never modified.
extern BOOLEAN UsbBffEnableHubIdInjection;

// Registry kill switch for Path B (same key, DWORD "EnableCompositeCallback", default 1).
// When 0 the composite configuration interface is not offered and usbccgp enumerates composite devices exactly
// as it does without this driver.
extern BOOLEAN UsbBffEnableCompositeCallback;

// ---------------------------------------------------------------------------
// Pnp.c
// ---------------------------------------------------------------------------

BFF_DISPATCH_PNP UsbBffPnpQueryInterface;
BFF_DISPATCH_PNP UsbBffPnpQueryId;
BFF_DISPATCH_PNP UsbBffPnpStart;
BFF_DISPATCH_PNP UsbBffPnpSurpriseRemoval;

EXTERN_C_END
