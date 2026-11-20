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
    - Function codes 0x801 and 0x803..0x806 are reserved for the remaining spec IOCTLs
      (GET_CAPABILITIES, GET_DEVICE_INFO, SET_POLICY, REMOVE_POLICY, GET_EVENTS).

--*/

#pragma once

#define USB_BFF_PROTOCOL_VERSION        1

// Win32 path used with CreateFile().
#define USB_BFF_USER_PATH               L"\\\\.\\UsbBffClient"

#define USB_BFF_MAX_STRING              128
#define USB_BFF_MAX_INTERFACES          32

// The driver returns at most this many entries per ENUM_DEVICES call.
#define USB_BFF_MAX_ENUM_ENTRIES        128

// ---------------------------------------------------------------------------
// IOCTL codes (read-only in M1)
// ---------------------------------------------------------------------------

#define IOCTL_USB_BFF_GET_VERSION \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_USB_BFF_ENUM_DEVICES \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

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
    ULONG Version;              // USB_BFF_PROTOCOL_VERSION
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
    ULONG Version;              // USB_BFF_PROTOCOL_VERSION
    ULONG TotalCount;           // devices currently in the inventory
    ULONG ReturnedCount;        // entries present in this reply
    ULONG InventoryGeneration;  // changes whenever the inventory or any identity changes
    ULONG EntrySize;            // sizeof(USB_BFF_DEVICE_INFO_V1)
    USB_BFF_DEVICE_INFO_V1 Entries[1];
} USB_BFF_ENUM_DEVICES_OUTPUT_V1, *PUSB_BFF_ENUM_DEVICES_OUTPUT_V1;

// Layout sanity: all members are 4-byte aligned multiples, identical on x86 and x64.
C_ASSERT((sizeof(USB_BFF_INTERFACE_INFO_V1) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_DEVICE_INFO_V1) % 4) == 0);
C_ASSERT((sizeof(USB_BFF_ENUM_DEVICES_OUTPUT_V1) % 4) == 0);
