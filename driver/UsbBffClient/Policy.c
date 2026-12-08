/*++

Module Name:

    Policy.c

Abstract:

    Stores, validates, atomically replaces, and evaluates the active USB device policy.

--*/

#include "UsbBffClient.h"
#include <ntintsafe.h>
#include "..\..\shared\UsbBffProtocol.h"

typedef struct _USBBFF_POLICY_STORE
{
    WDFWAITLOCK Lock;
    PUSB_BFF_POLICY_HEADER_V2 Current;
    ULONG CurrentSize;
    ULONG Generation;
} USBBFF_POLICY_STORE;

static USBBFF_POLICY_STORE UsbBffPolicy;

static VOID
UsbBffpFreePolicy(
    _In_opt_ PVOID Policy
    )
{
    if (Policy != NULL)
    {
        ExFreePoolWithTag(Policy, USBBFF_TAG);
    }
}

static BOOLEAN
UsbBffpDecisionValid(
    _In_ ULONG Decision
    )
{
    return Decision == USB_BFF_DECISION_ALLOW ||
           Decision == USB_BFF_DECISION_BLOCK ||
           Decision == USB_BFF_DECISION_AUDIT;
}

static BOOLEAN
UsbBffpIsProtected(
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx,
    _Out_ PBOOLEAN IdentityMissing
    )
{
    *IdentityMissing = FALSE;

    // A PDO that no identity source could describe (for example a delete-pending PDO that the
    // hub still reports) cannot be judged: never block it.
    if ((Ctx->IdentityFlags & (USBBFF_ID_SRC_HUB_CONFIG_INFO |
                               USBBFF_ID_SRC_DESCRIPTORS)) == 0)
    {
        *IdentityMissing = TRUE;
        return TRUE;
    }

    if (Ctx->NodeKind == UsbBffNodeHub)
    {
        return TRUE;
    }

    if (!Ctx->Classification.IsComposite)
    {
        return Ctx->Classification.Category == UsbBffCategoryHid;
    }

    if (!(Ctx->IdentityFlags & USBBFF_ID_SRC_DESCRIPTORS))
    {
        *IdentityMissing = TRUE;
        return TRUE;
    }

    if (Ctx->Classification.InterfaceCount == 0 ||
        Ctx->Classification.InterfaceCategoryMask == 0)
    {
        *IdentityMissing = TRUE;
        return TRUE;
    }

    // Use the category mask rather than Interfaces[]: the array is capped at
    // USBBFF_MAX_IFACES, while the mask covers every interface of the device.
    return Ctx->Classification.InterfaceCategoryMask == USBBFF_CAT_MASK(UsbBffCategoryHid);
}

