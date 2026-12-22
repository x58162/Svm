#include "SvmGuestState.h"
<<<<<<< HEAD
=======
#include "SvmLog.h"
#include <intrin.h>
>>>>>>> e6ca569a904415a223dfd4a5883a70f2480d2477

#include <intrin.h>
extern "C"
NTSYSAPI
VOID
NTAPI
RtlCaptureContext(
    _Out_ PCONTEXT ContextRecord
);
#pragma intrinsic(__readcr0)
#pragma intrinsic(__readcr2)
#pragma intrinsic(__readcr3)
#pragma intrinsic(__readcr4)
#pragma intrinsic(__readeflags)
#pragma intrinsic(__readmsr)

static BOOLEAN SvmGuestIsCanonicalAddress(ULONG64 Address)
{
    // Current x64 Windows configurations use 48-bit canonical addresses.
    const ULONG64 upper = Address >> 48;
    const BOOLEAN sign = ((Address >> 47) & 1) != 0;
    return sign ? (upper == 0xFFFF) : (upper == 0);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestStateCaptureAndReport(
    _In_ const PROCESSOR_NUMBER* TargetProcessor,
    _Out_ PSVM_GUEST_STATE_SNAPSHOT Snapshot
    )
{
    if (TargetProcessor == nullptr || Snapshot == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();
    RtlZeroMemory(Snapshot, sizeof(*Snapshot));

#if !defined(_M_AMD64)
    return STATUS_NOT_SUPPORTED;
#else
    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    targetAffinity.Group = TargetProcessor->Group;
    targetAffinity.Mask = ((KAFFINITY)1) << TargetProcessor->Number;
    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);

    PROCESSOR_NUMBER currentProcessor = {};
    KeGetCurrentProcessorNumberEx(&currentProcessor);
    if (currentProcessor.Group != TargetProcessor->Group ||
        currentProcessor.Number != TargetProcessor->Number)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_UNSUCCESSFUL;
    }

    CONTEXT context = {};
    context.ContextFlags = CONTEXT_FULL;
    RtlCaptureContext(&context);

    Snapshot->Cr0 = __readcr0();
    Snapshot->Cr2 = __readcr2();
    Snapshot->Cr3 = __readcr3();
    Snapshot->Cr4 = __readcr4();
    Snapshot->Efer = __readmsr(0xC0000080);
    Snapshot->Rflags = __readeflags();

    // RtlCaptureContext records the caller continuation and stack location.
    // This is a diagnostic snapshot, not a VMCB-ready guest execution frame.
    Snapshot->Rip = (ULONG64)(ULONG_PTR)context.Rip;
    Snapshot->Rsp = (ULONG64)(ULONG_PTR)context.Rsp;
    Snapshot->Rax = (ULONG64)(ULONG_PTR)context.Rax;
    Snapshot->Cs = context.SegCs;
    Snapshot->Ss = context.SegSs;
    Snapshot->Ds = context.SegDs;
    Snapshot->Es = context.SegEs;
    Snapshot->Fs = context.SegFs;
    Snapshot->Gs = context.SegGs;

    Snapshot->PagingEnabled = (Snapshot->Cr0 & (1ULL << 31)) != 0;
    Snapshot->PaeEnabled = (Snapshot->Cr4 & (1ULL << 5)) != 0;
    Snapshot->LongModeActive = (Snapshot->Efer & (1ULL << 10)) != 0;
    Snapshot->CanonicalRip = SvmGuestIsCanonicalAddress(Snapshot->Rip);
    Snapshot->CanonicalRsp = SvmGuestIsCanonicalAddress(Snapshot->Rsp);
    KeRevertToUserGroupAffinityThread(&previousAffinity);

    const BOOLEAN protectedMode = (Snapshot->Cr0 & 1) != 0;
    const BOOLEAN rflagsReservedBit = (Snapshot->Rflags & 2) != 0;

    Snapshot->BasicChecksPassed =
        protectedMode &&
        Snapshot->PagingEnabled &&
        Snapshot->PaeEnabled &&
        Snapshot->LongModeActive &&
        rflagsReservedBit &&
        Snapshot->CanonicalRip &&
        Snapshot->CanonicalRsp;

    SVM_TRACE("[SVM][GUEST] Current-CPU execution snapshot captured (diagnostic only)\n");
    SVM_TRACE("[SVM][GUEST] CR0=0x%llX CR3=0x%llX CR4=0x%llX EFER=0x%llX CR2=0x%llX\n",
        (unsigned long long)Snapshot->Cr0,
        (unsigned long long)Snapshot->Cr3,
        (unsigned long long)Snapshot->Cr4,
        (unsigned long long)Snapshot->Efer,
        (unsigned long long)Snapshot->Cr2);
    SVM_TRACE("[SVM][GUEST] RIP=0x%llX RSP=0x%llX RAX=0x%llX RFLAGS=0x%llX\n",
        (unsigned long long)Snapshot->Rip,
        (unsigned long long)Snapshot->Rsp,
        (unsigned long long)Snapshot->Rax,
        (unsigned long long)Snapshot->Rflags);
    SVM_TRACE("[SVM][GUEST] CS=%04X SS=%04X DS=%04X ES=%04X FS=%04X GS=%04X\n",
        Snapshot->Cs, Snapshot->Ss, Snapshot->Ds,
        Snapshot->Es, Snapshot->Fs, Snapshot->Gs);
    SVM_TRACE("[SVM][GUEST] LongMode=%s Paging=%s PAE=%s Canonical(RIP/RSP)=%s/%s BasicChecks=%s\n",
        Snapshot->LongModeActive ? "YES" : "NO",
        Snapshot->PagingEnabled ? "YES" : "NO",
        Snapshot->PaeEnabled ? "YES" : "NO",
        Snapshot->CanonicalRip ? "YES" : "NO",
        Snapshot->CanonicalRsp ? "YES" : "NO",
        Snapshot->BasicChecksPassed ? "PASS" : "FAIL");
    SVM_TRACE("[SVM][GUEST] Snapshot is NOT copied into VMCB; segment descriptor caches, guest page tables, guest stack/code mappings and host/guest transition are not prepared. VMRUN remains disabled.\n");

    return Snapshot->BasicChecksPassed ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
#endif
}
