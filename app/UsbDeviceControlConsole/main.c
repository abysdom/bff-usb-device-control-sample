/*++

Module Name:

    main.c

Abstract:

    Minimal M1 console for the USB BFF client driver. It only demonstrates the BFF integration
    workflow (spec section 23): open the control device, read the device inventory, print it.
    It is not a DLP UI.

Usage:

    UsbDeviceControlConsole.exe            list the inventory once
    UsbDeviceControlConsole.exe -v         also print interfaces, instance id and container id
    UsbDeviceControlConsole.exe -w         watch: print again whenever something changes
    Options can be combined (-v -w). Must run elevated (the device is limited to SYSTEM and
    Administrators).

Build (Developer Command Prompt):

    cl /nologo /W4 /DUNICODE /D_UNICODE main.c /Fe:UsbDeviceControlConsole.exe

--*/

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include "..\..\shared\UsbBffProtocol.h"

#define INITIAL_CAPACITY    16
#define MAX_ATTEMPTS        5
#define WATCH_INTERVAL_MS   1000

// ---------------------------------------------------------------------------
// Name tables
// ---------------------------------------------------------------------------

static const WCHAR *CategoryName(ULONG Category)
{
    switch (Category)
    {
    case USB_BFF_CATEGORY_MASS_STORAGE: return L"MassStorage";
    case USB_BFF_CATEGORY_HID:          return L"HID";
    case USB_BFF_CATEGORY_AUDIO:        return L"Audio";
    case USB_BFF_CATEGORY_NETWORK:      return L"Network";
    case USB_BFF_CATEGORY_COMPOSITE:    return L"Composite";
    case USB_BFF_CATEGORY_OTHER:        return L"Other";
    default:                            return L"Unknown";
    }
}

static const WCHAR *StateName(ULONG State)
{
    switch (State)
    {
    case USB_BFF_STATE_DISCOVERED:       return L"Discovered";
    case USB_BFF_STATE_IDENTITY_PENDING: return L"IdentityPending";
    case USB_BFF_STATE_IDENTITY_READY:   return L"IdentityReady";
    case USB_BFF_STATE_STARTED:          return L"Started";
    case USB_BFF_STATE_REMOVED:          return L"Removed";
    default:                             return L"?";
    }
}

static const WCHAR *NodeName(ULONG Node)
{
    switch (Node)
    {
    case USB_BFF_NODE_ROOT_HUB: return L"RootHub";
    case USB_BFF_NODE_HUB:      return L"Hub";
    case USB_BFF_NODE_DEVICE:   return L"Device";
    default:                    return L"?";
    }
}

// H = hub config info, D = descriptors, P = device properties, U = descriptors unavailable.
static void FormatFlags(ULONG Flags, WCHAR Out[8])
{
    int n = 0;

    if (Flags & USB_BFF_ID_SRC_HUB_CONFIG_INFO)     Out[n++] = L'H';
    if (Flags & USB_BFF_ID_SRC_DESCRIPTORS)         Out[n++] = L'D';
    if (Flags & USB_BFF_ID_SRC_DEVICE_PROPERTIES)   Out[n++] = L'P';
    if (Flags & USB_BFF_ID_DESCRIPTORS_UNAVAILABLE) Out[n++] = L'U';
    if (n == 0)                                     Out[n++] = L'-';
    Out[n] = L'\0';
}

// ---------------------------------------------------------------------------
// Driver access
// ---------------------------------------------------------------------------

static HANDLE UsbBffClientDriiver(void)
{
    return CreateFileW(USB_BFF_USER_PATH,
                       GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL,
                       NULL);
}

static DWORD QueryVersion(HANDLE Device, USB_BFF_VERSION_V1 *Version)
{
    DWORD returned = 0;

    ZeroMemory(Version, sizeof(*Version));
    if (!DeviceIoControl(Device, IOCTL_USB_BFF_GET_VERSION, NULL, 0,
                         Version, sizeof(*Version), &returned, NULL))
    {
        return GetLastError();
    }

    if (returned < sizeof(*Version) || Version->Size != sizeof(*Version))
    {
        return ERROR_INVALID_DATA;
    }

    return ERROR_SUCCESS;
}

