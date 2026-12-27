#pragma once

#include <ntddk.h>
#include "SvmNpt.h"

#define SVM_VMCB_PAGE_SIZE  0x1000
#define SVM_VMCB_PAGE_ALIGN 0x1000

// AMD VMCB intercept layout: four 16-bit CR/DR masks, then 32-bit
// exception, Misc1, and Misc2 masks at offsets 0x008, 0x00C, and 0x010.
#define SVM_VMCB_INTERCEPT_INTR_MISC1    (1u << 0)
#define SVM_VMCB_INTERCEPT_NMI_MISC1     (1u << 1)
#define SVM_VMCB_INTERCEPT_HLT_MISC1     (1u << 24)
#define SVM_VMCB_INTERCEPT_IOIO_MISC1    (1u << 27)
#define SVM_VMCB_INTERCEPT_MSR_MISC1     (1u << 28)
#define SVM_VMCB_INTERCEPT_VMRUN_MISC2   (1u << 0)
#define SVM_VMCB_INTERCEPT_VMMCALL_MISC2 (1u << 1)
#define SVM_VMCB_INTERCEPT_ALL_EXCEPTIONS 0xFFFFFFFFu

// AMD SVM architectural VMEXIT codes used by the isolated smoke test.
#define SVM_EXIT_HLT                0x0000000000000078ULL
#define SVM_EXIT_NPF                0x0000000000000400ULL
#define SVM_NPF_INFO1_PRESENT       (1ULL << 0)
#define SVM_NPF_INFO1_WRITE         (1ULL << 1)
#define SVM_EXIT_VMMCALL            0x0000000000000081ULL
#define SVM_GUEST_VMMCALL_SIGNATURE 0x314D5653UL /* "SVM1" */

//
// AMD64 APM Volume 2, Publication 24593, Revision 3.39,
// Appendix B: Tables B-1 and B-2.
//
// All reserved bytes are explicitly represented so the compiler cannot
// silently move architectural fields. Newly allocated VMCBs are zeroed
// by SvmVmcbAllocate before any field is used.
//

typedef struct _SVM_VMCB_SEGMENT
{
    USHORT Selector;       // +0x00
    USHORT Attributes;     // +0x02
    ULONG  Limit;          // +0x04
    ULONG64 Base;          // +0x08
} SVM_VMCB_SEGMENT, *PSVM_VMCB_SEGMENT;

C_ASSERT(sizeof(SVM_VMCB_SEGMENT) == 0x10);

typedef struct _SVM_VMCB_CONTROL_AREA
{
    USHORT InterceptCrRead;             // 0x000
    USHORT InterceptCrWrite;            // 0x002
    USHORT InterceptDrRead;             // 0x004
    USHORT InterceptDrWrite;            // 0x006
    ULONG InterceptExceptions;          // 0x008
    ULONG InterceptMisc1;               // 0x00C
    ULONG InterceptMisc2;               // 0x010
    UCHAR Reserved014[0x28];            // 0x014 - 0x03B
    USHORT PauseFilterThreshold;        // 0x03C
    USHORT PauseFilterCount;            // 0x03E

    ULONG64 IopmBasePa;                 // 0x040
    ULONG64 MsrpmBasePa;                // 0x048
    ULONG64 TscOffset;                  // 0x050
    ULONG GuestAsid;                   // 0x058
    UCHAR TlbControl;                   // 0x05C
    UCHAR Reserved05D[3];               // 0x05D - 0x05F
    ULONG64 VirtualInterruptControl;    // 0x060
    ULONG64 InterruptShadow;            // 0x068
    ULONG64 ExitCode;                  // 0x070
    ULONG64 ExitInfo1;                 // 0x078
    ULONG64 ExitInfo2;                 // 0x080
    ULONG64 ExitInterruptInfo;         // 0x088
    ULONG64 NestedControl;             // 0x090
    ULONG64 AvicApicBar;               // 0x098
    ULONG64 GhcbGuestPhysicalAddress;  // 0x0A0
    ULONG64 EventInjection;            // 0x0A8
    ULONG64 NestedCr3;                 // 0x0B0
    ULONG64 LbrVirtualizationControl;  // 0x0B8
    ULONG VmcbCleanBits;               // 0x0C0
    ULONG Reserved0C4;                 // 0x0C4
    ULONG64 NextRip;                   // 0x0C8
    UCHAR GuestInstructionLength;      // 0x0D0
    UCHAR GuestInstructionBytes[15];   // 0x0D1 - 0x0DF
    ULONG64 AvicBackingPage;           // 0x0E0
    UCHAR Reserved0E8[8];              // 0x0E8 - 0x0EF
    ULONG64 AvicLogicalTable;          // 0x0F0
    ULONG64 AvicPhysicalTable;         // 0x0F8
    UCHAR Reserved100[8];              // 0x100 - 0x107
    ULONG64 VmsaPointer;         // 0x108
    ULONG64 VmGExitRax;                // 0x110
    UCHAR VmGExitCpl;                  // 0x118
    UCHAR Reserved119[7];              // 0x119 - 0x11F
    UCHAR Reserved120[0x2C0];          // 0x120 - 0x3DF
    UCHAR HostReserved3E0[0x20];       // 0x3E0 - 0x3FF
} SVM_VMCB_CONTROL_AREA, *PSVM_VMCB_CONTROL_AREA;

