/*++

Module Name:

    UsbClassification.c

Abstract:

    Pure parsing and classification helpers. No I/O, no pool allocation, no locking.
    Apart from RtlZeroMemory these functions use no kernel services, so they can be
    compiled in a user-mode unit-test project with a stub header.

    Two inputs are supported:
      - Compatible id strings returned by the hub (non-composite path).
      - Raw device/configuration descriptors (composite path, from USBC_START_DEVICE_CALLBACK).

--*/

#include "UsbBffClient.h"

// Descriptor type codes and class codes (kept local; independent of WDK macro names).
#define DESC_TYPE_CONFIGURATION     0x02
#define DESC_TYPE_INTERFACE         0x04
#define DESC_TYPE_IAD               0x0B

#define CLASS_AUDIO                 0x01
#define CLASS_CDC                   0x02
#define CLASS_HID                   0x03
#define CLASS_MASS_STORAGE          0x08
#define CLASS_HUB                   0x09
#define CLASS_WIRELESS_CONTROLLER   0xE0
#define CLASS_MISC                  0xEF

#define CHARS_OF(s)                 ((ULONG)(sizeof(s) / sizeof(WCHAR)) - 1)

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------

static WCHAR
UsbBffpUpper(
    _In_ WCHAR C
    )
{
    return (C >= L'a' && C <= L'z') ? (WCHAR)(C - L'a' + L'A') : C;
}

// Case-insensitive prefix match that also reports the position after the prefix.
static BOOLEAN
UsbBffpMatchPrefix(
    _In_reads_(Len) const WCHAR *S,
    _In_ ULONG                   Len,
    _Inout_ PULONG               Pos,
    _In_ const WCHAR            *Prefix
    )
{
    ULONG p = *Pos;

    while (*Prefix != L'\0')
    {
        if (p >= Len || UsbBffpUpper(S[p]) != UsbBffpUpper(*Prefix))
        {
            return FALSE;
        }
        p++;
        Prefix++;
    }

    *Pos = p;
    return TRUE;
}

static BOOLEAN
UsbBffpParseHex(
    _In_reads_(Len) const WCHAR *S,
    _In_ ULONG                   Len,
    _Inout_ PULONG               Pos,
    _In_ ULONG                   Digits,
    _Out_ PULONG                 Value
    )
{
    ULONG v = 0;
    ULONG p = *Pos;
    ULONG i;

    for (i = 0; i < Digits; i++)
    {
        WCHAR c;
        ULONG d;

        if (p >= Len)
        {
            return FALSE;
        }

        c = UsbBffpUpper(S[p]);
        if (c >= L'0' && c <= L'9')
        {
            d = (ULONG)(c - L'0');
        }
        else if (c >= L'A' && c <= L'F')
        {
            d = (ULONG)(c - L'A') + 10;
        }
        else
        {
            return FALSE;
        }

        v = (v << 4) | d;
        p++;
    }

    *Pos = p;
    *Value = v;
    return TRUE;
}

BOOLEAN
UsbBffStringStartsWithCI(
    _In_reads_(Len) const WCHAR *S,
    _In_ ULONG                   Len,
    _In_ const WCHAR            *Prefix
    )
{
    ULONG pos = 0;
    return UsbBffpMatchPrefix(S, Len, &pos, Prefix);
}

BOOLEAN
UsbBffNextMultiSz(
    _In_reads_(TotalChars) const WCHAR *Base,
    _In_ ULONG                          TotalChars,
    _Inout_ PULONG                      Cursor,
    _Out_ const WCHAR                 **Str,
    _Out_ PULONG                        Len
    )
{
    ULONG start = *Cursor;
    ULONG i;

    *Str = NULL;
    *Len = 0;

    if (start >= TotalChars)
    {
        return FALSE;
    }

    for (i = start; i < TotalChars && Base[i] != L'\0'; i++)
    {
        // Scan to the terminator, never beyond the buffer.
    }

    if (i == start)
    {
        // An empty string terminates a multi-sz list.
        return FALSE;
    }

    *Str = &Base[start];
    *Len = i - start;
    *Cursor = i + 1;
    return TRUE;
}

