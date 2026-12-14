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
#include "..\..\shared\UsbBffProtocol.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD UsbBffEvtDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD UsbBffEvtDriverUnload;

BOOLEAN UsbBffEnableCompositeCallback = TRUE;
BOOLEAN UsbBffEnableHubIdInjection = TRUE;
BOOLEAN UsbBffEnableEnforcement = TRUE;
BOOLEAN UsbBffEnableLkg = TRUE;
ULONG UsbBffNoPolicyDecision = USB_BFF_DECISION_ALLOW;

// Declared before the alloc_text pragma, which requires a prior declaration.
static VOID UsbBffReadSettings(_In_ WDFDRIVER Driver);
static VOID UsbBffReadFlag(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _Inout_ PBOOLEAN Setting);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(INIT, UsbBffReadSettings)
#pragma alloc_text(INIT, UsbBffReadFlag)
#pragma alloc_text(PAGE, UsbBffEvtDeviceAdd)
#pragma alloc_text(PAGE, UsbBffEvtDriverUnload)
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
    DECLARE_CONST_UNICODE_STRING(enforcementName, L"EnableEnforcement");
    DECLARE_CONST_UNICODE_STRING(lkgName, L"EnableLkg");
    DECLARE_CONST_UNICODE_STRING(noPolicyName, L"NoPolicyDecision");
    WDFKEY key;
    ULONG noPolicy = 0;

    UsbBffEnableCompositeCallback = TRUE;
    UsbBffEnableHubIdInjection = TRUE;
    UsbBffEnableEnforcement = TRUE;
    UsbBffEnableLkg = TRUE;
    UsbBffNoPolicyDecision = USB_BFF_DECISION_ALLOW;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
    {
        UsbBffReadFlag(key, &compositeName, &UsbBffEnableCompositeCallback);
        UsbBffReadFlag(key, &injectionName, &UsbBffEnableHubIdInjection);
        UsbBffReadFlag(key, &enforcementName, &UsbBffEnableEnforcement);
        UsbBffReadFlag(key, &lkgName, &UsbBffEnableLkg);
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &noPolicyName, &noPolicy)) &&
            (noPolicy == USB_BFF_DECISION_ALLOW || noPolicy == USB_BFF_DECISION_AUDIT))
        {
            UsbBffNoPolicyDecision = noPolicy;
        }
        WdfRegistryClose(key);
    }

    USBBFF_LOG(("%s: composite callback %s, hub id injection %s, enforcement %s, no-policy decision %lu\n",
                __FUNCTION__,
                UsbBffEnableCompositeCallback ? "enabled" : "disabled",
                UsbBffEnableHubIdInjection ? "enabled" : "disabled",
                UsbBffEnableEnforcement ? "enabled" : "disabled",
                UsbBffNoPolicyDecision));
}

_Use_decl_annotations_
static
VOID
UsbBffEvtDriverUnload(
    WDFDRIVER Driver
    )
{
    UNREFERENCED_PARAMETER(Driver);

    PAGED_CODE();

    // The control device is deleted when the last filter device is removed, so it cannot exist
    // here. The policy store is intentionally retained (D4) so that the LKG can be used.
    // The installed policy is the only pool allocation that outlives the child devices.
    UsbBffPolicyRemove();
    USBBFF_LOG(("%s: driver unloaded\n", __FUNCTION__));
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
    initData.PnPMinorFunction[IRP_MN_QUERY_CAPABILITIES] = UsbBffPnpQueryCapabilities;
    initData.PnPMinorFunction[IRP_MN_QUERY_PNP_DEVICE_STATE] = UsbBffPnpQueryPnpDeviceState;
    initData.PnPMinorFunction[IRP_MN_QUERY_REMOVE_DEVICE] = UsbBffPnpQueryRemoveDevice;
    initData.PnPMinorFunction[IRP_MN_CANCEL_REMOVE_DEVICE] = UsbBffPnpCancelRemoveDevice;

    WDF_DRIVER_CONFIG_INIT(&config, UsbBffEvtDeviceAdd);
    config.EvtDriverUnload = UsbBffEvtDriverUnload;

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

    status = UsbBffPolicyInitialize(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: policy initialization failed: %x\n", __FUNCTION__, status));
        return status;
    }

    status = UsbBffPolicyStoreInitialize(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: policy store initialization failed: %x\n", __FUNCTION__, status));
        return status;
    }

    status = UsbBffEventInitialize(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: event initialization failed: %x\n", __FUNCTION__, status));
        return status;
    }

    status = UsbBffPolicyStoreLoad();
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: LKG load failed: %x\n", __FUNCTION__, status));
    }

    status = BffInitialize(DriverObject, RegistryPath, &initData, driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: BffInitialize failed: %x\n", __FUNCTION__, status));
        return status;
    }

    // The control device is created when the first filter device is added and deleted with
    // the last one, because the OS cannot unload the driver while a control device exists.
    status = UsbBffControlInitialize(driver);
    if (!NT_SUCCESS(status))
    {
        USBBFF_LOG(("%s: control initialization failed: %x\n", __FUNCTION__, status));
        return status;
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
