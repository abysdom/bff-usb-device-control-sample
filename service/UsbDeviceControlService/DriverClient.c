#include "DriverClient.h"

// The handle is opened with FILE_FLAG_OVERLAPPED, so every IOCTL must pass an OVERLAPPED
// structure. A NULL lpOverlapped on an overlapped handle is undefined behavior.
static DWORD DriverIoctl(
    DRIVER_CLIENT *Client,
    DWORD Code,
    LPVOID In,
    DWORD InSize,
    LPVOID Out,
    DWORD OutSize,
    LPDWORD Returned)
{
    OVERLAPPED Overlapped;
    DWORD Bytes = 0;
    DWORD Error = ERROR_SUCCESS;

    ZeroMemory(&Overlapped, sizeof(Overlapped));
    Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Overlapped.hEvent == NULL) return GetLastError();

    if (!DeviceIoControl(Client->Device, Code, In, InSize, Out, OutSize, &Bytes, &Overlapped))
    {
        Error = GetLastError();
        if (Error == ERROR_IO_PENDING)
        {
            // ERROR_MORE_DATA still reports the bytes that were transferred.
            Error = GetOverlappedResult(Client->Device, &Overlapped, &Bytes, TRUE) ?
                ERROR_SUCCESS : GetLastError();
        }
    }

    CloseHandle(Overlapped.hEvent);
    if (Returned != NULL) *Returned = Bytes;
    return Error;
}