// ---------------------------------------------------------------------------
// Hardware id parsing
// ---------------------------------------------------------------------------

BOOLEAN
UsbBffParseHardwareId(
    _In_reads_(Len) const WCHAR *Id,
    _In_ ULONG                   Len,
    _Out_ PUSHORT                Vid,
    _Out_ PUSHORT                Pid,
    _Out_ PUSHORT                Rev,
    _Out_ PBOOLEAN               HasRev
    )
{
    ULONG pos = 0;
    ULONG v = 0;
    ULONG p = 0;
    ULONG r = 0;

    *Vid = 0;
    *Pid = 0;
    *Rev = 0;
    *HasRev = FALSE;

    if (!UsbBffpMatchPrefix(Id, Len, &pos, L"USB\\VID_") ||
        !UsbBffpParseHex(Id, Len, &pos, 4, &v) ||
        !UsbBffpMatchPrefix(Id, Len, &pos, L"&PID_") ||
        !UsbBffpParseHex(Id, Len, &pos, 4, &p))
    {
        return FALSE;
    }

    if (UsbBffpMatchPrefix(Id, Len, &pos, L"&REV_") &&
        UsbBffpParseHex(Id, Len, &pos, 4, &r))
    {
        *Rev = (USHORT)r;
        *HasRev = TRUE;
    }

    *Vid = (USHORT)v;
    *Pid = (USHORT)p;
    return TRUE;
}

// ---------------------------------------------------------------------------
// Class -> category mapping
// ---------------------------------------------------------------------------

USBBFF_CATEGORY
UsbBffCategoryFromClass(
    _In_ UCHAR Class,
    _In_ UCHAR SubClass,
    _In_ UCHAR Protocol
    )
{
    switch (Class)
    {
    case CLASS_MASS_STORAGE:
        return UsbBffCategoryMassStorage;

    case CLASS_HID:
        return UsbBffCategoryHid;

    case CLASS_AUDIO:
        return UsbBffCategoryAudio;

    case CLASS_CDC:
        // ECM (0x06), NCM (0x0D) and MBIM (0x0E) are network functions.
        if (SubClass == 0x06 || SubClass == 0x0D || SubClass == 0x0E)
        {
            return UsbBffCategoryNetwork;
        }
        return UsbBffCategoryOther;

    case CLASS_WIRELESS_CONTROLLER:
        // RNDIS over wireless-controller class: E0/01/03.
        if (SubClass == 0x01 && Protocol == 0x03)
        {
            return UsbBffCategoryNetwork;
        }
        return UsbBffCategoryOther;

    case CLASS_MISC:
        // Interface Association Descriptor device: EF/02/01.
        if (SubClass == 0x02 && Protocol == 0x01)
        {
            return UsbBffCategoryComposite;
        }
        return UsbBffCategoryOther;

    case 0x00:
        return UsbBffCategoryUnknown;

    default:
        // Includes hubs (0x09) and vendor specific (0xFF).
        return UsbBffCategoryOther;
    }
}

// ---------------------------------------------------------------------------
// Compatible id based classification
// ---------------------------------------------------------------------------