static BOOLEAN
UsbBffpRuleMatches(
    _In_ const USB_BFF_POLICY_RULE_V2 *Rule,
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx,
    _Out_ PBOOLEAN InterfaceMissing
    )
{
    *InterfaceMissing = FALSE;

    if ((Rule->MatchFlags & USB_BFF_MATCH_VID) && Rule->VID != Ctx->Identity.VID)
    {
        return FALSE;
    }

    if ((Rule->MatchFlags & USB_BFF_MATCH_PID) && Rule->PID != Ctx->Identity.PID)
    {
        return FALSE;
    }

    if (Rule->MatchFlags & USB_BFF_MATCH_SERIAL)
    {
        UNICODE_STRING expected;
        UNICODE_STRING actual;
        ULONG expectedChars = 0;
        ULONG actualChars = 0;

        expected.Buffer = (PWCHAR)Rule->Serial;
        while (expectedChars < USB_BFF_MAX_RULE_SERIAL && Rule->Serial[expectedChars] != L'\0')
        {
            expectedChars++;
        }
        expected.Length = (USHORT)(expectedChars * sizeof(WCHAR));
        expected.MaximumLength = expected.Length;

        actual.Buffer = (PWCHAR)Ctx->Identity.Serial;
        while (actualChars < USBBFF_MAX_STRING && Ctx->Identity.Serial[actualChars] != L'\0')
        {
            actualChars++;
        }
        actual.Length = (USHORT)(actualChars * sizeof(WCHAR));
        actual.MaximumLength = actual.Length;

        if (!Ctx->Identity.HasSerial || !RtlEqualUnicodeString(&expected, &actual, TRUE))
        {
            return FALSE;
        }
    }

    if ((Rule->MatchFlags & USB_BFF_MATCH_CATEGORY) &&
        !(Rule->CategoryMask & (1UL << Ctx->Classification.Category)))
    {
        return FALSE;
    }

    // Container must be checked before the interface criterion: a rule that already fails on
    // another criterion must not report "interface data missing".
    if ((Rule->MatchFlags & USB_BFF_MATCH_CONTAINER) &&
        !RtlEqualMemory(&Rule->ContainerId, &Ctx->Identity.ContainerId, sizeof(GUID)))
    {
        return FALSE;
    }

    if (Rule->MatchFlags & USB_BFF_MATCH_INTERFACE_CATEGORY)
    {
        if (Ctx->Classification.IsComposite &&
            !(Ctx->IdentityFlags & USBBFF_ID_SRC_DESCRIPTORS))
        {
            *InterfaceMissing = TRUE;
            return FALSE;
        }

        if ((Ctx->Classification.InterfaceCategoryMask & Rule->InterfaceCategoryMask) == 0)
        {
            return FALSE;
        }
    }

    return TRUE;
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicyInitialize(
    WDFDRIVER Driver
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;

    PAGED_CODE();

    UsbBffPolicy.Current = NULL;
    UsbBffPolicy.CurrentSize = 0;
    UsbBffPolicy.Generation = 0;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Driver;
    return WdfWaitLockCreate(&attributes, &UsbBffPolicy.Lock);
}

_Use_decl_annotations_
VOID
UsbBffPolicyEvaluate(
    const USBBFF_DEVICE_CONTEXT *Ctx,
    PUSBBFF_POLICY_RESULT Result
    )
{
    const USB_BFF_POLICY_HEADER_V2 *policy;
    ULONG bestIndex = MAXULONG;
    ULONG bestPriority = 0;
    ULONG i;
    BOOLEAN interfaceMissing = FALSE;
    BOOLEAN protectedDevice;
    BOOLEAN identityMissing;
    ULONG decision;
    ULONG reason = USB_BFF_REASON_NO_POLICY;
    ULONG reasonCode = 0;
    BOOLEAN enforced = FALSE;

    PAGED_CODE();
    RtlZeroMemory(Result, sizeof(*Result));

    WdfWaitLockAcquire(UsbBffPolicy.Lock, NULL);
    policy = UsbBffPolicy.Current;

    if (policy == NULL)
    {
        decision = (UsbBffNoPolicyDecision == USB_BFF_DECISION_AUDIT) ?
            USB_BFF_DECISION_AUDIT : USB_BFF_DECISION_ALLOW;
    }
    else
    {
        decision = policy->DefaultDecision;
        reason = USB_BFF_REASON_DEFAULT;
        reasonCode = policy->DefaultReasonCode;

        for (i = 0; i < policy->RuleCount; i++)
        {
            BOOLEAN missing;
            const USB_BFF_POLICY_RULE_V2 *rule = &policy->Rules[i];
            BOOLEAN matches = UsbBffpRuleMatches(rule, Ctx, &missing);

            if (!matches)
            {
                interfaceMissing |= missing;
                continue;
            }

            if (bestIndex == MAXULONG || rule->Priority < bestPriority)
            {
                bestPriority = rule->Priority;
                bestIndex = i;
            }
        }

        if (bestIndex != MAXULONG)
        {
            const USB_BFF_POLICY_RULE_V2 *rule = &policy->Rules[bestIndex];
            decision = rule->Decision;
            reason = USB_BFF_REASON_RULE;
            reasonCode = rule->ReasonCode;
        }
        else if (interfaceMissing)
        {
            decision = policy->IdentityUnavailableDecision;
            reason = USB_BFF_REASON_IDENTITY_UNAVAILABLE;
        }
    }

    protectedDevice = UsbBffpIsProtected(Ctx, &identityMissing);
    if (decision == USB_BFF_DECISION_BLOCK && protectedDevice)
    {
        BOOLEAN override = FALSE;

        if (policy != NULL && bestIndex != MAXULONG)
        {
            override = (policy->Rules[bestIndex].RuleFlags &
                        USB_BFF_RULE_OVERRIDE_PROTECTED) != 0;
        }

        if (!override)
        {
            decision = USB_BFF_DECISION_ALLOW;
            reason = identityMissing ? USB_BFF_REASON_IDENTITY_UNAVAILABLE :
                                       USB_BFF_REASON_PROTECTED;
        }
    }

    if (decision == USB_BFF_DECISION_BLOCK)
    {
        if (policy != NULL && policy->Mode == USB_BFF_MODE_AUDIT_ONLY)
        {
            reason = USB_BFF_REASON_AUDIT_ONLY;
        }
        else if (!UsbBffEnableEnforcement)
        {
            reason = USB_BFF_REASON_ENFORCEMENT_OFF;
        }
        else
        {
            enforced = TRUE;
        }
    }

    Result->Decision = (USBBFF_DECISION)decision;
    Result->Reason = (USBBFF_REASON)reason;
    Result->ReasonCode = reasonCode;
    Result->RuleIndex = bestIndex;
    Result->Enforced = enforced;
    if (policy != NULL)
    {
        Result->PolicyId = policy->PolicyId;
        Result->PolicyVersion = policy->PolicyVersion;
        Result->HideBlockedDevices = policy->HideBlockedDevices ? TRUE : FALSE;
        Result->RevokeMode = policy->RevokeMode;
        Result->CompositeBlockAction = policy->CompositeBlockAction;
    }
    WdfWaitLockRelease(UsbBffPolicy.Lock);
}

_Use_decl_annotations_
NTSTATUS
UsbBffPolicySet(
    const VOID *Input,
    ULONG InputLength
    )
{
    const USB_BFF_POLICY_HEADER_V2 *source = (const USB_BFF_POLICY_HEADER_V2 *)Input;
    PUSB_BFF_POLICY_HEADER_V2 copy;
    PUSB_BFF_POLICY_HEADER_V2 old;
    SIZE_T rulesBytes;
    SIZE_T expectedSize;
    ULONG i;
    NTSTATUS status;

    PAGED_CODE();

    if (Input == NULL || InputLength < (ULONG)FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules) ||
        InputLength > USB_BFF_MAX_POLICY_SIZE)
    {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    if (source->Size != InputLength || source->Version != USB_BFF_STRUCTURE_VERSION_V2 ||
        (source->Flags & ~USB_BFF_SET_POLICY_FORCE) != 0)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (source->RuleCount > USB_BFF_MAX_RULES ||
        source->Mode > USB_BFF_MODE_ENFORCE ||
        !UsbBffpDecisionValid(source->DefaultDecision) ||
        !UsbBffpDecisionValid(source->IdentityUnavailableDecision) ||
        source->RevokeMode > USB_BFF_REVOKE_CYCLE_PORT ||
        source->CompositeBlockAction > USB_BFF_COMPOSITE_REVOKE ||
        source->HideBlockedDevices > 1)
    {
        return STATUS_INVALID_PARAMETER;
    }

    status = RtlSizeTMult(source->RuleCount, sizeof(USB_BFF_POLICY_RULE_V2), &rulesBytes);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    status = RtlSizeTAdd(FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules), rulesBytes, &expectedSize);
    if (!NT_SUCCESS(status) || expectedSize != InputLength)
    {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    for (i = 0; i < source->RuleCount; i++)
    {
        const USB_BFF_POLICY_RULE_V2 *rule = &source->Rules[i];
        SIZE_T serialChars;
        ULONG validCategoryMask = (1UL << UsbBffCategoryMax) - 1;

        if (rule->Size != sizeof(*rule) ||
            rule->MatchFlags == 0 ||
            (rule->MatchFlags & ~USB_BFF_MATCH_ALL) != 0 ||
            (rule->RuleFlags & ~USB_BFF_RULE_OVERRIDE_PROTECTED) != 0 ||
            !UsbBffpDecisionValid(rule->Decision) ||
            ((rule->RuleFlags & USB_BFF_RULE_OVERRIDE_PROTECTED) &&
             (rule->MatchFlags & (USB_BFF_MATCH_CATEGORY |
                                  USB_BFF_MATCH_INTERFACE_CATEGORY))))
        {
            return STATUS_INVALID_PARAMETER;
        }

        if (((rule->MatchFlags & USB_BFF_MATCH_CATEGORY) && rule->CategoryMask == 0) ||
            ((rule->MatchFlags & USB_BFF_MATCH_INTERFACE_CATEGORY) &&
             rule->InterfaceCategoryMask == 0) ||
            (rule->CategoryMask & ~validCategoryMask) != 0 ||
            (rule->InterfaceCategoryMask & ~validCategoryMask) != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }

        for (serialChars = 0; serialChars < USB_BFF_MAX_RULE_SERIAL; serialChars++)
        {
            if (rule->Serial[serialChars] == L'\0')
            {
                break;
            }
            if ((rule->MatchFlags & USB_BFF_MATCH_SERIAL) &&
                (rule->Serial[serialChars] == L'*' || rule->Serial[serialChars] == L'?'))
            {
                return STATUS_INVALID_PARAMETER;
            }
        }
        if (serialChars == USB_BFF_MAX_RULE_SERIAL ||
            ((rule->MatchFlags & USB_BFF_MATCH_SERIAL) != 0 && serialChars == 0))
        {
            return STATUS_INVALID_PARAMETER;
        }
    }

    copy = (PUSB_BFF_POLICY_HEADER_V2)UsbBffAllocPagedZero(InputLength);
    if (copy == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(copy, Input, InputLength);

    // Stamp the acceptance time when the sender did not provide an effective time.
    if (copy->EffectiveTime100ns == 0)
    {
        LARGE_INTEGER now;

        KeQuerySystemTime(&now);
        copy->EffectiveTime100ns = (ULONGLONG)now.QuadPart;
    }

    WdfWaitLockAcquire(UsbBffPolicy.Lock, NULL);
    old = UsbBffPolicy.Current;
    if (old != NULL &&
        copy->PolicyVersion < old->PolicyVersion &&
        !(copy->Flags & USB_BFF_SET_POLICY_FORCE))
    {
        WdfWaitLockRelease(UsbBffPolicy.Lock);
        UsbBffpFreePolicy(copy);
        return STATUS_REVISION_MISMATCH;
    }

    UsbBffPolicy.Current = copy;
    UsbBffPolicy.CurrentSize = InputLength;
    UsbBffPolicy.Generation++;
    WdfWaitLockRelease(UsbBffPolicy.Lock);
    UsbBffpFreePolicy(old);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
UsbBffPolicyRemove(
    VOID
    )
{
    PUSB_BFF_POLICY_HEADER_V2 old;

    PAGED_CODE();

    // Unload can run after a DriverEntry that failed before the lock was created.
    if (UsbBffPolicy.Lock == NULL)
    {
        return;
    }

    WdfWaitLockAcquire(UsbBffPolicy.Lock, NULL);
    old = UsbBffPolicy.Current;
    UsbBffPolicy.Current = NULL;
    UsbBffPolicy.CurrentSize = 0;
    UsbBffPolicy.Generation++;
    WdfWaitLockRelease(UsbBffPolicy.Lock);
    UsbBffpFreePolicy(old);
}

_Use_decl_annotations_
VOID
UsbBffPolicyGetSummary(
    PVOID Summary
    )
{
    PUSB_BFF_POLICY_SUMMARY_V2 out = (PUSB_BFF_POLICY_SUMMARY_V2)Summary;
    const USB_BFF_POLICY_HEADER_V2 *policy;

    PAGED_CODE();
    RtlZeroMemory(out, sizeof(*out));
    out->Size = sizeof(*out);
    out->Version = USB_BFF_STRUCTURE_VERSION_V2;

    WdfWaitLockAcquire(UsbBffPolicy.Lock, NULL);
    policy = UsbBffPolicy.Current;
    if (policy != NULL)
    {
        out->Present = 1;
        out->PolicyId = policy->PolicyId;
        out->PolicyVersion = policy->PolicyVersion;
        out->Mode = policy->Mode;
        out->RuleCount = policy->RuleCount;
        out->EffectiveTime100ns = policy->EffectiveTime100ns;
    }
    WdfWaitLockRelease(UsbBffPolicy.Lock);
}
