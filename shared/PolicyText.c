#include <windows.h>
#include <stdlib.h>
#include <wchar.h>
#include <errno.h>
#include "PolicyText.h"

static WCHAR *Trim(WCHAR *Text)
{
    WCHAR *End;
    while (*Text == L' ' || *Text == L'\t' || *Text == L'\r' || *Text == L'\n') Text++;
    End = Text + wcslen(Text);
    while (End > Text && (End[-1] == L' ' || End[-1] == L'\t' ||
                          End[-1] == L'\r' || End[-1] == L'\n')) *--End = L'\0';
    return Text;
}

static BOOL ParseNumber(const WCHAR *Text, int Base, ULONG *Value)
{
    WCHAR *End = NULL;
    unsigned long Result;
    errno = 0;
    Result = wcstoul(Text, &End, Base);
    if (errno != 0 || End == Text || *End != L'\0' || Result > 0xffffffffUL) return FALSE;
    *Value = (ULONG)Result;
    return TRUE;
}

static BOOL ParseDecision(const WCHAR *Text, ULONG *Decision)
{
    if (_wcsicmp(Text, L"allow") == 0) *Decision = USB_BFF_DECISION_ALLOW;
    else if (_wcsicmp(Text, L"audit") == 0) *Decision = USB_BFF_DECISION_AUDIT;
    else if (_wcsicmp(Text, L"block") == 0) *Decision = USB_BFF_DECISION_BLOCK;
    else return FALSE;
    return TRUE;
}

static BOOL ParseCategory(const WCHAR *Text, ULONG *Mask)
{
    ULONG Category;
    if (_wcsicmp(Text, L"massstorage") == 0) Category = USB_BFF_CATEGORY_MASS_STORAGE;
    else if (_wcsicmp(Text, L"hid") == 0) Category = USB_BFF_CATEGORY_HID;
    else if (_wcsicmp(Text, L"audio") == 0) Category = USB_BFF_CATEGORY_AUDIO;
    else if (_wcsicmp(Text, L"network") == 0) Category = USB_BFF_CATEGORY_NETWORK;
    else if (_wcsicmp(Text, L"composite") == 0) Category = USB_BFF_CATEGORY_COMPOSITE;
    else if (_wcsicmp(Text, L"other") == 0) Category = USB_BFF_CATEGORY_OTHER;
    else return FALSE;
    *Mask = 1UL << Category;
    return TRUE;
}

static BOOL ParseGuid(const WCHAR *Text, GUID *Guid)
{
    WCHAR Buffer[64];
    const WCHAR *Value = Text;
    unsigned long D1;
    unsigned int D2, D3, D4[8];
    int Fields;
    if (*Value == L'{')
    {
        size_t Length = wcslen(Value);
        if (Length < 2 || Value[Length - 1] != L'}' || Length >= ARRAYSIZE(Buffer)) return FALSE;
        wcscpy_s(Buffer, ARRAYSIZE(Buffer), Value + 1);
        Buffer[Length - 2] = L'\0';
        Value = Buffer;
    }
    if (wcslen(Value) != 36 || Value[8] != L'-' || Value[13] != L'-' ||
        Value[18] != L'-' || Value[23] != L'-') return FALSE;
    Fields = swscanf_s(Value, L"%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
        &D1, &D2, &D3, &D4[0], &D4[1], &D4[2], &D4[3],
        &D4[4], &D4[5], &D4[6], &D4[7]);
    if (Fields != 11) return FALSE;
    Guid->Data1 = (ULONG)D1;
    Guid->Data2 = (USHORT)D2;
    Guid->Data3 = (USHORT)D3;
    for (Fields = 0; Fields < 8; Fields++) Guid->Data4[Fields] = (UCHAR)D4[Fields];
    return TRUE;
}

static void SetError(POLICY_TEXT_ERROR *Error, DWORD Line, const WCHAR *Message)
{
    if (Error == NULL) return;
    Error->Line = Line;
    wcsncpy_s(Error->Message, ARRAYSIZE(Error->Message), Message, _TRUNCATE);
}

static void SetParseMessage(WCHAR *Message, size_t MessageChars, const WCHAR *Format, const WCHAR *Key)
{
    swprintf_s(Message, MessageChars, Format, Key);
}

static BOOL IsPolicyKey(const WCHAR *Key)
{
    return _wcsicmp(Key, L"mode") == 0 ||
           _wcsicmp(Key, L"default") == 0 ||
           _wcsicmp(Key, L"identityunavailable") == 0 ||
           _wcsicmp(Key, L"id") == 0 ||
           _wcsicmp(Key, L"version") == 0 ||
           _wcsicmp(Key, L"revoke") == 0 ||
           _wcsicmp(Key, L"composite") == 0 ||
           _wcsicmp(Key, L"hide") == 0;
}