// Reads the whole inventory, growing the buffer when the driver reports more entries than fit.
// The caller releases *Result with free().
static DWORD Enumerate(HANDLE Device, PUSB_BFF_ENUM_DEVICES_OUTPUT_V1 *Result)
{
    USB_BFF_ENUM_DEVICES_INPUT_V1 in;
    DWORD capacity = INITIAL_CAPACITY;
    int attempt;
    const DWORD header = (DWORD)FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V1, Entries);

    *Result = NULL;

    ZeroMemory(&in, sizeof(in));
    in.Size = sizeof(in);
    in.Version = USB_BFF_PROTOCOL_VERSION;

    for (attempt = 0; attempt < MAX_ATTEMPTS; attempt++)
    {
        DWORD bytes = header + capacity * (DWORD)sizeof(USB_BFF_DEVICE_INFO_V1);
        DWORD returned = 0;
        DWORD err;
        PUSB_BFF_ENUM_DEVICES_OUTPUT_V1 out = (PUSB_BFF_ENUM_DEVICES_OUTPUT_V1)malloc(bytes);

        if (out == NULL)
        {
            return ERROR_OUTOFMEMORY;
        }

        err = DeviceIoControl(Device, IOCTL_USB_BFF_ENUM_DEVICES, &in, sizeof(in),
                              out, bytes, &returned, NULL) ? ERROR_SUCCESS : GetLastError();

        // ERROR_MORE_DATA still delivers a valid header and as many entries as fit.
        if (err != ERROR_SUCCESS && err != ERROR_MORE_DATA)
        {
            free(out);
            return err;
        }

        // Never trust the reply: check the header and that every entry lies inside the data.
        if (returned < header ||
            out->HeaderSize != header ||
            out->Version != USB_BFF_PROTOCOL_VERSION ||
            out->EntrySize != sizeof(USB_BFF_DEVICE_INFO_V1) ||
            out->ReturnedCount > capacity ||
            returned < header + out->ReturnedCount * out->EntrySize)
        {
            free(out);
            return ERROR_INVALID_DATA;
        }

        if (out->TotalCount > out->ReturnedCount && attempt + 1 < MAX_ATTEMPTS)
        {
            capacity = out->TotalCount + 4;
            if (capacity > USB_BFF_MAX_ENUM_ENTRIES)
            {
                capacity = USB_BFF_MAX_ENUM_ENTRIES;    // the driver never returns more
            }
            free(out);
            continue;
        }

        *Result = out;
        return ERROR_SUCCESS;
    }

    return ERROR_MORE_DATA;
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

static void PrintGuid(const GUID *G)
{
    wprintf(L"{%08lX-%04hX-%04hX-%02X%02X-%02X%02X%02X%02X%02X%02X}",
            G->Data1, G->Data2, G->Data3,
            G->Data4[0], G->Data4[1], G->Data4[2], G->Data4[3],
            G->Data4[4], G->Data4[5], G->Data4[6], G->Data4[7]);
}

static void PrintInventory(const USB_BFF_ENUM_DEVICES_OUTPUT_V1 *Out, BOOL Verbose)
{
    ULONG i;

    wprintf(L"Devices: %lu (generation %lu)", Out->TotalCount, Out->InventoryGeneration);
    if (Out->ReturnedCount < Out->TotalCount)
    {
        wprintf(L"  [showing %lu of %lu]", Out->ReturnedCount, Out->TotalCount);
    }
    wprintf(L"\n\n");

    if (Out->ReturnedCount == 0)
    {
        return;
    }

    wprintf(L"%-10ls %-12ls %-16ls %-5ls %-6ls %-22ls %-5ls %ls\n",
            L"VID:PID", L"Category", L"State", L"Done", L"Flags", L"Serial", L"Port", L"Description");

    for (i = 0; i < Out->ReturnedCount; i++)
    {
        const USB_BFF_DEVICE_INFO_V1 *d = &Out->Entries[i];
        WCHAR flags[8];
        WCHAR vidpid[16];

        FormatFlags(d->IdentityFlags, flags);
        swprintf_s(vidpid, 16, L"%04X:%04X", d->VID, d->PID);

        wprintf(L"%-10ls %-12ls %-16ls %-5ls %-6ls %-22.22ls %-5lu %ls\n",
                vidpid,
                CategoryName(d->Category),
                StateName(d->State),
                d->IdentityComplete ? L"yes" : L"no",
                flags,
                d->HasSerial ? d->Serial : L"(none)",
                d->PortNumber,
                d->Description);

        if (Verbose)
        {
            ULONG k;

            wprintf(L"    node=%ls  bcdDevice=%04X  class=%02X/%02X/%02X  composite=%lu\n",
                    NodeName(d->NodeKind), d->BcdDevice,
                    d->DeviceClass, d->DeviceSubClass, d->DeviceProtocol, d->IsComposite);
            wprintf(L"    instance=%ls\n", d->InstanceId);
            wprintf(L"    location=%ls  container=", d->LocationInfo);
            PrintGuid(&d->ContainerId);
            wprintf(L"\n");

            for (k = 0; k < d->InterfaceCount && k < USB_BFF_MAX_INTERFACES; k++)
            {
                const USB_BFF_INTERFACE_INFO_V1 *f = &d->Interfaces[k];

                wprintf(L"    interface %u (function starts at %u): %02X/%02X/%02X  %ls\n",
                        f->InterfaceNumber, f->FirstInterface,
                        f->InterfaceClass, f->InterfaceSubClass, f->InterfaceProtocol,
                        CategoryName(f->Category));
            }
        }
    }

    wprintf(L"\nFlags: H=hub config info  D=descriptors  P=device properties  U=descriptors unavailable\n");
}

