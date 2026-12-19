
#pragma once

#include <ntddk.h>

#define SVM_VMCB_SIZE       0x1000
#define SVM_VMCB_ALIGNMENT  0x1000

#define SVM_VMCB_CONTROL_SIZE 0x400
#define SVM_VMCB_STATE_SIZE   0xC00

#pragma pack(push, 1)

// ============================================================
// VMCB Control Area
// Size: 0x400 bytes
// AMD APM Volume 2, Appendix B, Table B-1
// ============================================================

typedef struct _SVM_VMCB_CONTROL
{
    // 0x000 - 0x017
    ULONG InterceptCr;
    ULONG InterceptDr;
    ULONG InterceptException;
    ULONG InterceptMisc1;
    ULONG InterceptMisc2;
    ULONG InterceptMisc3;

    // 0x018 - 0x03B
    UCHAR Reserved018[0x24];

    // 0x03C - 0x03F
    USHORT PauseFilterThreshold;
    USHORT PauseFilterCount;

    // 0x040 - 0x057
    ULONG64 IopmBasePa;
    ULONG64 MsrpmBasePa;
    ULONG64 TscOffset;

    // 0x058 - 0x05F
    ULONG Asid;
    UCHAR TlbControl;
    UCHAR Reserved05D[3];

    // 0x060 - 0x067
    ULONG64 VIntrCtrl;

    // 0x068 - 0x06F
    ULONG64 InterruptShadow;

    // 0x070 - 0x08F
    ULONG64 ExitCode;
    ULONG64 ExitInfo1;
    ULONG64 ExitInfo2;
    ULONG64 ExitIntInfo;

    // 0x090 - 0x0BF
    ULONG64 NestedControl;
    ULONG64 AvicApicBar;
    ULONG64 GhcbGuestPhysicalAddress;
    ULONG64 EventInj;
    ULONG64 NCr3;
    ULONG64 LbrVirtualizationEnable;

    // 0x0C0 - 0x0C7
    ULONG VmcbCleanBits;
    ULONG Reserved0C4;

    // 0x0C8 - 0x0CF
    ULONG64 NRip;

    // 0x0D0 - 0x0DF
    UCHAR InstructionBytes[16];

    // 0x0E0 - 0x0E7
    ULONG64 AvicApicBackingPage;

    // 0x0E8 - 0x0EF
    UCHAR Reserved0E8[8];

    // 0x0F0 - 0x0F7
    ULONG64 AvicLogicalTable;

    // 0x0F8 - 0x0FF
    ULONG64 AvicPhysicalTable;

    // 0x100 - 0x107
    UCHAR Reserved100[8];

    // 0x108 - 0x10F
    ULONG64 VmsaPointer;

    // 0x110 - 0x117
    ULONG64 VmGexitRax;

    // 0x118 - 0x11F
    UCHAR VmGexitCpl;
    UCHAR Reserved119[7];

    // 0x120 - 0x3DF
    UCHAR Reserved120[0x2C0];

    // 0x3E0 - 0x3FF
    UCHAR HostReserved[0x20];

} SVM_VMCB_CONTROL, * PSVM_VMCB_CONTROL;


// ============================================================
// VMCB State Save Area
// Size: 0xC00 bytes
// Starts at VMCB offset 0x400
//
// This is intentionally opaque at this stage.
// We will define individual architectural fields separately.
// ============================================================

typedef struct _SVM_VMCB_STATE
{
    UCHAR Data[SVM_VMCB_STATE_SIZE];

} SVM_VMCB_STATE, * PSVM_VMCB_STATE;


// ============================================================
// Complete VMCB
// Total size: 0x1000 bytes
// ============================================================

typedef struct DECLSPEC_ALIGN(0x1000) _SVM_VMCB
{
    SVM_VMCB_CONTROL Control;
    SVM_VMCB_STATE State;

} SVM_VMCB, * PSVM_VMCB;

#pragma pack(pop)


// ============================================================
// Compile-time layout verification
// ============================================================

C_ASSERT(sizeof(SVM_VMCB_CONTROL) == 0x400);

C_ASSERT(sizeof(SVM_VMCB_STATE) == 0xC00);

C_ASSERT(sizeof(SVM_VMCB) == 0x1000);

C_ASSERT(FIELD_OFFSET(SVM_VMCB, Control) == 0x000);

C_ASSERT(FIELD_OFFSET(SVM_VMCB, State) == 0x400);


// Important Control Area offsets

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, PauseFilterThreshold) == 0x03C);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, IopmBasePa) == 0x040);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, Asid) == 0x058);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, VIntrCtrl) == 0x060);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, ExitCode) == 0x070);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, NestedControl) == 0x090);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, EventInj) == 0x0A8);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, NRip) == 0x0C8);

C_ASSERT(FIELD_OFFSET(
    SVM_VMCB_CONTROL, VmGexitRax) == 0x110);
