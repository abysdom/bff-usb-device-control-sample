#include "Config.h"
#include <stdio.h>
#include <wchar.h>

static DWORD ExpandAndCopy(const WCHAR *Value, WCHAR *Out, DWORD OutChars)
{
    DWORD Length = ExpandEnvironmentStringsW(Value, Out, OutChars);
    if (Length == 0) return GetLastError();
    if (Length > OutChars) return ERROR_INSUFFICIENT_BUFFER;
    return ERROR_SUCCESS;
}

DWORD ConfigLoad(SERVICE_CONFIG *Config)
{
    HKEY Key = NULL;
    DWORD Result;
    WCHAR ProgramData[MAX_PATH];
    DWORD Length;
    DWORD Type = REG_SZ;
    WCHAR Value[MAX_PATH];
    DWORD Bytes;

    ZeroMemory(Config, sizeof(*Config));
    Length = GetEnvironmentVariableW(L"ProgramData", ProgramData, ARRAYSIZE(ProgramData));
    if (Length == 0) wcscpy_s(ProgramData, ARRAYSIZE(ProgramData), L"C:\\ProgramData");
    swprintf_s(Config->PolicyPath, ARRAYSIZE(Config->PolicyPath),
               L"%ls\\UsbDeviceControl\\policy.txt", ProgramData);
    swprintf_s(Config->EventLogPath, ARRAYSIZE(Config->EventLogPath),
               L"%ls\\UsbDeviceControl\\events.jsonl", ProgramData);
    Config->EventLogMaxBytes = 8 * 1024 * 1024;
    Config->EventLogKeep = 3;
    Config->ReconnectMaxMs = 60 * 1000;

    Result = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                           L"SOFTWARE\\UsbDeviceControl\\Service",
                           0, KEY_READ, &Key);
    if (Result != ERROR_SUCCESS && Result != ERROR_FILE_NOT_FOUND) return Result;
    if (Key == NULL) return ERROR_SUCCESS;

    Bytes = sizeof(Value) - sizeof(WCHAR);
    if (RegQueryValueExW(Key, L"PolicyPath", NULL, &Type, (BYTE *)Value, &Bytes) == ERROR_SUCCESS &&
        (Type == REG_SZ || Type == REG_EXPAND_SZ) && Bytes % sizeof(WCHAR) == 0)
    {
        Value[Bytes / sizeof(WCHAR)] = L'\0';
        ExpandAndCopy(Value, Config->PolicyPath, ARRAYSIZE(Config->PolicyPath));
    }
    Bytes = sizeof(Value) - sizeof(WCHAR);
    if (RegQueryValueExW(Key, L"EventLogPath", NULL, &Type, (BYTE *)Value, &Bytes) == ERROR_SUCCESS &&
        (Type == REG_SZ || Type == REG_EXPAND_SZ) && Bytes % sizeof(WCHAR) == 0)
    {
        Value[Bytes / sizeof(WCHAR)] = L'\0';
        ExpandAndCopy(Value, Config->EventLogPath, ARRAYSIZE(Config->EventLogPath));
    }
    Bytes = sizeof(DWORD);
    RegQueryValueExW(Key, L"EventLogMaxBytes", NULL, &Type, (BYTE *)&Config->EventLogMaxBytes, &Bytes);
    Bytes = sizeof(DWORD);
    RegQueryValueExW(Key, L"EventLogKeep", NULL, &Type, (BYTE *)&Config->EventLogKeep, &Bytes);
    Bytes = sizeof(DWORD);
    RegQueryValueExW(Key, L"ReconnectMaxMs", NULL, &Type, (BYTE *)&Config->ReconnectMaxMs, &Bytes);
    if (Config->ReconnectMaxMs == 0) Config->ReconnectMaxMs = 60 * 1000;
    RegCloseKey(Key);
    return ERROR_SUCCESS;
}
