/*++

Module Name:

    UsbBffProtocol.h

Abstract:

    IOCTL codes and wire structures shared by the USB BFF client driver and user mode.
    These belong to the USB BFF client, not to the BFF library (spec section 20).

Usage:

    Include <windows.h> and <winioctl.h> (user mode) or <ntddk.h> (kernel mode) first.
    Only fixed-size types are used (no pointers, no size_t), so the layout is identical for
    x86 and x64 callers.

Compatibility rules (spec section 21):

    - Every structure starts with Size and Version.
    - Version 1 structures are append-only: new fields require a new version number.
    - The V1 inventory layout remains available after protocol version 2 is introduced.

--*/

#pragma once

#define USB_BFF_PROTOCOL_VERSION        3

// Win32 path used with CreateFile().
#define USB_BFF_USER_PATH               L"\\\\.\\UsbBffClient"

#define USB_BFF_MAX_STRING              128
#define USB_BFF_MAX_INTERFACES          32

// The driver returns at most this many entries per ENUM_DEVICES call.
#define USB_BFF_MAX_ENUM_ENTRIES        128
#define USB_BFF_MAX_RULES               256
#define USB_BFF_MAX_POLICY_SIZE         (64 * 1024)
#define USB_BFF_MAX_RULE_SERIAL         64

// ---------------------------------------------------------------------------
// IOCTL codes
// ---------------------------------------------------------------------------

#define IOCTL_USB_BFF_GET_CAPABILITIES \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_USB_BFF_GET_VERSION \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_USB_BFF_ENUM_DEVICES \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

// 0x803 remains reserved for GET_DEVICE_INFO
#define IOCTL_USB_BFF_GET_POLICY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_USB_BFF_SET_POLICY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_USB_BFF_REMOVE_POLICY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_USB_BFF_GET_EVENTS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS)

// Structure versions for the append-only inventory protocol.
#define USB_BFF_STRUCTURE_VERSION_V1    1
#define USB_BFF_STRUCTURE_VERSION_V2    2
#define USB_BFF_STRUCTURE_VERSION_V3    3

#define USB_BFF_EVENT_RING_SIZE         256
#define USB_BFF_MAX_EVENTS_PER_CALL     64
#define USB_BFF_GET_EVENTS_WAIT         0x00000001

#define USB_BFF_EVENT_DEVICE_ADDED       1
#define USB_BFF_EVENT_DEVICE_STARTED     2
#define USB_BFF_EVENT_DEVICE_REMOVED     3
#define USB_BFF_EVENT_DEVICE_ALLOWED     4
#define USB_BFF_EVENT_DEVICE_AUDIT       5
#define USB_BFF_EVENT_DEVICE_BLOCKED     6
#define USB_BFF_EVENT_POLICY_REVOKED     7
#define USB_BFF_EVENT_POLICY_CHANGED     8
#define USB_BFF_EVENT_POLICY_ERROR      9

#define USB_BFF_POLICY_SOURCE_NONE       0
#define USB_BFF_POLICY_SOURCE_IOCTL      1
#define USB_BFF_POLICY_SOURCE_LKG        2

// Policy decision, mode and rule matching values.
#define USB_BFF_DECISION_ALLOW           1
#define USB_BFF_DECISION_AUDIT           2
#define USB_BFF_DECISION_BLOCK           3

#define USB_BFF_MODE_AUDIT_ONLY          0
#define USB_BFF_MODE_ENFORCE             1

#define USB_BFF_REASON_NONE              0
#define USB_BFF_REASON_RULE              1
#define USB_BFF_REASON_DEFAULT           2
#define USB_BFF_REASON_NO_POLICY         3
#define USB_BFF_REASON_PROTECTED         4
#define USB_BFF_REASON_IDENTITY_UNAVAILABLE 5
#define USB_BFF_REASON_AUDIT_ONLY        6
#define USB_BFF_REASON_ENFORCEMENT_OFF   7

#define USB_BFF_ENFORCEMENT_NOT_EVALUATED 0
#define USB_BFF_ENFORCEMENT_NOT_ENFORCED  1
#define USB_BFF_ENFORCEMENT_HW_DISABLED  2
#define USB_BFF_ENFORCEMENT_REVOKE_REQUESTED 3
#define USB_BFF_ENFORCEMENT_REVOKED      4
#define USB_BFF_ENFORCEMENT_CALLBACK_FAILED 5
#define USB_BFF_ENFORCEMENT_CYCLE_PENDING 6
#define USB_BFF_ENFORCEMENT_CYCLE_FAILED 7

