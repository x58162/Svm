#pragma once

#include <ntddk.h>
#include "SvmGuestMemory.h"
#include "SvmVmcb.h"

// Guest GDT is stored in the unused tail of the read-only guest code page.
// Guest TSS is stored in the unused tail of the writable, NX guest stack page.
#define SVM_GUEST_GDT_GVA  (SVM_GUEST_CODE_GVA + 0x100ULL)
#define SVM_GUEST_TSS_GVA  (SVM_GUEST_STACK_GVA + 0x100ULL)
#define SVM_GUEST_TSS_SIZE 0x68

#pragma pack(push, 1)
typedef struct _SVM_GUEST_TSS64
{
    ULONG32 Reserved0;
    ULONG64 Rsp0;
    ULONG64 Rsp1;
    ULONG64 Rsp2;
    ULONG64 Reserved1;
    ULONG64 Ist1;
    ULONG64 Ist2;
    ULONG64 Ist3;
    ULONG64 Ist4;
    ULONG64 Ist5;
    ULONG64 Ist6;
    ULONG64 Ist7;
    ULONG64 Reserved2;
    USHORT Reserved3;
    USHORT IoMapBase;
} SVM_GUEST_TSS64, *PSVM_GUEST_TSS64;
#pragma pack(pop)

C_ASSERT(sizeof(SVM_GUEST_TSS64) == SVM_GUEST_TSS_SIZE);
C_ASSERT(FIELD_OFFSET(SVM_GUEST_TSS64, Rsp0) == 0x04);
C_ASSERT(FIELD_OFFSET(SVM_GUEST_TSS64, Ist1) == 0x24);
C_ASSERT(FIELD_OFFSET(SVM_GUEST_TSS64, IoMapBase) == 0x66);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestTablesBuildAndVerify(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* GuestMemory,
    _Inout_ PSVM_VMCB Vmcb
    );