C_ASSERT(sizeof(SVM_VMCB_CONTROL_AREA) == 0x400);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptCrRead) == 0x000);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptCrWrite) == 0x002);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptDrRead) == 0x004);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptDrWrite) == 0x006);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptExceptions) == 0x008);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptMisc1) == 0x00C);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, InterceptMisc2) == 0x010);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, Reserved014) == 0x014);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, IopmBasePa) == 0x040);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, GuestAsid) == 0x058);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, ExitCode) == 0x070);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, NestedControl) == 0x090);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, NestedCr3) == 0x0B0);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, NextRip) == 0x0C8);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, VmsaPointer) == 0x108);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_CONTROL_AREA, HostReserved3E0) == 0x3E0);

typedef struct _SVM_VMCB_STATE_SAVE_AREA
{
    SVM_VMCB_SEGMENT Es;                // 0x000
    SVM_VMCB_SEGMENT Cs;                // 0x010
    SVM_VMCB_SEGMENT Ss;                // 0x020
    SVM_VMCB_SEGMENT Ds;                // 0x030
    SVM_VMCB_SEGMENT Fs;                // 0x040
    SVM_VMCB_SEGMENT Gs;                // 0x050
    SVM_VMCB_SEGMENT Gdtr;              // 0x060
    SVM_VMCB_SEGMENT Ldtr;              // 0x070
    SVM_VMCB_SEGMENT Idtr;              // 0x080
    SVM_VMCB_SEGMENT Tr;                // 0x090

    UCHAR Reserved0A0[0x2B];            // 0x0A0 - 0x0CA
    UCHAR Cpl;                          // 0x0CB
    ULONG Reserved0CC;                  // 0x0CC - 0x0CF
    ULONG64 Efer;                       // 0x0D0
    UCHAR Reserved0D8[0x70];            // 0x0D8 - 0x147

    ULONG64 Cr4;                        // 0x148
    ULONG64 Cr3;                        // 0x150
    ULONG64 Cr0;                        // 0x158
    ULONG64 Dr7;                        // 0x160
    ULONG64 Dr6;                        // 0x168
    ULONG64 Rflags;                     // 0x170
    ULONG64 Rip;                        // 0x178
    UCHAR Reserved180[0x58];            // 0x180 - 0x1D7

    ULONG64 Rsp;                        // 0x1D8
    ULONG64 Scet;                       // 0x1E0
    ULONG64 Ssp;                        // 0x1E8
    ULONG64 IsstAddress;                // 0x1F0
    ULONG64 Rax;                        // 0x1F8
    ULONG64 Star;                       // 0x200
    ULONG64 Lstar;                      // 0x208
    ULONG64 Cstar;                      // 0x210
    ULONG64 Sfmask;                     // 0x218
    ULONG64 KernelGsBase;               // 0x220
    ULONG64 SysenterCs;                 // 0x228
    ULONG64 SysenterEsp;                // 0x230
    ULONG64 SysenterEip;                // 0x238
    ULONG64 Cr2;                        // 0x240
    UCHAR Reserved248[0x20];            // 0x248 - 0x267

    ULONG64 Pat;                        // 0x268
    ULONG64 DebugCtl;                   // 0x270
    ULONG64 BranchFrom;                 // 0x278
    ULONG64 BranchTo;                   // 0x280
    ULONG64 LastExceptionFrom;          // 0x288
    ULONG64 LastExceptionTo;            // 0x290
    ULONG64 DebugExtensionConfig;       // 0x298
    UCHAR Reserved2A0[0x40];            // 0x2A0 - 0x2DF
    ULONG64 SpeculationControl;         // 0x2E0
    UCHAR Reserved2E8[0x388];           // 0x2E8 - 0x66F
    UCHAR LbrStack[0x100];              // 0x670 - 0x76F
    ULONG64 LbrSelect;                  // 0x770
    ULONG64 IbsFetchCtl;                // 0x778
    ULONG64 IbsFetchLinAddr;            // 0x780
    ULONG64 IbsOpCtl;                   // 0x788
    ULONG64 IbsOpRip;                   // 0x790
    ULONG64 IbsOpData;                  // 0x798
    ULONG64 IbsOpData2;                 // 0x7A0
    ULONG64 IbsOpData3;                 // 0x7A8
    ULONG64 IbsDcLinAddr;               // 0x7B0
    ULONG64 BpIbsTgtRip;                // 0x7B8
    ULONG64 IbsExtdCtl;                 // 0x7C0
    UCHAR Reserved7C8[0x438];           // 0x7C8 - 0xBFF
} SVM_VMCB_STATE_SAVE_AREA, *PSVM_VMCB_STATE_SAVE_AREA;

