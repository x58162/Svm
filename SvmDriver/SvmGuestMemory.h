#pragma once

#include <ntddk.h>
#include "SvmNpt.h"

#define SVM_GUEST_PAGE_SIZE       0x1000ULL
#define SVM_GUEST_PAGE_ENTRIES    512
#define SVM_GUEST_ADDRESS_MASK    0x000FFFFFFFFFF000ULL
#define SVM_GUEST_PTE_PRESENT     0x001ULL
#define SVM_GUEST_PTE_WRITE       0x002ULL
#define SVM_GUEST_PTE_USER        0x004ULL
#define SVM_GUEST_PTE_NX          (1ULL << 63)
#define SVM_GUEST_GPA_BASE        0x0000000010000000ULL
#define SVM_GUEST_GPA_STRIDE      0x0000000000100000ULL
#define SVM_GUEST_CODE_GVA        0x0000000000400000ULL
#define SVM_GUEST_STACK_GVA       0x0000000000401000ULL
#define SVM_GUEST_IDT_GVA         0x0000000000402000ULL

// Guest smoke-test payload: MOV EAX, signature; VMMCALL; HLT; short self-loop.
#define SVM_GUEST_TEST_SIGNATURE  0x314D5653UL /* "SVM1" */
#define SVM_GUEST_TEST_PAYLOAD_SIZE 54

typedef struct DECLSPEC_ALIGN(0x1000) _SVM_GUEST_PAGE_TABLE
{
    ULONG64 Entry[SVM_GUEST_PAGE_ENTRIES];
} SVM_GUEST_PAGE_TABLE, *PSVM_GUEST_PAGE_TABLE;

C_ASSERT(sizeof(SVM_GUEST_PAGE_TABLE) == SVM_GUEST_PAGE_SIZE);
C_ASSERT(__alignof(SVM_GUEST_PAGE_TABLE) == SVM_GUEST_PAGE_SIZE);

typedef struct _SVM_GUEST_TABLE_ALLOCATION
{
    LIST_ENTRY Link;
    PSVM_GUEST_PAGE_TABLE VirtualAddress;
    PHYSICAL_ADDRESS HostPhysicalAddress;
    ULONG64 GuestPhysicalAddress;
} SVM_GUEST_TABLE_ALLOCATION, *PSVM_GUEST_TABLE_ALLOCATION;

typedef struct _SVM_GUEST_MEMORY_CONTEXT
{
    PSVM_GUEST_PAGE_TABLE Pml4;
    PSVM_GUEST_PAGE_TABLE Pdpt;
    PSVM_GUEST_PAGE_TABLE Pd;
    PSVM_GUEST_PAGE_TABLE Pt;
    PVOID CodePage;
    PVOID StackPage;
    PVOID IdtPage;
    PVOID TestOriginalPage;
    PVOID TestShadowPage;

    LIST_ENTRY AdditionalTablePages;
    ULONG64 GuestGpaBase;
    ULONG64 NextDynamicGpa;
    ULONG64 Pml4Gpa;
    ULONG64 PdptGpa;
    ULONG64 PdGpa;
    ULONG64 PtGpa;
    BOOLEAN IdentityMap;

    PHYSICAL_ADDRESS Pml4HostPa;
    PHYSICAL_ADDRESS PdptHostPa;
    PHYSICAL_ADDRESS PdHostPa;
    PHYSICAL_ADDRESS PtHostPa;
    PHYSICAL_ADDRESS CodeHostPa;
    PHYSICAL_ADDRESS StackHostPa;
    PHYSICAL_ADDRESS IdtHostPa;
    PHYSICAL_ADDRESS TestOriginalHostPa;
    PHYSICAL_ADDRESS TestShadowHostPa;

    ULONG64 GuestCr3;
    ULONG64 GuestCodeGva;
    ULONG64 GuestStackGva;
    ULONG64 GuestCodeGpa;
    ULONG64 GuestStackGpa;
    ULONG64 GuestIdtGva;
    ULONG64 GuestIdtGpa;
    ULONG64 TestDataGva;
    ULONG64 TestDataGpa;
    ULONG TestExpectedValue;
    ULONG TestReplacementValue;
    BOOLEAN GuestPayloadVerified;
    BOOLEAN Verified;
} SVM_GUEST_MEMORY_CONTEXT, *PSVM_GUEST_MEMORY_CONTEXT;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestMemoryBuildAndVerify(
    _Out_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _In_ ULONG64 GuestGpaBase,
    _In_ BOOLEAN IdentityMap
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestMemoryReserveGpa(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Out_ PULONG64 GuestPhysicalAddress
    );

NTSTATUS
SvmGuestMemoryMapPage(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _In_ ULONG64 GuestVirtualAddress,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS HostPhysicalAddress,
    _In_ ULONG64 EntryFlags
    );

NTSTATUS
SvmGuestMemoryUnmapPage(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _In_ ULONG64 GuestVirtualAddress
    );

NTSTATUS
SvmGuestMemoryVerifyPageMapping(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* Context,
    _In_ const SVM_NPT_CONTEXT* Npt,
    _In_ ULONG64 GuestVirtualAddress,
    _In_ ULONG64 ExpectedGuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS ExpectedHostPhysicalAddress,
    _Out_ PULONG64 ResolvedGuestPhysicalAddress,
    _Out_ PULONG64 ResolvedHostPhysicalAddress
    );

VOID
SvmGuestMemoryFree(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context
    );
