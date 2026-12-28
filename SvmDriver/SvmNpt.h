#pragma once

#include <ntddk.h>

#define SVM_NPT_PAGE_SIZE       0x1000ULL
#define SVM_NPT_ENTRY_COUNT     512
#define SVM_NPT_ADDRESS_MASK    0x000FFFFFFFFFF000ULL
#define SVM_NPT_PRESENT         0x1ULL
#define SVM_NPT_WRITE           0x2ULL
#define SVM_NPT_USER            0x4ULL
#define SVM_NPT_NO_EXECUTE      (1ULL << 63)
#define SVM_NPT_PERMISSIONS     (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER)
#define SVM_NPT_TEST_GPA        0x0000000012345000ULL

typedef struct DECLSPEC_ALIGN(0x1000) _SVM_NPT_PAGE
{
    ULONG64 Entry[SVM_NPT_ENTRY_COUNT];
} SVM_NPT_PAGE, *PSVM_NPT_PAGE;

C_ASSERT(sizeof(SVM_NPT_PAGE) == SVM_NPT_PAGE_SIZE);
C_ASSERT(__alignof(SVM_NPT_PAGE) == SVM_NPT_PAGE_SIZE);

typedef struct _SVM_NPT_TABLE_ALLOCATION
{
    LIST_ENTRY Link;
    PSVM_NPT_PAGE VirtualAddress;
    PHYSICAL_ADDRESS PhysicalAddress;
} SVM_NPT_TABLE_ALLOCATION, *PSVM_NPT_TABLE_ALLOCATION;

typedef struct _SVM_NPT_CONTEXT
{
    LIST_ENTRY TablePageList;
    PSVM_NPT_PAGE Pml4;
    PHYSICAL_ADDRESS Pml4PhysicalAddress;
    PSVM_NPT_PAGE Pdpt;
    PHYSICAL_ADDRESS PdptPhysicalAddress;
    PSVM_NPT_PAGE Pd;
    PHYSICAL_ADDRESS PdPhysicalAddress;
    PSVM_NPT_PAGE Pt;
    PHYSICAL_ADDRESS PtPhysicalAddress;
    PVOID BackingPage;
    PHYSICAL_ADDRESS BackingPagePhysicalAddress;
    ULONG64 TestGpa;
    ULONG64 ResolvedHpa;
    BOOLEAN Verified;
} SVM_NPT_CONTEXT, *PSVM_NPT_CONTEXT;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmNptBuildAndVerify(
    _Out_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 TestGpa
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmNptMapPage(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS HostPhysicalAddress,
    _In_ ULONG64 EntryFlags
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmNptUnmapPage(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress
    );

NTSTATUS
SvmNptSetPageWrite(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ BOOLEAN EnableWrite
    );

NTSTATUS
SvmNptResolveGpa(
    _In_ const SVM_NPT_CONTEXT* Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _Out_ PULONG64 HostPhysicalAddress,
    _Out_opt_ PULONG64 EffectiveFlags
    );

VOID
SvmNptFree(
    _Inout_ PSVM_NPT_CONTEXT Context
    );
