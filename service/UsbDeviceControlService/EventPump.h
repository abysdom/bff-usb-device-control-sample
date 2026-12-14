#pragma once

#include <windows.h>
#include "Config.h"

DWORD EventPumpStart(HANDLE StopEvent, const SERVICE_CONFIG *Config);