#define USB_BFF_MATCH_VID                0x00000001
#define USB_BFF_MATCH_PID                0x00000002
#define USB_BFF_MATCH_SERIAL             0x00000004
#define USB_BFF_MATCH_CATEGORY           0x00000008
#define USB_BFF_MATCH_INTERFACE_CATEGORY 0x00000010
#define USB_BFF_MATCH_CONTAINER          0x00000020
#define USB_BFF_MATCH_ALL                0x0000003f

#define USB_BFF_RULE_OVERRIDE_PROTECTED  0x00000001
#define USB_BFF_SET_POLICY_FORCE         0x00000001

#define USB_BFF_REVOKE_DISABLE           0
#define USB_BFF_REVOKE_FAILED            1
#define USB_BFF_REVOKE_CYCLE_PORT        2

#define USB_BFF_COMPOSITE_FAIL_CALLBACK  0
#define USB_BFF_COMPOSITE_REVOKE         1

// ---------------------------------------------------------------------------
// Numeric values (mirror the kernel enumerations; checked by C_ASSERT in Control.c)
// ---------------------------------------------------------------------------

#define USB_BFF_NODE_UNKNOWN            0
#define USB_BFF_NODE_ROOT_HUB           1
#define USB_BFF_NODE_HUB                2
#define USB_BFF_NODE_DEVICE             3

#define USB_BFF_CATEGORY_UNKNOWN        0
#define USB_BFF_CATEGORY_MASS_STORAGE   1
#define USB_BFF_CATEGORY_HID            2
#define USB_BFF_CATEGORY_AUDIO          3
#define USB_BFF_CATEGORY_NETWORK        4
#define USB_BFF_CATEGORY_COMPOSITE      5
#define USB_BFF_CATEGORY_OTHER          6

#define USB_BFF_STATE_DISCOVERED        0
#define USB_BFF_STATE_IDENTITY_PENDING  1
#define USB_BFF_STATE_IDENTITY_READY    2
#define USB_BFF_STATE_STARTED           3
#define USB_BFF_STATE_REMOVED           4

// USB_BFF_DEVICE_INFO_V1::IdentityFlags
#define USB_BFF_ID_SRC_HUB_CONFIG_INFO      0x00000001
#define USB_BFF_ID_SRC_DESCRIPTORS          0x00000002
#define USB_BFF_ID_SRC_DEVICE_PROPERTIES    0x00000004
#define USB_BFF_ID_DESCRIPTORS_UNAVAILABLE  0x00000008

// ---------------------------------------------------------------------------
// IOCTL_USB_BFF_GET_VERSION
//   Input:  none
//   Output: USB_BFF_VERSION_V1
// ---------------------------------------------------------------------------

typedef struct _USB_BFF_VERSION_V1
{
    ULONG Size;                 // sizeof(USB_BFF_VERSION_V1)
    ULONG Version;              // structure version (1)
    ULONG ProtocolVersion;      // USB_BFF_PROTOCOL_VERSION
    ULONG DriverVersionMajor;
    ULONG DriverVersionMinor;
    ULONG MaxStringChars;       // USB_BFF_MAX_STRING
} USB_BFF_VERSION_V1, *PUSB_BFF_VERSION_V1;

// ---------------------------------------------------------------------------
// IOCTL_USB_BFF_ENUM_DEVICES
//   Input:  USB_BFF_ENUM_DEVICES_INPUT_V1
//   Output: USB_BFF_ENUM_DEVICES_OUTPUT_V1 followed by ReturnedCount entries
//
//   If the output buffer is too small for all entries the call completes with
//   STATUS_BUFFER_OVERFLOW (ERROR_MORE_DATA): the header and as many entries as fit are valid,
//   and TotalCount tells the caller how large a buffer a retry needs.
// ---------------------------------------------------------------------------

typedef struct _USB_BFF_ENUM_DEVICES_INPUT_V1
{
    ULONG Size;                 // sizeof(USB_BFF_ENUM_DEVICES_INPUT_V1)
    ULONG Version;              // USB_BFF_STRUCTURE_VERSION_V1
    ULONG Flags;                // reserved, must be 0
} USB_BFF_ENUM_DEVICES_INPUT_V1, *PUSB_BFF_ENUM_DEVICES_INPUT_V1;

typedef struct _USB_BFF_INTERFACE_INFO_V1
{
    UCHAR  InterfaceNumber;
    UCHAR  FirstInterface;      // IAD first interface, or InterfaceNumber when not in an IAD
    UCHAR  InterfaceClass;
    UCHAR  InterfaceSubClass;
    UCHAR  InterfaceProtocol;
    UCHAR  Category;            // USB_BFF_CATEGORY_*
    USHORT Reserved;
} USB_BFF_INTERFACE_INFO_V1, *PUSB_BFF_INTERFACE_INFO_V1;