// Parses "USB\Class_xx[&SubClass_yy[&Prot_zz]]" or the "DevClass_" variant.
// Fields reports how many of class/subclass/protocol were present (1..3).
static BOOLEAN
UsbBffpParseClassId(
    _In_reads_(Len) const WCHAR *Id,
    _In_ ULONG                   Len,
    _Out_ PUCHAR                 Class,
    _Out_ PUCHAR                 SubClass,
    _Out_ PUCHAR                 Protocol,
    _Out_ PULONG                 Fields
    )
{
    ULONG pos = 0;
    ULONG c = 0;
    ULONG s = 0;
    ULONG p = 0;

    *Class = 0;
    *SubClass = 0;
    *Protocol = 0;
    *Fields = 0;

    if (!UsbBffpMatchPrefix(Id, Len, &pos, L"USB\\"))
    {
        return FALSE;
    }

    // "DevClass_" must be tried first because "Class_" is not a prefix of it.
    if (!UsbBffpMatchPrefix(Id, Len, &pos, L"DevClass_") &&
        !UsbBffpMatchPrefix(Id, Len, &pos, L"Class_"))
    {
        return FALSE;
    }

    if (!UsbBffpParseHex(Id, Len, &pos, 2, &c))
    {
        return FALSE;
    }

    *Class = (UCHAR)c;
    *Fields = 1;

    if (UsbBffpMatchPrefix(Id, Len, &pos, L"&SubClass_") &&
        UsbBffpParseHex(Id, Len, &pos, 2, &s))
    {
        *SubClass = (UCHAR)s;
        *Fields = 2;

        if (UsbBffpMatchPrefix(Id, Len, &pos, L"&Prot_") &&
            UsbBffpParseHex(Id, Len, &pos, 2, &p))
        {
            *Protocol = (UCHAR)p;
            *Fields = 3;
        }
    }

    return TRUE;
}

BOOLEAN
UsbBffClassifyFromIds(
    _In_reads_(TotalChars) const WCHAR *CompatibleIds,
    _In_ ULONG                          TotalChars,
    _Out_ USBBFF_CLASSIFICATION        *Out
    )
{
    ULONG cursor = 0;
    const WCHAR *str;
    ULONG len;
    BOOLEAN composite = FALSE;
    BOOLEAN haveClass = FALSE;
    ULONG bestScore = 0;
    UCHAR bestClass = 0;
    UCHAR bestSub = 0;
    UCHAR bestProt = 0;

    RtlZeroMemory(Out, sizeof(*Out));

    while (UsbBffNextMultiSz(CompatibleIds, TotalChars, &cursor, &str, &len))
    {
        UCHAR c, s, p;
        ULONG fields;

        if (len == CHARS_OF(L"USB\\COMPOSITE") &&
            UsbBffStringStartsWithCI(str, len, L"USB\\COMPOSITE"))
        {
            composite = TRUE;
            continue;
        }

        if (UsbBffpParseClassId(str, len, &c, &s, &p, &fields))
        {
            // Prefer ids with a non-zero class, then the most specific id.
            ULONG score = (c != 0 ? 4UL : 0UL) + fields;

            if (!haveClass || score > bestScore)
            {
                haveClass = TRUE;
                bestScore = score;
                bestClass = c;
                bestSub = s;
                bestProt = p;
            }
        }
    }

    Out->DeviceClass = bestClass;
    Out->DeviceSubClass = bestSub;
    Out->DeviceProtocol = bestProt;
    Out->IsComposite = composite;

    if (composite ||
        (bestClass == CLASS_MISC && bestSub == 0x02 && bestProt == 0x01))
    {
        // Per-interface data arrives later through the descriptor path.
        Out->IsComposite = TRUE;
        Out->Category = UsbBffCategoryComposite;
    }
    else if (haveClass)
    {
        USBBFF_CATEGORY cat = UsbBffCategoryFromClass(bestClass, bestSub, bestProt);

        Out->Category = cat;

        // A single-function device: record it as its only interface.
        Out->InterfaceCount = 1;
        Out->Interfaces[0].InterfaceNumber = 0;
        Out->Interfaces[0].FirstInterface = 0;
        Out->Interfaces[0].Class = bestClass;
        Out->Interfaces[0].SubClass = bestSub;
        Out->Interfaces[0].Protocol = bestProt;
        Out->Interfaces[0].Category = (UCHAR)cat;
        Out->InterfaceCategoryMask = USBBFF_CAT_MASK(cat);
    }
    else
    {
        Out->Category = UsbBffCategoryUnknown;
    }

    return composite || haveClass;
}

// ---------------------------------------------------------------------------
// Descriptor based classification (composite path)
// ---------------------------------------------------------------------------

