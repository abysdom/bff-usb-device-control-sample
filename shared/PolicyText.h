#pragma once

#include <windows.h>
#include <winioctl.h>
#include "UsbBffProtocol.h"

typedef struct _POLICY_TEXT_ERROR
{
    DWORD Line;
    WCHAR Message[128];
} POLICY_TEXT_ERROR;

DWORD PolicyTextParse(
    _In_z_ const WCHAR *Text,
    _Outptr_ PVOID *Buffer,
    _Out_ PDWORD Size,
    _Out_ POLICY_TEXT_ERROR *Error);

DWORD PolicyTextLoadFile(
    _In_z_ const WCHAR *Path,
    _Outptr_ PVOID *Buffer,
    _Out_ PDWORD Size,
    _Out_ POLICY_TEXT_ERROR *Error);