typedef struct _USB_BFF_DEVICE_INFO_V1
{
    // State
    ULONG  NodeKind;            // USB_BFF_NODE_*
    ULONG  State;               // USB_BFF_STATE_*
    ULONG  IdentityFlags;       // USB_BFF_ID_*
    ULONG  IdentityComplete;    // 0 or 1; see the driver's snapshot rules
    ULONG  Generation;

    // Device identity ("what is it")
    USHORT VID;
    USHORT PID;
    USHORT BcdDevice;
    USHORT Reserved0;
    ULONG  HasSerial;           // 0 or 1
    UCHAR  iManufacturer;       // string descriptor indexes (strings are not read in M1)
    UCHAR  iProduct;
    UCHAR  iSerialNumber;
    UCHAR  Reserved1;
    GUID   ContainerId;

    // Connection identity ("where is it connected")
    ULONG  PortNumber;

    // Classification ("what kind is it")
    ULONG  Category;            // USB_BFF_CATEGORY_*
    ULONG  IsComposite;         // 0 or 1
    UCHAR  DeviceClass;
    UCHAR  DeviceSubClass;
    UCHAR  DeviceProtocol;
    UCHAR  Reserved2;
    ULONG  InterfaceCategoryMask;   // bit n set => an interface of category n exists
    ULONG  InterfaceCount;          // valid entries in Interfaces[]
    USB_BFF_INTERFACE_INFO_V1 Interfaces[USB_BFF_MAX_INTERFACES];

    // Strings (always NUL terminated)
    WCHAR  InstanceId[USB_BFF_MAX_STRING];
    WCHAR  Serial[USB_BFF_MAX_STRING];
    WCHAR  Description[USB_BFF_MAX_STRING];
    WCHAR  LocationInfo[USB_BFF_MAX_STRING];
} USB_BFF_DEVICE_INFO_V1, *PUSB_BFF_DEVICE_INFO_V1;

typedef struct _USB_BFF_ENUM_DEVICES_OUTPUT_V1
{
    ULONG HeaderSize;           // offset of Entries[]
    ULONG Version;              // USB_BFF_STRUCTURE_VERSION_V1
    ULONG TotalCount;           // devices currently in the inventory
    ULONG ReturnedCount;        // entries present in this reply
    ULONG InventoryGeneration;  // changes whenever the inventory or any identity changes
    ULONG EntrySize;            // sizeof(USB_BFF_DEVICE_INFO_V1)
    USB_BFF_DEVICE_INFO_V1 Entries[1];
} USB_BFF_ENUM_DEVICES_OUTPUT_V1, *PUSB_BFF_ENUM_DEVICES_OUTPUT_V1;

#pragma pack(push, 4)

typedef struct _USB_BFF_ENUM_DEVICES_INPUT_V2
{
    ULONG Size;
    ULONG Version;
    ULONG Flags;
} USB_BFF_ENUM_DEVICES_INPUT_V2, *PUSB_BFF_ENUM_DEVICES_INPUT_V2;

typedef struct _USB_BFF_DEVICE_INFO_V2
{
    USB_BFF_DEVICE_INFO_V1 V1;
    ULONG Decision;
    ULONG Enforcement;
    ULONG Reason;
    ULONG ReasonCode;
    GUID PolicyId;
    ULONG PolicyVersion;
    ULONG RuleIndex;
    ULONGLONG DecisionTime100ns;
    ULONG RestartRequired;
} USB_BFF_DEVICE_INFO_V2, *PUSB_BFF_DEVICE_INFO_V2;

typedef struct _USB_BFF_ENUM_DEVICES_OUTPUT_V2
{
    ULONG HeaderSize;
    ULONG Version;
    ULONG TotalCount;
    ULONG ReturnedCount;
    ULONG InventoryGeneration;
    ULONG EntrySize;
    USB_BFF_DEVICE_INFO_V2 Entries[1];
} USB_BFF_ENUM_DEVICES_OUTPUT_V2, *PUSB_BFF_ENUM_DEVICES_OUTPUT_V2;

typedef struct _USB_BFF_CAPABILITIES_V2
{
    ULONG Size;
    ULONG Version;
    ULONG ProtocolVersion;
    ULONG MaxRules;
    ULONG MaxPolicySize;
    ULONG SupportedMatchFlags;
    ULONG EnableEnforcement;
} USB_BFF_CAPABILITIES_V2, *PUSB_BFF_CAPABILITIES_V2;

typedef struct _USB_BFF_CAPABILITIES_V3
{
    USB_BFF_CAPABILITIES_V2 V2;
    ULONG EventRingSize;
    ULONG EventEntrySize;
    ULONG Features;
    ULONG LkgEnabled;
} USB_BFF_CAPABILITIES_V3, *PUSB_BFF_CAPABILITIES_V3;

