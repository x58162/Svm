#pragma once

#include <ntddk.h>

typedef struct _SVM_GUEST_STATE_SNAPSHOT
{
    ULONG64 Cr0;
    ULONG64 Cr3;
    ULONG64 Cr4;
    ULONG64 Efer;
    ULONG64 Rflags;
    ULONG64 Rip;
    ULONG64 Rsp;
    ULONG64 Rax;
    ULONG64 Cr2;
    USHORT Cs;
    USHORT Ss;
    USHORT Ds;
    USHORT Es;
    USHORT Fs;
    USHORT Gs;
    USHORT Tr;
    USHORT Ldtr;
    BOOLEAN LongModeActive;
    BOOLEAN PagingEnabled;
    BOOLEAN PaeEnabled;
    BOOLEAN CanonicalRip;
    BOOLEAN CanonicalRsp;
    BOOLEAN BasicChecksPassed;
} SVM_GUEST_STATE_SNAPSHOT, *PSVM_GUEST_STATE_SNAPSHOT;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestStateCaptureAndReport(
    _In_ const PROCESSOR_NUMBER* TargetProcessor,
    _Out_ PSVM_GUEST_STATE_SNAPSHOT Snapshot
    );