C_ASSERT(sizeof(SVM_VMCB_STATE_SAVE_AREA) == 0xC00);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Cpl) == 0x0CB);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Efer) == 0x0D0);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Cr4) == 0x148);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Rip) == 0x178);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Rsp) == 0x1D8);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Rax) == 0x1F8);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Pat) == 0x268);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, SpeculationControl) == 0x2E0);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, LbrStack) == 0x670);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, LbrSelect) == 0x770);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, IbsFetchCtl) == 0x778);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, IbsExtdCtl) == 0x7C0);
C_ASSERT(FIELD_OFFSET(SVM_VMCB_STATE_SAVE_AREA, Reserved7C8) == 0x7C8);

typedef struct DECLSPEC_ALIGN(0x1000) _SVM_VMCB
{
    SVM_VMCB_CONTROL_AREA Control;       // VMCB offset 0x000
    SVM_VMCB_STATE_SAVE_AREA StateSave;  // VMCB offset 0x400
} SVM_VMCB, *PSVM_VMCB;

C_ASSERT(FIELD_OFFSET(SVM_VMCB, Control) == 0x000);
C_ASSERT(FIELD_OFFSET(SVM_VMCB, StateSave) == 0x400);
C_ASSERT(sizeof(SVM_VMCB) == SVM_VMCB_PAGE_SIZE);
C_ASSERT(__alignof(SVM_VMCB) == SVM_VMCB_PAGE_ALIGN);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmHsaveAllocate(
    _Out_ PVOID* Hsave,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmHsaveFree(
    _In_opt_ PVOID Hsave
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbAllocate(
    _Out_ PSVM_VMCB* Vmcb,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbVerifyLayout(
    _Inout_ PSVM_VMCB Vmcb
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConnectPermissionMaps(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ PVOID Iopm,
    _In_ PHYSICAL_ADDRESS IopmPhysicalAddress,
    _In_ PVOID Msrpm,
    _In_ PHYSICAL_ADDRESS MsrpmPhysicalAddress
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConnectNpt(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ const SVM_NPT_CONTEXT* Npt
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidateNptConnection(
    _In_ const SVM_VMCB* Vmcb,
    _In_ const SVM_NPT_CONTEXT* Npt
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbPrepareGuestStateTemplate(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ ULONG64 GuestCr3,
    _In_ ULONG64 GuestRip,
    _In_ ULONG64 GuestRsp
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidatePreparation(
    _In_ PSVM_VMCB Vmcb,
    _In_ PHYSICAL_ADDRESS VmcbPhysicalAddress,
    _In_ PVOID Hsave,
    _In_ PHYSICAL_ADDRESS HsavePhysicalAddress
    );

#define SVM_IOPM_VALID_BYTES 0x2001
#define SVM_MSRPM_VALID_BYTES 0x1800

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmPermissionMapsInitialize(
    _Inout_ PVOID Iopm,
    _Inout_ PVOID Msrpm
    );

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConfigureInterceptionPolicy(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ ULONG MaxAsid
    );

#define SVM_IOPM_SIZE  0x3000
#define SVM_MSRPM_SIZE 0x2000

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmPermissionMapsAllocate(
    _Out_ PVOID* Iopm,
    _Out_ PHYSICAL_ADDRESS* IopmPhysicalAddress,
    _Out_ PVOID* Msrpm,
    _Out_ PHYSICAL_ADDRESS* MsrpmPhysicalAddress
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmPermissionMapsFree(
    _In_opt_ PVOID Iopm,
    _In_opt_ PVOID Msrpm
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmVmcbReportGuestState(
    _In_ PSVM_VMCB Vmcb
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmVmcbFree(
    _In_opt_ PSVM_VMCB Vmcb
    );


// Raw AMD64 VMRUN primitive. Invoked only by the opt-in single-CPU smoke-test
// IOCTL after per-CPU SVME/VM_HSAVE_PA setup and VMCB pre-entry validation.
#if defined(_M_AMD64)
extern "C" VOID SvmWriteCr2Raw(_In_ ULONG64 Value);
extern "C" VOID SvmVmsaveRaw(_In_ ULONG64 VmcbPhysicalAddress);
extern "C" VOID SvmVmloadRaw(_In_ ULONG64 VmcbPhysicalAddress);
extern "C" VOID SvmVmrunInstructionRaw(
    _In_ ULONG64 VmcbPhysicalAddress,
    _In_ ULONG64 HostCr2,
    _In_ ULONG64 HostStateVmcbPhysicalAddress
    );
extern "C" VOID SvmStgiRaw(VOID);
#endif


// Validate the VMMCALL exit produced by the isolated Guest smoke-test payload.
// This is a post-exit parser only; it does not execute VMRUN.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidateVmmcallExit(
    _In_ const SVM_VMCB* Vmcb,
    _Out_opt_ PULONG64 GuestNextRip
    );
