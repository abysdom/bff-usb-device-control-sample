#pragma once

#include <windows.h>

typedef struct _SERVICE_CONFIG
{
    WCHAR PolicyPath[MAX_PATH];
    WCHAR EventLogPath[MAX_PATH];
    DWORD EventLogMaxBytes;
    DWORD EventLogKeep;
    DWORD ReconnectMaxMs;
} SERVICE_CONFIG;

DWORD ConfigLoad(SERVICE_CONFIG *Config);