// Changes whenever the inventory changes or an identity completes (the latter is computed
// lazily by the driver and does not bump the generation).
static ULONG Signature(const USB_BFF_ENUM_DEVICES_OUTPUT_V1 *Out)
{
    ULONG sig = Out->InventoryGeneration;
    ULONG i;

    for (i = 0; i < Out->ReturnedCount; i++)
    {
        sig = sig * 31 + Out->Entries[i].IdentityComplete + Out->Entries[i].IdentityFlags * 7;
    }

    return sig;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void Usage(void)
{
    wprintf(L"Usage: UsbDeviceControlConsole [-v] [-w]\n"
            L"  -v  verbose (interfaces, instance id, container id)\n"
            L"  -w  watch for changes (Ctrl+C to stop)\n");
}

int wmain(int argc, wchar_t **argv)
{
    BOOL verbose = FALSE;
    BOOL watch = FALSE;
    HANDLE device;
    USB_BFF_VERSION_V1 version;
    DWORD err;
    ULONG lastSig = 0;
    BOOL first = TRUE;
    int i;

    for (i = 1; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-v") == 0)      verbose = TRUE;
        else if (_wcsicmp(argv[i], L"-w") == 0) watch = TRUE;
        else
        {
            Usage();
            return 2;
        }
    }

    device = UsbBffClientDriiver();
    if (device == INVALID_HANDLE_VALUE)
    {
        err = GetLastError();
        wprintf(L"Cannot open %ls (error %lu).%ls\n", USB_BFF_USER_PATH, err,
                err == ERROR_ACCESS_DENIED ? L" Run from an elevated prompt." :
                err == ERROR_FILE_NOT_FOUND ? L" Is the driver loaded?" : L"");
        return 1;
    }

    err = QueryVersion(device, &version);
    if (err != ERROR_SUCCESS)
    {
        wprintf(L"GET_VERSION failed (error %lu).\n", err);
        CloseHandle(device);
        return 1;
    }

    if (version.ProtocolVersion != USB_BFF_PROTOCOL_VERSION)
    {
        wprintf(L"Protocol mismatch: driver %lu, console %u.\n",
                version.ProtocolVersion, USB_BFF_PROTOCOL_VERSION);
        CloseHandle(device);
        return 1;
    }

    wprintf(L"USB BFF client driver %lu.%lu, protocol %lu\n\n",
            version.DriverVersionMajor, version.DriverVersionMinor, version.ProtocolVersion);

    for (;;)
    {
        PUSB_BFF_ENUM_DEVICES_OUTPUT_V1 out = NULL;

        err = Enumerate(device, &out);
        if (err != ERROR_SUCCESS)
        {
            wprintf(L"ENUM_DEVICES failed (error %lu).\n", err);
            CloseHandle(device);
            return 1;
        }

        if (first || Signature(out) != lastSig)
        {
            if (!first)
            {
                wprintf(L"\n------------------------------------------------------------\n");
            }
            PrintInventory(out, verbose);
            lastSig = Signature(out);
            first = FALSE;
        }

        free(out);

        if (!watch)
        {
            break;
        }

        Sleep(WATCH_INTERVAL_MS);
    }

    CloseHandle(device);
    return 0;
}