static DWORD ParseRule(WCHAR *Line, PUSB_BFF_POLICY_RULE_V2 Rule,
                       WCHAR *ErrorMessage, size_t ErrorMessageChars)
{
    WCHAR *Context = NULL;
    WCHAR *Token;
    WCHAR *InvalidKey = NULL;
    BOOL HaveDecision = FALSE;
    ZeroMemory(Rule, sizeof(*Rule));
    Rule->Size = sizeof(*Rule);
    Rule->Decision = USB_BFF_DECISION_ALLOW;
    Token = wcstok_s(Line, L" \t", &Context);
    while ((Token = wcstok_s(NULL, L" \t", &Context)) != NULL)
    {
        WCHAR *Equals = wcschr(Token, L'=');
        WCHAR *Key, *Value;
        ULONG Number;
        if (Equals == NULL)
        {
            wcscpy_s(ErrorMessage, ErrorMessageChars, L"Expected key=value in rule.");
            return ERROR_INVALID_DATA;
        }
        *Equals = L'\0';
        Key = Token;
        Value = Equals + 1;
        InvalidKey = Key;
        if (_wcsicmp(Key, L"priority") == 0)
        {
            if (!ParseNumber(Value, 10, &Rule->Priority)) goto InvalidValue;
        }
        else if (_wcsicmp(Key, L"vid") == 0)
        {
            if (!ParseNumber(Value, 16, &Number) || Number > 0xffff) goto InvalidValue;
            Rule->VID = (USHORT)Number; Rule->MatchFlags |= USB_BFF_MATCH_VID;
        }
        else if (_wcsicmp(Key, L"pid") == 0)
        {
            if (!ParseNumber(Value, 16, &Number) || Number > 0xffff) goto InvalidValue;
            Rule->PID = (USHORT)Number; Rule->MatchFlags |= USB_BFF_MATCH_PID;
        }
        else if (_wcsicmp(Key, L"serial") == 0)
        {
            if (wcslen(Value) == 0 || wcslen(Value) >= USB_BFF_MAX_RULE_SERIAL) goto InvalidValue;
            wcscpy_s(Rule->Serial, ARRAYSIZE(Rule->Serial), Value);
            Rule->MatchFlags |= USB_BFF_MATCH_SERIAL;
        }
        else if (_wcsicmp(Key, L"category") == 0)
        {
            if (!ParseCategory(Value, &Rule->CategoryMask)) goto InvalidValue;
            Rule->MatchFlags |= USB_BFF_MATCH_CATEGORY;
        }
        else if (_wcsicmp(Key, L"interface") == 0 || _wcsicmp(Key, L"interfacecategory") == 0)
        {
            if (!ParseCategory(Value, &Rule->InterfaceCategoryMask)) goto InvalidValue;
            Rule->MatchFlags |= USB_BFF_MATCH_INTERFACE_CATEGORY;
        }
        else if (_wcsicmp(Key, L"container") == 0)
        {
            if (!ParseGuid(Value, &Rule->ContainerId)) goto InvalidValue;
            Rule->MatchFlags |= USB_BFF_MATCH_CONTAINER;
        }
        else if (_wcsicmp(Key, L"decision") == 0)
        {
            if (!ParseDecision(Value, &Rule->Decision)) goto InvalidValue;
            HaveDecision = TRUE;
        }
        else if (_wcsicmp(Key, L"reason") == 0)
        {
            if (!ParseNumber(Value, 10, &Rule->ReasonCode)) goto InvalidValue;
        }
        else if (_wcsicmp(Key, L"override") == 0)
        {
            if (_wcsicmp(Value, L"protected") != 0) goto InvalidValue;
            Rule->RuleFlags |= USB_BFF_RULE_OVERRIDE_PROTECTED;
        }
        else
        {
            SetParseMessage(ErrorMessage, ErrorMessageChars, L"Unknown or invalid rule key '%ls'.", Key);
            return ERROR_INVALID_DATA;
        }
    }
    if (Rule->MatchFlags == 0 || !HaveDecision)
    {
        wcscpy_s(ErrorMessage, ErrorMessageChars,
                 Rule->MatchFlags == 0 ?
                    L"Rule requires at least one match key." :
                    L"Rule requires a decision key.");
        return ERROR_INVALID_DATA;
    }
    return ERROR_SUCCESS;

InvalidValue:
    SetParseMessage(ErrorMessage, ErrorMessageChars, L"Invalid value for rule key '%ls'.", InvalidKey);
    return ERROR_INVALID_DATA;
}