#define USB_BFF_FEATURE_EVENTS            0x00000001
#define USB_BFF_FEATURE_LKG               0x00000002

typedef struct _USB_BFF_POLICY_RULE_V2
{
    ULONG Size;
    ULONG MatchFlags;
    ULONG RuleFlags;
    ULONG Priority;
    ULONG Decision;
    ULONG ReasonCode;
    USHORT VID;
    USHORT PID;
    WCHAR Serial[USB_BFF_MAX_RULE_SERIAL];
    ULONG CategoryMask;
    ULONG InterfaceCategoryMask;
    GUID ContainerId;
} USB_BFF_POLICY_RULE_V2, *PUSB_BFF_POLICY_RULE_V2;

typedef struct _USB_BFF_POLICY_HEADER_V2
{
    ULONG Size;
    ULONG Version;
    ULONG Flags;
    GUID PolicyId;
    ULONG PolicyVersion;
    ULONG Mode;
    ULONG DefaultDecision;
    ULONG DefaultReasonCode;
    ULONG IdentityUnavailableDecision;
    ULONG RevokeMode;
    ULONG CompositeBlockAction;
    ULONG HideBlockedDevices;
    ULONGLONG EffectiveTime100ns;
    ULONG RuleCount;
    USB_BFF_POLICY_RULE_V2 Rules[1];
} USB_BFF_POLICY_HEADER_V2, *PUSB_BFF_POLICY_HEADER_V2;

typedef struct _USB_BFF_POLICY_SUMMARY_V2
{
    ULONG Size;
    ULONG Version;
    ULONG Present;
    GUID PolicyId;
    ULONG PolicyVersion;
    ULONG Mode;
    ULONG RuleCount;
    ULONGLONG EffectiveTime100ns;   // system time (FILETIME epoch) when the policy took effect
} USB_BFF_POLICY_SUMMARY_V2, *PUSB_BFF_POLICY_SUMMARY_V2;

typedef struct _USB_BFF_POLICY_SUMMARY_V3
{
    USB_BFF_POLICY_SUMMARY_V2 V2;
    ULONG Source;
    ULONG LkgPresent;
    ULONG LkgPersisted;
    LONG LkgLastStatus;
    ULONG Generation;
} USB_BFF_POLICY_SUMMARY_V3, *PUSB_BFF_POLICY_SUMMARY_V3;

typedef struct _USB_BFF_EVENT_V3
{
    ULONG Size;
    ULONG Type;
    ULONGLONG Sequence;
    ULONGLONG Time100ns;
    LONG Status;
    ULONG Decision;
    ULONG Enforcement;
    ULONG Reason;
    ULONG ReasonCode;
    ULONG RestartRequired;
    GUID PolicyId;
    ULONG PolicyVersion;
    ULONG RuleIndex;
    USHORT VID;
    USHORT PID;
    USHORT BcdDevice;
    USHORT Reserved0;
    ULONG NodeKind;
    ULONG Category;
    ULONG IsComposite;
    ULONG InterfaceCategoryMask;
    ULONG HasSerial;
    ULONG PortNumber;
    GUID ContainerId;
    WCHAR InstanceId[USB_BFF_MAX_STRING];
} USB_BFF_EVENT_V3, *PUSB_BFF_EVENT_V3;

typedef struct _USB_BFF_GET_EVENTS_INPUT_V3
{
    ULONG Size;
    ULONG Version;
    ULONG Flags;
    ULONG MaxEvents;
    ULONGLONG AfterSequence;
} USB_BFF_GET_EVENTS_INPUT_V3, *PUSB_BFF_GET_EVENTS_INPUT_V3;

typedef struct _USB_BFF_GET_EVENTS_OUTPUT_V3
{
    ULONG HeaderSize;
    ULONG Version;
    ULONG EntrySize;
    ULONG ReturnedCount;
    GUID LoadId;
    ULONGLONG FirstSequence;
    ULONGLONG NextSequence;
    ULONGLONG LostCount;
    USB_BFF_EVENT_V3 Entries[1];
} USB_BFF_GET_EVENTS_OUTPUT_V3, *PUSB_BFF_GET_EVENTS_OUTPUT_V3;

#pragma pack(pop)

// Layout sanity: all members are 4-byte aligned multiples, identical on x86 and x64.
C_ASSERT((sizeof(USB_BFF_INTERFACE_INFO_V1) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_DEVICE_INFO_V1) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_ENUM_DEVICES_OUTPUT_V1) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_DEVICE_INFO_V2) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_POLICY_RULE_V2) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_POLICY_SUMMARY_V2) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_EVENT_V3) % 4) == 0);