BOOLEAN
UsbBffClassifyFromDescriptors(
    _In_ const USB_DEVICE_DESCRIPTOR        *DeviceDescriptor,
    _In_ const USB_CONFIGURATION_DESCRIPTOR *ConfigurationDescriptor,
    _Out_ USBBFF_CLASSIFICATION             *Out
    )
{
    const UCHAR *p = (const UCHAR *)ConfigurationDescriptor;
    ULONG total;
    ULONG off;
    ULONG ifaceTotal = 0;
    BOOLEAN haveIad = FALSE;
    ULONG iadFirst = 0;
    ULONG iadCount = 0;
    BOOLEAN iadDevice;

    RtlZeroMemory(Out, sizeof(*Out));

    if (DeviceDescriptor == NULL || ConfigurationDescriptor == NULL)
    {
        return FALSE;
    }

    // The configuration descriptor buffer is owned by the caller (usbccgp); its length is only
    // known through wTotalLength, so validate it before walking.
    if (ConfigurationDescriptor->bLength < 9 ||
        ConfigurationDescriptor->bDescriptorType != DESC_TYPE_CONFIGURATION)
    {
        return FALSE;
    }

    total = ConfigurationDescriptor->wTotalLength;
    if (total < ConfigurationDescriptor->bLength || total > USBBFF_MAX_CFG_DESC)
    {
        return FALSE;
    }

    off = ConfigurationDescriptor->bLength;
    while (off + 2 <= total)
    {
        ULONG len = p[off];
        ULONG type = p[off + 1];

        if (len < 2 || off + len > total)
        {
            break;      // malformed tail; keep what has been parsed so far
        }

        if (type == DESC_TYPE_IAD && len >= 8)
        {
            haveIad = TRUE;
            iadFirst = p[off + 2];
            iadCount = p[off + 3];
        }
        else if (type == DESC_TYPE_INTERFACE && len >= 9)
        {
            ULONG number = p[off + 2];
            ULONG alt = p[off + 3];

            // Only alternate setting 0 describes the interface itself.
            if (alt == 0)
            {
                UCHAR cls = p[off + 5];
                UCHAR sub = p[off + 6];
                UCHAR prot = p[off + 7];
                USBBFF_CATEGORY cat = UsbBffCategoryFromClass(cls, sub, prot);

                ifaceTotal++;
                Out->InterfaceCategoryMask |= USBBFF_CAT_MASK(cat);

                if (Out->InterfaceCount < USBBFF_MAX_IFACES)
                {
                    USBBFF_INTERFACE_INFO *info = &Out->Interfaces[Out->InterfaceCount++];

                    info->InterfaceNumber = (UCHAR)number;
                    info->FirstInterface = (UCHAR)number;
                    info->Class = cls;
                    info->SubClass = sub;
                    info->Protocol = prot;
                    info->Category = (UCHAR)cat;

                    if (haveIad && number >= iadFirst && number < iadFirst + iadCount)
                    {
                        info->FirstInterface = (UCHAR)iadFirst;
                    }
                }
            }
        }

        off += len;
    }

    if (ifaceTotal == 0)
    {
        return FALSE;
    }

    Out->DeviceClass = DeviceDescriptor->bDeviceClass;
    Out->DeviceSubClass = DeviceDescriptor->bDeviceSubClass;
    Out->DeviceProtocol = DeviceDescriptor->bDeviceProtocol;

    iadDevice = (Out->DeviceClass == CLASS_MISC &&
                 Out->DeviceSubClass == 0x02 &&
                 Out->DeviceProtocol == 0x01);

    // A device is composite when the device class is deferred to the interfaces and there is
    // more than one function, or when it advertises the IAD device class.
    Out->IsComposite = iadDevice || (Out->DeviceClass == 0x00 && ifaceTotal > 1);

    if (Out->IsComposite)
    {
        Out->Category = UsbBffCategoryComposite;
    }
    else if (Out->DeviceClass != 0x00)
    {
        Out->Category = UsbBffCategoryFromClass(Out->DeviceClass, Out->DeviceSubClass, Out->DeviceProtocol);
    }
    else
    {
        Out->Category = (USBBFF_CATEGORY)Out->Interfaces[0].Category;
    }

    return TRUE;
}
