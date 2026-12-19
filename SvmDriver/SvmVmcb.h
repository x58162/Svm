#pragma once

#include <ntddk.h>

#define SVM_VMCB_PAGE_SIZE  0x1000
#define SVM_VMCB_PAGE_ALIGN 0x1000

// Opaque 4 KB page for the allocation/communication milestone.
// Architectural fields are intentionally not exposed until each offset
// has been checked against the AMD APM revision used by this project.
typedef struct DECLSPEC_ALIGN(0x1000) _SVM_VMCB
{
    UCHAR Data[SVM_VMCB_PAGE_SIZE];

} SVM_VMCB, *PSVM_VMCB;

C_ASSERT(sizeof(SVM_VMCB) == SVM_VMCB_PAGE_SIZE);
C_ASSERT(__alignof(SVM_VMCB) == SVM_VMCB_PAGE_ALIGN);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbAllocate(
    _Out_ PSVM_VMCB* Vmcb,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmVmcbFree(
    _In_opt_ PSVM_VMCB Vmcb
    );
