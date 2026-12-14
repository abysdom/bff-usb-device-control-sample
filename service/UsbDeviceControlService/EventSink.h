#pragma once

#include <windows.h>
#include <winioctl.h>
#include "..\..\shared\UsbBffProtocol.h"

// Sink abstraction (M3-Design D9): a vendor can replace the JSON Lines sink with its own.
typedef struct _EVENT_SINK
{
    DWORD (*Open)(PVOID Ctx);
    VOID  (*Write)(PVOID Ctx, const GUID *LoadId, const USB_BFF_EVENT_V3 *Event);
    // Service-generated records: "snapshot" (Value = device count) and "events_lost"
    // (Value = number of lost events).
    VOID  (*Note)(PVOID Ctx, const GUID *LoadId, const WCHAR *Type, ULONGLONG Value);
    // One inventory entry of a snapshot.
    VOID  (*Device)(PVOID Ctx, const GUID *LoadId, const USB_BFF_DEVICE_INFO_V2 *Device);
    VOID  (*Close)(PVOID Ctx);
    PVOID Ctx;
} EVENT_SINK;

typedef struct _JSONL_SINK
{
    WCHAR Path[MAX_PATH];
    HANDLE File;
    ULONGLONG Size;
    DWORD MaxBytes;
    DWORD Keep;
} JSONL_SINK;

DWORD JsonlSinkOpen(JSONL_SINK *Sink, const WCHAR *Path, DWORD MaxBytes, DWORD Keep);
void JsonlSinkWrite(JSONL_SINK *Sink, const GUID *LoadId, const USB_BFF_EVENT_V3 *Event);
void JsonlSinkNote(JSONL_SINK *Sink, const GUID *LoadId, const WCHAR *Type, ULONGLONG Value);
void JsonlSinkDevice(JSONL_SINK *Sink, const GUID *LoadId, const USB_BFF_DEVICE_INFO_V2 *Device);
void JsonlSinkClose(JSONL_SINK *Sink);

// Fills Sink with the function table of the JSON Lines implementation. Sink->Ctx = Jsonl.
void JsonlSinkGetInterface(JSONL_SINK *Jsonl, EVENT_SINK *Sink);