DWORD PolicyTextParse(const WCHAR *Text, PVOID *Buffer, PDWORD Size, POLICY_TEXT_ERROR *Error)
{
    PUSB_BFF_POLICY_HEADER_V2 Policy;
    DWORD Count = 0, LineNumber = 0, Result = ERROR_SUCCESS;
    SIZE_T Capacity = FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) +
                      USB_BFF_MAX_RULES * sizeof(USB_BFF_POLICY_RULE_V2);
    WCHAR *Copy, *Cursor;
    WCHAR ErrorMessage[128];
    if (Error != NULL) ZeroMemory(Error, sizeof(*Error));
    *Buffer = NULL; *Size = 0;
    Copy = _wcsdup(Text);
    if (Copy == NULL) return ERROR_OUTOFMEMORY;
    Policy = (PUSB_BFF_POLICY_HEADER_V2)calloc(1, Capacity);
    if (Policy == NULL) { free(Copy); return ERROR_OUTOFMEMORY; }
    Policy->Size = 0;
    Policy->Version = USB_BFF_STRUCTURE_VERSION_V2;
    Policy->Mode = USB_BFF_MODE_ENFORCE;
    Policy->DefaultDecision = USB_BFF_DECISION_ALLOW;
    Policy->IdentityUnavailableDecision = USB_BFF_DECISION_ALLOW;
    Policy->RevokeMode = USB_BFF_REVOKE_CYCLE_PORT;
    Policy->CompositeBlockAction = USB_BFF_COMPOSITE_FAIL_CALLBACK;
    Policy->HideBlockedDevices = 1;
    Cursor = Copy;
    for (;;)
    {
        WCHAR *LineEnd, *Line, *Equals;
        wcscpy_s(ErrorMessage, ARRAYSIZE(ErrorMessage), L"Invalid policy syntax.");
        LineNumber++;
        Line = Cursor;
        LineEnd = wcschr(Cursor, L'\n');
        if (LineEnd != NULL) { *LineEnd = L'\0'; Cursor = LineEnd + 1; }
        else Cursor = NULL;
        Line = Trim(Line);
        if (*Line == L'\0' || *Line == L'#' || *Line == L';')
        {
            if (Cursor == NULL) break;
            continue;
        }
        if (_wcsnicmp(Line, L"rule ", 5) == 0)
        {
            if (Count == USB_BFF_MAX_RULES)
            {
                Result = ERROR_BUFFER_OVERFLOW;
                wcscpy_s(ErrorMessage, ARRAYSIZE(ErrorMessage), L"Policy has too many rules.");
                break;
            }
            Result = ParseRule(Line, &Policy->Rules[Count],
                               ErrorMessage, ARRAYSIZE(ErrorMessage));
            if (Result != ERROR_SUCCESS) break;
            Count++;
        }
        else
        {
            WCHAR KeyCopy[64];
            Equals = wcschr(Line, L'=');
            if (Equals == NULL)
            {
                Result = ERROR_INVALID_DATA;
                wcscpy_s(ErrorMessage, ARRAYSIZE(ErrorMessage),
                         L"Expected key=value policy setting.");
                break;
            }
            *Equals = L'\0';
            Line = Trim(Line);
            Equals = Trim(Equals + 1);
            wcsncpy_s(KeyCopy, ARRAYSIZE(KeyCopy), Line, _TRUNCATE);
            if (_wcsicmp(Line, L"mode") == 0)
            {
                if (_wcsicmp(Equals, L"enforce") == 0) Policy->Mode = USB_BFF_MODE_ENFORCE;
                else if (_wcsicmp(Equals, L"audit") == 0) Policy->Mode = USB_BFF_MODE_AUDIT_ONLY;
                else Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"default") == 0)
            {
                if (!ParseDecision(Equals, &Policy->DefaultDecision)) Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"identityunavailable") == 0)
            {
                if (!ParseDecision(Equals, &Policy->IdentityUnavailableDecision)) Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"id") == 0)
            {
                if (!ParseGuid(Equals, &Policy->PolicyId)) Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"version") == 0)
            {
                if (!ParseNumber(Equals, 10, &Policy->PolicyVersion)) Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"revoke") == 0)
            {
                if (_wcsicmp(Equals, L"cycleport") == 0) Policy->RevokeMode = USB_BFF_REVOKE_CYCLE_PORT;
                else if (_wcsicmp(Equals, L"disable") == 0) Policy->RevokeMode = USB_BFF_REVOKE_DISABLE;
                else if (_wcsicmp(Equals, L"failed") == 0) Policy->RevokeMode = USB_BFF_REVOKE_FAILED;
                else Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"composite") == 0)
            {
                if (_wcsicmp(Equals, L"failcallback") == 0) Policy->CompositeBlockAction = USB_BFF_COMPOSITE_FAIL_CALLBACK;
                else if (_wcsicmp(Equals, L"revoke") == 0) Policy->CompositeBlockAction = USB_BFF_COMPOSITE_REVOKE;
                else Result = ERROR_INVALID_DATA;
            }
            else if (_wcsicmp(Line, L"hide") == 0)
            {
                if (_wcsicmp(Equals, L"yes") == 0) Policy->HideBlockedDevices = 1;
                else if (_wcsicmp(Equals, L"no") == 0) Policy->HideBlockedDevices = 0;
                else Result = ERROR_INVALID_DATA;
            }
            else
            {
                Result = ERROR_INVALID_DATA;
                SetParseMessage(ErrorMessage, ARRAYSIZE(ErrorMessage),
                                L"Unknown policy key '%ls'.", KeyCopy);
            }
            if (Result != ERROR_SUCCESS && IsPolicyKey(KeyCopy))
            {
                SetParseMessage(ErrorMessage, ARRAYSIZE(ErrorMessage),
                                L"Invalid value for policy key '%ls'.", KeyCopy);
            }
        }
        if (Result != ERROR_SUCCESS) break;
        if (Cursor == NULL) break;
    }
    free(Copy);
    if (Result != ERROR_SUCCESS)
    {
        SetError(Error, LineNumber, ErrorMessage);
        free(Policy);
        return Result;
    }
    Policy->RuleCount = Count;
    Policy->Size = (ULONG)(FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) +
                           Count * sizeof(USB_BFF_POLICY_RULE_V2));
    *Buffer = Policy;
    *Size = Policy->Size;
    return ERROR_SUCCESS;
}

