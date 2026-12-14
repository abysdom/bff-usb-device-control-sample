#pragma once

#include <windows.h>

#define USB_BFF_SERVICE_PIPE_NAME       L"\\\\.\\pipe\\UsbDeviceControlService"
#define USB_BFF_SERVICE_PROTOCOL        1
#define USB_BFF_SERVICE_MAX_MESSAGE     (128 * 1024)

#define USB_BFF_SVC_GET_STATUS          1
#define USB_BFF_SVC_ENUM_DEVICES        2
#define USB_BFF_SVC_POLICY_APPLY        3
#define USB_BFF_SVC_POLICY_CLEAR        4
#define USB_BFF_SVC_EVENTS_AFTER        5

#pragma pack(push, 4)

typedef struct _USB_BFF_SVC_REQUEST
{
    ULONG Size;
    ULONG Version;
    ULONG Command;
    ULONG Flags;
    ULONGLONG Argument;
    ULONG TimeoutMs;
    ULONG PayloadSize;
} USB_BFF_SVC_REQUEST;

typedef struct _USB_BFF_SVC_RESPONSE
{
    ULONG Size;
    ULONG Version;
    ULONG Command;
    ULONG Win32Error;
    ULONG PayloadSize;
} USB_BFF_SVC_RESPONSE;

#pragma pack(pop)
