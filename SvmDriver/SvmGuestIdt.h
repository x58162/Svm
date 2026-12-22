#pragma once

#include <ntddk.h>
#include "SvmGuestMemory.h"
#include "SvmVmcb.h"

#define SVM_GUEST_IDT_ENTRY_COUNT 256
#define SVM_GUEST_IDT_LIMIT       ((SVM_GUEST_IDT_ENTRY_COUNT * 16) - 1)
#define SVM_GUEST_EXCEPTION_STUB_BASE 0x200ULL

#pragma pack(push, 1)
typedef struct _SVM_GUEST_IDT_GATE64
{
    USHORT OffsetLow;
    USHORT Selector;
    UCHAR Ist;
    UCHAR Attributes;
    USHORT OffsetMiddle;
    ULONG OffsetHigh;
    ULONG Reserved;
} SVM_GUEST_IDT_GATE64, *PSVM_GUEST_IDT_GATE64;
#pragma pack(pop)

C_ASSERT(sizeof(SVM_GUEST_IDT_GATE64) == 16);
C_ASSERT(SVM_GUEST_IDT_ENTRY_COUNT * sizeof(SVM_GUEST_IDT_GATE64) == SVM_GUEST_PAGE_SIZE);
C_ASSERT(SVM_GUEST_EXCEPTION_STUB_BASE + (SVM_GUEST_IDT_ENTRY_COUNT * 12) + 6 <= SVM_GUEST_PAGE_SIZE);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestIdtBuildAndVerify(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT GuestMemory,
    _Inout_ PSVM_VMCB Vmcb
    );