DWORD DriverClientOpen(DRIVER_CLIENT **Client)
{
    DRIVER_CLIENT *C;

    *Client = NULL;
    C = (DRIVER_CLIENT *)calloc(1, sizeof(*C));
    if (C == NULL) return ERROR_OUTOFMEMORY;
    C->Device = CreateFileW(USB_BFF_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    if (C->Device == INVALID_HANDLE_VALUE)
    {
        DWORD Error = GetLastError();
        free(C);
        return Error;
    }
    *Client = C;
    return ERROR_SUCCESS;
}

void DriverClientClose(DRIVER_CLIENT *Client)
{
    if (Client != NULL)
    {
        if (Client->Device != INVALID_HANDLE_VALUE) CloseHandle(Client->Device);
        free(Client);
    }
}

DWORD DriverClientGetVersion(DRIVER_CLIENT *Client, USB_BFF_VERSION_V1 *Version)
{
    DWORD Returned = 0;
    DWORD Error;

    ZeroMemory(Version, sizeof(*Version));
    Error = DriverIoctl(Client, IOCTL_USB_BFF_GET_VERSION, NULL, 0,
                        Version, sizeof(*Version), &Returned);
    if (Error != ERROR_SUCCESS) return Error;
    if (Returned != sizeof(*Version) || Version->Size != sizeof(*Version)) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

DWORD DriverClientGetCapabilities(DRIVER_CLIENT *Client, USB_BFF_CAPABILITIES_V3 *Capabilities)
{
    ULONG Request[2] = { sizeof(Request), USB_BFF_STRUCTURE_VERSION_V3 };
    DWORD Returned = 0;
    DWORD Error = DriverIoctl(Client, IOCTL_USB_BFF_GET_CAPABILITIES,
                              Request, sizeof(Request),
                              Capabilities, sizeof(*Capabilities), &Returned);
    if (Error != ERROR_SUCCESS) return Error;
    if (Returned != sizeof(*Capabilities)) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

DWORD DriverClientGetPolicy(DRIVER_CLIENT *Client, USB_BFF_POLICY_SUMMARY_V3 *Summary)
{
    ULONG Request[2] = { sizeof(Request), USB_BFF_STRUCTURE_VERSION_V3 };
    DWORD Returned = 0;
    DWORD Error = DriverIoctl(Client, IOCTL_USB_BFF_GET_POLICY,
                              Request, sizeof(Request),
                              Summary, sizeof(*Summary), &Returned);
    if (Error != ERROR_SUCCESS) return Error;
    if (Returned != sizeof(*Summary)) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

DWORD DriverClientSetPolicy(DRIVER_CLIENT *Client, const void *Blob, DWORD Size)
{
    return DriverIoctl(Client, IOCTL_USB_BFF_SET_POLICY, (LPVOID)Blob, Size, NULL, 0, NULL);
}

DWORD DriverClientSetPolicyEx(DRIVER_CLIENT *Client, const void *Blob, DWORD Size, ULONG Flags)
{
    PUSB_BFF_POLICY_HEADER_V2 Policy;
    PVOID Copy;
    DWORD Error;

    if (Blob == NULL || Size < FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules)) return ERROR_INVALID_DATA;
    Copy = malloc(Size);
    if (Copy == NULL) return ERROR_OUTOFMEMORY;
    CopyMemory(Copy, Blob, Size);
    Policy = (PUSB_BFF_POLICY_HEADER_V2)Copy;
    Policy->Flags = Flags;
    Error = DriverIoctl(Client, IOCTL_USB_BFF_SET_POLICY, Copy, Size, NULL, 0, NULL);
    free(Copy);
    return Error;
}

DWORD DriverClientRemovePolicy(DRIVER_CLIENT *Client)
{
    return DriverIoctl(Client, IOCTL_USB_BFF_REMOVE_POLICY, NULL, 0, NULL, 0, NULL);
}

DWORD DriverClientEnumDevices(DRIVER_CLIENT *Client, PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 *Out)
{
    USB_BFF_ENUM_DEVICES_INPUT_V2 Request = { sizeof(Request), USB_BFF_STRUCTURE_VERSION_V2, 0 };
    const DWORD Header = (DWORD)FIELD_OFFSET(USB_BFF_ENUM_DEVICES_OUTPUT_V2, Entries);
    // The driver never returns more than USB_BFF_MAX_ENUM_ENTRIES entries per call.
    const DWORD Capacity = USB_BFF_MAX_ENUM_ENTRIES;
    DWORD Bytes = Header + Capacity * (DWORD)sizeof(USB_BFF_DEVICE_INFO_V2);
    PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 Buffer;
    DWORD Returned = 0;
    DWORD Error;

    *Out = NULL;
    Buffer = (PUSB_BFF_ENUM_DEVICES_OUTPUT_V2)calloc(1, Bytes);
    if (Buffer == NULL) return ERROR_OUTOFMEMORY;

    Error = DriverIoctl(Client, IOCTL_USB_BFF_ENUM_DEVICES, &Request, sizeof(Request),
                        Buffer, Bytes, &Returned);
    // ERROR_MORE_DATA still delivers a valid header and as many entries as fit.
    if (Error != ERROR_SUCCESS && Error != ERROR_MORE_DATA)
    {
        free(Buffer);
        return Error;
    }

    // Never trust the reply: check the header and that every entry lies inside the data.
    if (Returned < Header ||
        Buffer->HeaderSize != Header ||
        Buffer->Version != USB_BFF_STRUCTURE_VERSION_V2 ||
        Buffer->EntrySize != sizeof(USB_BFF_DEVICE_INFO_V2) ||
        Buffer->ReturnedCount > Capacity ||
        Returned < Header + Buffer->ReturnedCount * Buffer->EntrySize)
    {
        free(Buffer);
        return ERROR_INVALID_DATA;
    }

    *Out = Buffer;
    return ERROR_SUCCESS;
}

DWORD DriverClientGetEvents(DRIVER_CLIENT *Client, ULONGLONG After, DWORD Max,
                            HANDLE StopEvent, PUSB_BFF_GET_EVENTS_OUTPUT_V3 *Out)
{
    USB_BFF_GET_EVENTS_INPUT_V3 Input;
    const DWORD Header = (DWORD)FIELD_OFFSET(USB_BFF_GET_EVENTS_OUTPUT_V3, Entries);
    DWORD BufferSize;
    PUSB_BFF_GET_EVENTS_OUTPUT_V3 Buffer;
    OVERLAPPED Overlapped;
    DWORD Returned = 0;
    DWORD Result;
    HANDLE WaitHandles[2];

    *Out = NULL;
    if (Max > USB_BFF_MAX_EVENTS_PER_CALL) Max = USB_BFF_MAX_EVENTS_PER_CALL;
    BufferSize = Header + Max * (DWORD)sizeof(USB_BFF_EVENT_V3);
    Buffer = (PUSB_BFF_GET_EVENTS_OUTPUT_V3)calloc(1, BufferSize);
    if (Buffer == NULL) return ERROR_OUTOFMEMORY;

    ZeroMemory(&Input, sizeof(Input));
    Input.Size = sizeof(Input);
    Input.Version = USB_BFF_STRUCTURE_VERSION_V3;
    Input.Flags = Max == 0 ? 0 : USB_BFF_GET_EVENTS_WAIT;
    Input.MaxEvents = Max;
    Input.AfterSequence = After;

    ZeroMemory(&Overlapped, sizeof(Overlapped));
    Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Overlapped.hEvent == NULL)
    {
        Result = GetLastError();
        free(Buffer);
        return Result;
    }

    if (!DeviceIoControl(Client->Device, IOCTL_USB_BFF_GET_EVENTS,
                         &Input, sizeof(Input), Buffer, BufferSize,
                         &Returned, &Overlapped) && GetLastError() != ERROR_IO_PENDING)
    {
        Result = GetLastError();
        CloseHandle(Overlapped.hEvent);
        free(Buffer);
        return Result;
    }

    WaitHandles[0] = Overlapped.hEvent;
    WaitHandles[1] = StopEvent;
    Result = WaitForMultipleObjects(2, WaitHandles, FALSE, INFINITE);
    if (Result == WAIT_OBJECT_0 + 1)
    {
        // The buffer must stay valid until the cancelled request has completed.
        CancelIoEx(Client->Device, &Overlapped);
        WaitForSingleObject(Overlapped.hEvent, INFINITE);
        CloseHandle(Overlapped.hEvent);
        free(Buffer);
        return ERROR_OPERATION_ABORTED;
    }

    if (!GetOverlappedResult(Client->Device, &Overlapped, &Returned, TRUE))
    {
        Result = GetLastError();
        CloseHandle(Overlapped.hEvent);
        free(Buffer);
        return Result;
    }
    CloseHandle(Overlapped.hEvent);

    if (Returned < Header ||
        Buffer->HeaderSize != Header ||
        Buffer->Version != USB_BFF_STRUCTURE_VERSION_V3 ||
        Buffer->EntrySize != sizeof(USB_BFF_EVENT_V3) ||
        Buffer->ReturnedCount > Max ||
        Returned < Header + Buffer->ReturnedCount * Buffer->EntrySize)
    {
        free(Buffer);
        return ERROR_INVALID_DATA;
    }

    *Out = Buffer;
    return ERROR_SUCCESS;
}
