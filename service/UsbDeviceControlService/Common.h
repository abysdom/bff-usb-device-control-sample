#pragma once

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define USB_BFF_SERVICE_NAME L"UsbDeviceControlService"

typedef struct _SERVICE_STATE
{
    HANDLE StopEvent;
    SERVICE_STATUS_HANDLE StatusHandle;
    SERVICE_STATUS Status;
} SERVICE_STATE;

// A service has no console, so the message also goes to the debugger (DbgView / WinDbg).
// TODO(M3 phase 6): write to the Windows event log instead.
static __inline void SvcLog(const WCHAR *Format, ...)
{
    WCHAR Buffer[512];
    WCHAR Line[640];
    va_list Args;
    SYSTEMTIME Time;

    va_start(Args, Format);
    _vsnwprintf_s(Buffer, ARRAYSIZE(Buffer), _TRUNCATE, Format, Args);
    va_end(Args);
    GetLocalTime(&Time);
    _snwprintf_s(Line, ARRAYSIZE(Line), _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u %ls\n",
                 Time.wYear, Time.wMonth, Time.wDay, Time.wHour,
                 Time.wMinute, Time.wSecond, Buffer);
    wprintf(L"%ls", Line);
    OutputDebugStringW(Line);
}