DWORD PolicyTextLoadFile(const WCHAR *Path, PVOID *Buffer, PDWORD Size, POLICY_TEXT_ERROR *Error)
{
    HANDLE File;
    DWORD Length, Read, Result;
    BYTE *Bytes;
    WCHAR *Text;
    if (Error != NULL) ZeroMemory(Error, sizeof(*Error));
    *Buffer = NULL; *Size = 0;
    File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) return GetLastError();
    Length = GetFileSize(File, NULL);
    if (Length == INVALID_FILE_SIZE) { Result = GetLastError(); CloseHandle(File); return Result; }
    if (Length > 1024 * 1024) { CloseHandle(File); return ERROR_FILE_TOO_LARGE; }
    Bytes = (BYTE *)malloc(Length + 4);
    if (Bytes == NULL) { CloseHandle(File); return ERROR_OUTOFMEMORY; }
    ZeroMemory(Bytes, Length + 4);
    if (!ReadFile(File, Bytes, Length, &Read, NULL)) { Result = GetLastError(); CloseHandle(File); free(Bytes); return Result; }
    CloseHandle(File);
    if (Read >= 2 && Bytes[0] == 0xff && Bytes[1] == 0xfe)
    {
        Text = (WCHAR *)(Bytes + 2);
        if (Read == 2) Text[0] = L'\0';
    }
    else if (Read >= 3 && Bytes[0] == 0xef && Bytes[1] == 0xbb && Bytes[2] == 0xbf)
    {
        int Chars = MultiByteToWideChar(CP_UTF8, 0, (char *)(Bytes + 3), (int)(Read - 3), NULL, 0);
        Text = (WCHAR *)calloc((SIZE_T)Chars + 1, sizeof(WCHAR));
        if (Text == NULL) { free(Bytes); return ERROR_OUTOFMEMORY; }
        MultiByteToWideChar(CP_UTF8, 0, (char *)(Bytes + 3), (int)(Read - 3), Text, Chars);
        Result = PolicyTextParse(Text, Buffer, Size, Error);
        free(Text); free(Bytes);
        return Result;
    }
    else
    {
        int Chars = MultiByteToWideChar(CP_UTF8, 0, (char *)Bytes, (int)Read, NULL, 0);
        Text = (WCHAR *)calloc((SIZE_T)Chars + 1, sizeof(WCHAR));
        if (Text == NULL) { free(Bytes); return ERROR_OUTOFMEMORY; }
        MultiByteToWideChar(CP_UTF8, 0, (char *)Bytes, (int)Read, Text, Chars);
        Result = PolicyTextParse(Text, Buffer, Size, Error);
        free(Text); free(Bytes);
        return Result;
    }
    Text[(Read - 2) / sizeof(WCHAR)] = L'\0';
    Result = PolicyTextParse(Text, Buffer, Size, Error);
    free(Bytes);
    return Result;
}
