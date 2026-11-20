/*++

Module Name:

    Driver.c

Abstract:

    DriverEntry and KMDF driver-level callbacks for the USB BFF client driver.

    Initialization order (spec section 6):
        WdfDriverCreate -> inventory -> BffInitialize

    BffInitialize replaces the driver object's major function table, so it must run after
    WdfDriverCreate, and it must run before any device can be added.

Environment:

    Kernel mode, PASSIVE_LEVEL.

--*/

// Instantiates the GUIDs declared by the USB headers (notably
// USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID, which Pnp.c uses). Must precede the header.
#include <initguid.h>
#include "UsbBffClient.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD UsbBffEvtDeviceAdd;

BOOLEAN UsbBffEnableCompositeCallback = TRUE;
BOOLEAN UsbBffEnableHubIdInjection = TRUE;

// Declared before the alloc_text pragma, which requires a prior declaration.
static VOID UsbBffReadSettings(_In_ WDFDRIVER Driver);
static VOID UsbBffReadFlag(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _Inout_ PBOOLEAN Setting);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(INIT, UsbBffReadSettings)
#pragma alloc_text(INIT, UsbBffReadFlag)
#pragma alloc_text(PAGE, UsbBffEvtDeviceAdd)
#endif

// Reads one optional DWORD setting; a missing value leaves *Setting unchanged.
static VOID
UsbBffReadFlag(
    _In_ WDFKEY             Key,
    _In_ PCUNICODE_STRING   Name,
    _Inout_ PBOOLEAN        Setting
    )
{
    ULONG value = 0;

    if (NT_SUCCESS(WdfRegistryQueryULong(Key, Name, &value)))
    {
        *Setting = (value != 0);
    }
}

// Reads the optional driver settings. Missing values keep their defaults.
static VOID
UsbBffReadSettings(
    _In_ WDFDRIVER Driver
    )
{
    DECLARE_CONST_UNICODE_STRING(compositeName, L"EnableCompositeCallback");
    DECLARE_CONST_UNICODE_STRING(injectionName, L"EnableHubIdInjection");
    WDFKEY key;

    UsbBffEnableCompositeCallback = TRUE;
    UsbBffEnableHubIdInjection = TRUE;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
    {
        UsbBffReadFlag(key, &compositeName, &UsbBffEnableCompositeCallback);
        UsbBffReadFlag(key, &injectionName, &UsbBffEnableHubIdInjection);
        WdfRegistryClose(key);
    }

    USBBFF_LOG(("%s: composite callback %s, hub id injection %s\n", __FUNCTION__,
                UsbBffEnableCompositeCallback ? "enabled" : "disabled",
                UsbBffEnableHubIdInjection ? "enabled" : "disabled"));
}

_Use_decl_annotations_
NTSTATUS
DriverEntry(
    PDRIVER_OBJECT  DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    BFF_INITIALIZATION_DATA initData;
    NTSTATUS status;

    //
    // BFF configuration. Child PDOs of a USB hub are FILE_DEVICE_UNKNOWN; BFF mirrors the
    // relevant flags and characteristics of the lower device object on its own.
    //
    BffSetInitializationData(&initData,
                             FILE_DEVICE_UNKNOWN,
                             0,
                             UsbBffDeviceAdd,
                             UsbBffDeviceRemove);

    //
    // PnP handlers. Everything not listed here is forwarded by BFF, and
    // IRP_MN_REMOVE_DEVICE is handled inside BFF (our cleanup runs in UsbBffDeviceRemove).
    //
    initData.PnPMinorFunction[IRP_MN_START_DEVICE] = UsbBffPnpStart;
    initData.PnPMinorFunction[IRP_MN_SURPRISE_REMOVAL] = UsbBffPnpSurpriseRemoval;
    initData.PnPMinorFunction[IRP_MN_QUERY_INTERFACE] = UsbBffPnpQueryInterface;
    initData.PnPMinorFunction[IRP_MN_QUERY_ID] = UsbBffPnpQueryId;

    WDF_DRIVER_CONFIG_INIT(&config, UsbBffEvtDeviceAdd);

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES,
                             &config,
                             &driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: WdfDriverCreate failed: %x\n", __FUNCTION__, status));
        return status;
    }

    UsbBffReadSettings(driver);

    // The inventory lock is parented to the driver object, so it needs no explicit cleanup.
    status = UsbBffInventoryInitialize(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: inventory initialization failed: %x\n", __FUNCTION__, status));
        return status;
    }

    status = BffInitialize(DriverObject, RegistryPath, &initData, driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: BffInitialize failed: %x\n", __FUNCTION__, status));
        return status;
    }

    // The control device only makes the inventory observable. Failing to create it must not
    // prevent the filter itself from working, so the error is logged and ignored.
    status = UsbBffControlDeviceCreate(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: control device creation failed: %x\n", __FUNCTION__, status));
    }

    // TODO(M1): switch USBBFF_LOG to WPP tracing.

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
UsbBffEvtDeviceAdd(
    WDFDRIVER       Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    UNREFERENCED_PARAMETER(Driver);

    PAGED_CODE();

    return UsbBffCreateDevice(DeviceInit);
}
