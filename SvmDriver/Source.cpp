#include <ntifs.h>
#include "SvmLog.h"
#include <intrin.h>

#include "..\\include\\SvmShared.h"
#include "SvmVmcb.h"
#include "SvmNpt.h"
#include "SvmGuestState.h"
#include "SvmGuestMemory.h"
#include "SvmGuestTables.h"
#include "SvmGuestIdt.h"

#pragma intrinsic(__cpuid)
#pragma intrinsic(__readmsr)
#pragma intrinsic(__writemsr)

#ifndef SVM_ENABLE_EXPERIMENTAL_VMRUN
// Explicit experimental hardware-entry path. Entry is reachable only through
// the dedicated user-requested VMRUN IOCTL after the consolidated per-CPU,
// VMCB, Guest paging, NPT, and host-state preflight checks pass.
#define SVM_ENABLE_EXPERIMENTAL_VMRUN 0
#endif

#ifndef SVM_SVM_ONLY_MODE
// Enable NPT-backed Guest memory preparation and Process Range mapping.
// This does NOT enable hardware Guest entry: SVM_ENABLE_EXPERIMENTAL_VMRUN
// remains independently fail-closed until the VMRUN transition is audited.
#define SVM_SVM_ONLY_MODE 0
#endif

#ifndef SVM_ALLOW_VMWARE_NESTED_SVM
// VMware nested SVM is an explicit experimental opt-in, never a default.
#define SVM_ALLOW_VMWARE_NESTED_SVM 0
#endif

static PDEVICE_OBJECT g_DeviceObject = nullptr;
static SVM_STATUS g_SvmStatus = {};

static KMUTEX g_VmcbMutex;

typedef struct _SVM_PROCESS_RANGE_PAGE
{
    PVOID ShadowPage;
    PHYSICAL_ADDRESS OriginalHostPa;
    PHYSICAL_ADDRESS ShadowHostPa;
    ULONG64 GuestPhysicalAddress;
} SVM_PROCESS_RANGE_PAGE, *PSVM_PROCESS_RANGE_PAGE;

typedef struct _SVM_PROCESSOR_CONTEXT
{
    PROCESSOR_NUMBER ProcessorNumber;
    BOOLEAN AffinityVerified;
    PSVM_VMCB Vmcb;
    PHYSICAL_ADDRESS VmcbPhysicalAddress;
    BOOLEAN VmcbVerified;
    PSVM_VMCB HostStateVmcb;
    PHYSICAL_ADDRESS HostStateVmcbPhysicalAddress;
    BOOLEAN HostStateVmcbVerified;
    PVOID Hsave;
    PHYSICAL_ADDRESS HsavePhysicalAddress;
    PVOID Iopm;
    PHYSICAL_ADDRESS IopmPhysicalAddress;
    PVOID Msrpm;
    PHYSICAL_ADDRESS MsrpmPhysicalAddress;
    ULONG64 OriginalEfer;
    ULONG64 OriginalVmHsavePa;
    ULONG64 VmCr;
    BOOLEAN OriginalEferSaved;
    BOOLEAN OriginalVmHsavePaSaved;
    BOOLEAN SvmAllowed;
    BOOLEAN NptConnected;
    BOOLEAN VmrunExecuted;
    BOOLEAN VmrunPassed;
    SVM_NPT_CONTEXT Npt;
    SVM_GUEST_MEMORY_CONTEXT GuestMemory;
    ULONG TargetProcessId;
    ULONG64 TargetProcessAddress;
    PMDL TargetPageMdl;
    PVOID TargetPageSystemVa;
    PMDL TargetRangeMdl;
    PVOID TargetRangeSystemVa;
    ULONG64 TargetRangeBaseVa;
    ULONG TargetRangePageCount;
    ULONG TargetRangeMappedPageCount;
    SVM_PROCESS_RANGE_PAGE TargetRangePages[SVM_PROCESS_RANGE_MAX_PAGES];
    BOOLEAN RangeTestEnabled;
    ULONG64 RangeTestAddress;
    ULONG RangeTestOffset;
    ULONG RangeTestExpectedValue;
    ULONG RangeTestReplacementValue;
    BOOLEAN NptWriteFaultExpected;
    BOOLEAN NptFaultObserved;
    ULONG64 NptFaultInfo1;
    ULONG64 NptFaultGpa;
    ULONG64 NptFaultGuestRip;
    ULONG64 LastNptValueOffset;
    ULONG LastNptShadowValue;
    ULONG LastNptOriginalValue;
    BOOLEAN DualReadTestEnabled;
    ULONG LastGuestOriginalRead;
    ULONG LastGuestShadowRead;
} SVM_PROCESSOR_CONTEXT, *PSVM_PROCESSOR_CONTEXT;

static SVM_PROCESSOR_CONTEXT g_ProcessorContexts[SVM_MAX_PROCESSORS] = {};
static ULONG g_ProcessorContextCount = 0;

// Per-processor diagnostic map used by the IPI broadcast callback.
static PROCESSOR_NUMBER g_DiagnosticProcessorNumbers[SVM_MAX_PROCESSORS] = {};
static BOOLEAN g_DiagnosticProcessorSeen[SVM_MAX_PROCESSORS] = {};

static VOID ReleaseTargetProcessPage(_Inout_ PSVM_PROCESSOR_CONTEXT Context)
{
    if (Context == nullptr)
        return;
    if (Context->NptWriteFaultExpected)
    {
        if (Context->Npt.Verified)
        {
            NTSTATUS permissionStatus = SvmNptSetPageWrite(
                &Context->Npt,
                Context->GuestMemory.TestDataGpa & SVM_NPT_ADDRESS_MASK,
                TRUE);
            if (NT_SUCCESS(permissionStatus))
                Context->NptWriteFaultExpected = FALSE;
            else
                DbgPrint("[SVM][NPF] Failed to restore NPT write permission during cleanup: 0x%08X\\n",
                    permissionStatus);
        }
    }
    if (Context->TargetPageMdl != nullptr)
    {
        MmUnlockPages(Context->TargetPageMdl);
        IoFreeMdl(Context->TargetPageMdl);
        Context->TargetPageMdl = nullptr;
    }
    Context->TargetPageSystemVa = nullptr;
    Context->NptWriteFaultExpected = FALSE;
    Context->TargetProcessId = 0;
    Context->TargetProcessAddress = 0;
}

static VOID ReleaseTargetProcessRange(_Inout_ PSVM_PROCESSOR_CONTEXT Context)
{
    if (Context == nullptr)
        return;

    // Remove Guest PTE and NPT leaf entries before releasing any shadow HPA.
    // If an unmap fails, retain the MDL and all shadow pages so no live
    // translation can reference freed memory. A later cleanup can retry.
    for (ULONG page = 0; page < Context->TargetRangeMappedPageCount; ++page)
    {
        const ULONG64 guestVa = Context->TargetRangeBaseVa +
            ((ULONG64)page * SVM_GUEST_PAGE_SIZE);
        NTSTATUS unmapStatus = SvmGuestMemoryUnmapPage(
            &Context->GuestMemory, &Context->Npt, guestVa);

        // The Guest PTE may already have been cleared by an earlier partial
        // cleanup while its NPT leaf remains. Use the recorded GPA as a
        // second path so the backing shadow page is never freed while an
        // NPT translation can still reference it.
        if (unmapStatus == STATUS_NOT_FOUND)
        {
            const ULONG64 guestPa =
                Context->TargetRangePages[page].GuestPhysicalAddress;
            if (guestPa != 0)
                unmapStatus = SvmNptUnmapPage(&Context->Npt, guestPa);
        }

        // STATUS_NOT_FOUND from both paths means neither translation remains.
        if (!NT_SUCCESS(unmapStatus) && unmapStatus != STATUS_NOT_FOUND)
        {
            SVM_EVENT("[SVM][NPT][UNMAP][FAIL] page=%lu/%lu GVA=0x%llX GPA=0x%llX status=0x%08X; backing retained\\n",
                page + 1, Context->TargetRangeMappedPageCount,
                (unsigned long long)guestVa,
                (unsigned long long)Context->TargetRangePages[page].GuestPhysicalAddress,
                unmapStatus);
            return;
        }
    }

    if (Context->TargetRangeMdl != nullptr)
    {
        MmUnlockPages(Context->TargetRangeMdl);
        IoFreeMdl(Context->TargetRangeMdl);
        Context->TargetRangeMdl = nullptr;
    }
    for (ULONG page = 0; page < SVM_PROCESS_RANGE_MAX_PAGES; ++page)
    {
        if (Context->TargetRangePages[page].ShadowPage != nullptr)
            MmFreeContiguousMemory(Context->TargetRangePages[page].ShadowPage);
        RtlZeroMemory(&Context->TargetRangePages[page],
            sizeof(Context->TargetRangePages[page]));
    }
    Context->TargetRangeSystemVa = nullptr;
    Context->TargetRangeBaseVa = 0;
    Context->TargetProcessId = 0;
    Context->TargetRangePageCount = 0;
    Context->TargetRangeMappedPageCount = 0;
    Context->RangeTestEnabled = FALSE;
    Context->RangeTestAddress = 0;
    Context->RangeTestOffset = 0;
    Context->RangeTestExpectedValue = 0;
    Context->RangeTestReplacementValue = 0;
}

static VOID FreeProcessorContexts()
{
    for (ULONG i = 0; i < SVM_MAX_PROCESSORS; ++i)
    {
        PSVM_PROCESSOR_CONTEXT context = &g_ProcessorContexts[i];
        ReleaseTargetProcessPage(context);
        ReleaseTargetProcessRange(context);
        SvmGuestMemoryFree(&context->GuestMemory);
        SvmNptFree(&context->Npt);
        if (context->HostStateVmcb != nullptr)
        {
            SvmVmcbFree(context->HostStateVmcb);
            context->HostStateVmcb = nullptr;
            context->HostStateVmcbPhysicalAddress.QuadPart = 0;
        }
        context->HostStateVmcbVerified = FALSE;
        if (context->Hsave != nullptr)
        {
            SvmHsaveFree(context->Hsave);
            context->Hsave = nullptr;
            context->HsavePhysicalAddress.QuadPart = 0;
        }
        if (context->Iopm != nullptr || context->Msrpm != nullptr)
        {
            SvmPermissionMapsFree(context->Iopm, context->Msrpm);
            context->Iopm = nullptr;
            context->IopmPhysicalAddress.QuadPart = 0;
            context->Msrpm = nullptr;
            context->MsrpmPhysicalAddress.QuadPart = 0;
        }
        if (context->Vmcb != nullptr)
        {
            SvmVmcbFree(context->Vmcb);
            context->Vmcb = nullptr;
            context->VmcbPhysicalAddress.QuadPart = 0;
        }
        context->VmcbVerified = FALSE;
        context->AffinityVerified = FALSE;
        context->OriginalEfer = 0;
        context->OriginalVmHsavePa = 0;
        context->VmCr = 0;
        context->OriginalEferSaved = FALSE;
        context->OriginalVmHsavePaSaved = FALSE;
        context->SvmAllowed = FALSE;
        context->NptConnected = FALSE;
        context->VmrunExecuted = FALSE;
        context->VmrunPassed = FALSE;
        context->NptWriteFaultExpected = FALSE;
        context->NptFaultObserved = FALSE;
        context->NptFaultInfo1 = 0;
        context->NptFaultGpa = 0;
        context->NptFaultGuestRip = 0;
        context->LastNptValueOffset = 0;
        context->LastNptShadowValue = 0;
        context->LastNptOriginalValue = 0;
        context->DualReadTestEnabled = FALSE;
        context->LastGuestOriginalRead = 0;
        context->LastGuestShadowRead = 0;
        RtlZeroMemory(&context->ProcessorNumber, sizeof(context->ProcessorNumber));
    }
    g_ProcessorContextCount = 0;
}

static NTSTATUS VerifyCurrentProcessorAffinity(
    _In_ const PROCESSOR_NUMBER* TargetProcessor
    )
{
    if (TargetProcessor == nullptr ||
        TargetProcessor->Number >= (sizeof(KAFFINITY) * 8))
    {
        return STATUS_INVALID_PARAMETER;
    }

    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    PROCESSOR_NUMBER currentProcessor = {};

    targetAffinity.Group = TargetProcessor->Group;
    targetAffinity.Mask = ((KAFFINITY)1) << TargetProcessor->Number;

    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);
    KeGetCurrentProcessorNumberEx(&currentProcessor);

    BOOLEAN matched =
        currentProcessor.Group == TargetProcessor->Group &&
        currentProcessor.Number == TargetProcessor->Number;

    KeRevertToUserGroupAffinityThread(&previousAffinity);

    if (!matched)
    {
        DbgPrint(
            "[SVM] CPU affinity mismatch: target G%u:N%u current G%u:N%u\n",
            TargetProcessor->Group,
            TargetProcessor->Number,
            currentProcessor.Group,
            currentProcessor.Number
        );
        return STATUS_UNSUCCESSFUL;
    }

    SVM_DETAIL(
        "[SVM] CPU affinity verified: target G%u:N%u current G%u:N%u\n",
        TargetProcessor->Group,
        TargetProcessor->Number,
        currentProcessor.Group,
        currentProcessor.Number
    );

    return STATUS_SUCCESS;
}

static BOOLEAN IsAmdProcessor()
{
    int cpuInfo[4] = {};
    __cpuid(cpuInfo, 0);
    // Genuine vendor string "AuthenticAMD": EBX='Auth', EDX='enti', ECX='cAMD'
    return cpuInfo[1] == 0x68747541 &&
           cpuInfo[3] == 0x69746E65 &&
           cpuInfo[2] == 0x444D4163;
}

// Read the SVM-related MSRs while executing on the exact target processor.
// This stage only records state; it deliberately does not modify either MSR.
static NTSTATUS CaptureProcessorSvmState(
    _In_ const PROCESSOR_NUMBER* TargetProcessor,
    _Out_ PULONG64 OriginalEfer,
    _Out_ PULONG64 OriginalVmHsavePa,
    _Out_ PULONG64 VmCr
    )
{
    if (TargetProcessor == nullptr || OriginalEfer == nullptr ||
        OriginalVmHsavePa == nullptr || VmCr == nullptr ||
        TargetProcessor->Number >= (sizeof(KAFFINITY) * 8))
        return STATUS_INVALID_PARAMETER;

    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    PROCESSOR_NUMBER currentProcessor = {};
    ULONG64 eferValue = 0;
    ULONG64 vmHsavePaValue = 0;
    ULONG64 vmCrValue = 0;
    NTSTATUS status = STATUS_SUCCESS;

    targetAffinity.Group = TargetProcessor->Group;
    targetAffinity.Mask = ((KAFFINITY)1) << TargetProcessor->Number;
    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);
    KeGetCurrentProcessorNumberEx(&currentProcessor);

    if (currentProcessor.Group != TargetProcessor->Group ||
        currentProcessor.Number != TargetProcessor->Number)
    {
        status = STATUS_UNSUCCESSFUL;
    }
    else
    {
        int cpuInfo[4] = {};
        BOOLEAN svmSupported = FALSE;
        if (IsAmdProcessor())
        {
            __cpuid(cpuInfo, 0x80000000);
            if ((ULONG)cpuInfo[0] >= 0x80000001)
            {
                __cpuid(cpuInfo, 0x80000001);
                svmSupported = (cpuInfo[2] & (1 << 2)) != 0;
            }
        }

        if (!svmSupported)
        {
            status = STATUS_NOT_SUPPORTED;
        }
        else
        {
            __try
            {
                eferValue = __readmsr(0xC0000080);
                vmHsavePaValue = __readmsr(0xC0010117);
                vmCrValue = __readmsr(0xC0010114);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                status = GetExceptionCode();
            }
        }
    }

    KeRevertToUserGroupAffinityThread(&previousAffinity);

    if (!NT_SUCCESS(status))
        return status;

    *OriginalEfer = eferValue;
    *OriginalVmHsavePa = vmHsavePaValue;
    *VmCr = vmCrValue;
    return STATUS_SUCCESS;
}


#if !SVM_SVM_ONLY_MODE
static NTSTATUS
SvmNptVerifyGuestMapping(
    _In_ const SVM_NPT_CONTEXT* Npt,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS ExpectedHostPhysicalAddress,
    _In_ ULONG64 ExpectedFlags
    )
{
    ULONG64 resolvedHpa = 0;
    ULONG64 effectiveFlags = 0;
    NTSTATUS status = SvmNptResolveGpa(
        Npt, GuestPhysicalAddress, &resolvedHpa, &effectiveFlags);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG64 expectedHpa = (ULONG64)ExpectedHostPhysicalAddress.QuadPart;
    const ULONG64 permissionMask =
        SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE;

    if ((resolvedHpa & SVM_NPT_ADDRESS_MASK) !=
            (expectedHpa & SVM_NPT_ADDRESS_MASK) ||
        (effectiveFlags & permissionMask) != (ExpectedFlags & permissionMask))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM][NPT] WALK GPA=0x%llX -> HPA=0x%llX effective-flags=0x%llX PASS\n",
        (unsigned long long)GuestPhysicalAddress,
        (unsigned long long)resolvedHpa,
        (unsigned long long)effectiveFlags);
    return STATUS_SUCCESS;
}

#endif // !SVM_SVM_ONLY_MODE
static BOOLEAN SvmIsCanonicalGuestAddress(_In_ ULONG64 Address)
{
    const ULONG64 upper = Address >> 48;
    const BOOLEAN sign = ((Address >> 47) & 1) != 0;
    return sign ? (upper == 0xFFFF) : (upper == 0);
}

// Final software-only consistency gate after Guest Memory, GDT/TSS and IDT
// have all been built. This is intentionally not an AMD VMRUN-validity claim.
static NTSTATUS ValidatePreparedGuestState(
    _In_ const SVM_PROCESSOR_CONTEXT* Context
    )
{
    if (Context == nullptr || Context->Vmcb == nullptr ||
        !Context->GuestMemory.Verified)
        return STATUS_INVALID_PARAMETER;
#if SVM_SVM_ONLY_MODE
    if (Context->NptConnected ||
        (Context->Vmcb->Control.NestedControl & 1ULL) != 0 ||
        Context->Vmcb->Control.NestedCr3 != 0)
        return STATUS_INVALID_DEVICE_STATE;
#else
    if (!Context->Npt.Verified || !Context->NptConnected ||
        !NT_SUCCESS(SvmVmcbValidateNptConnection(Context->Vmcb, &Context->Npt)))
        return STATUS_INVALID_PARAMETER;
#endif

    const SVM_VMCB_STATE_SAVE_AREA* state = &Context->Vmcb->StateSave;
    const ULONG64 requiredCr0 = (1ULL << 0) | (1ULL << 1) |
        (1ULL << 4) | (1ULL << 5) | (1ULL << 16) | (1ULL << 18) | (1ULL << 31);
    const ULONG64 requiredCr4 = (1ULL << 5);
    const ULONG64 requiredEfer = (1ULL << 8) | (1ULL << 10) | (1ULL << 11) | (1ULL << 12);
    const ULONG requiredMisc1 = SVM_VMCB_INTERCEPT_INTR_MISC1 |
        SVM_VMCB_INTERCEPT_NMI_MISC1 | SVM_VMCB_INTERCEPT_HLT_MISC1 |
        SVM_VMCB_INTERCEPT_IOIO_MISC1 | SVM_VMCB_INTERCEPT_MSR_MISC1;
    const ULONG requiredMisc2 = SVM_VMCB_INTERCEPT_VMRUN_MISC2 |
        SVM_VMCB_INTERCEPT_VMMCALL_MISC2;

    const BOOLEAN valid =
        Context->GuestMemory.GuestPayloadVerified &&
        Context->Vmcb->Control.InterceptExceptions == SVM_VMCB_INTERCEPT_ALL_EXCEPTIONS &&
        (Context->Vmcb->Control.InterceptMisc1 & requiredMisc1) == requiredMisc1 &&
        (Context->Vmcb->Control.InterceptMisc2 & requiredMisc2) == requiredMisc2 &&
        (state->Cr0 & requiredCr0) == requiredCr0 &&
        (state->Cr4 & requiredCr4) == requiredCr4 &&
        (state->Efer & requiredEfer) == requiredEfer &&
        state->Dr6 == 0xFFFF0FF0ULL &&
        state->Dr7 == 0x400ULL &&
        state->Pat == 0x0007040600070406ULL &&
        (state->Cr3 & (SVM_GUEST_PAGE_SIZE - 1)) == 0 &&
        state->Cr3 == Context->GuestMemory.GuestCr3 &&
        state->Cr2 == 0 &&
        SvmIsCanonicalGuestAddress(state->Rip) &&
        SvmIsCanonicalGuestAddress(state->Rsp) &&
        state->Rip == Context->GuestMemory.GuestCodeGva &&
        state->Rsp == (Context->GuestMemory.GuestStackGva - sizeof(ULONG64)) &&
        (state->Rflags & 0x2) != 0 &&
        state->Cpl == 0 &&
        state->Cs.Selector == 0x08 &&
        state->Cs.Attributes == 0x0A9B &&
        state->Cs.Base == 0 && state->Cs.Limit == 0xFFFFFFFF &&
        state->Ss.Selector == 0x10 &&
        state->Ss.Attributes == 0x0C93 &&
        state->Ss.Base == 0 && state->Ss.Limit == 0xFFFFFFFF &&
        state->Ds.Selector == 0x10 && state->Ds.Attributes == 0x0C93 &&
        state->Es.Selector == 0x10 && state->Es.Attributes == 0x0C93 &&
        state->Fs.Selector == 0 && state->Fs.Attributes == 0 &&
        state->Fs.Limit == 0 && state->Fs.Base == 0 &&
        state->Gs.Selector == 0 && state->Gs.Attributes == 0 &&
        state->Gs.Limit == 0 && state->Gs.Base == 0 &&
        state->Gdtr.Selector == 0 && state->Gdtr.Attributes == 0 &&
        state->Gdtr.Base == SVM_GUEST_GDT_GVA &&
        state->Gdtr.Limit == 0x27 &&
        state->Tr.Selector == 0x18 &&
        state->Tr.Attributes == 0x008B &&
        state->Tr.Base == SVM_GUEST_TSS_GVA &&
        state->Tr.Limit == 0x67 &&
        state->Idtr.Selector == 0 && state->Idtr.Attributes == 0 &&
        state->Idtr.Base == SVM_GUEST_IDT_GVA &&
        state->Idtr.Limit == 0x0FFF &&
        state->Ldtr.Selector == 0 && state->Ldtr.Attributes == 0 &&
        state->Ldtr.Base == 0 && state->Ldtr.Limit == 0;

    if (!valid)
    {
        DbgPrint("[SVM][GUEST] Final prepared-state consistency check FAILED: CR0=0x%llX CR3=0x%llX CR4=0x%llX EFER=0x%llX RIP=0x%llX RSP=0x%llX GDTR=0x%llX/%X TR=0x%llX/%X IDTR=0x%llX/%X\n",
            (unsigned long long)state->Cr0,
            (unsigned long long)state->Cr3,
            (unsigned long long)state->Cr4,
            (unsigned long long)state->Efer,
            (unsigned long long)state->Rip,
            (unsigned long long)state->Rsp,
            (unsigned long long)state->Gdtr.Base, state->Gdtr.Limit,
            (unsigned long long)state->Tr.Base, state->Tr.Limit,
            (unsigned long long)state->Idtr.Base, state->Idtr.Limit);
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM][GUEST] Final state PASS: CR0/CR3/CR4/EFER/RIP/RSP/segments/GDTR/TR/IDTR; payload+VMRUN/VMMCALL/HLT intercepts PASS; software-only, not VMRUN validation\n");
    return STATUS_SUCCESS;
}

// One consolidated, read-only gate for every prerequisite we can validate
// before touching VM_HSAVE_PA/EFER or issuing VMRUN. This is not a substitute
// for the AMD APM's architectural validity rules; it makes all software,
// CPU-capability, and address-translation checks explicit and fail-closed.
NTSTATUS
SvmVmrunPreflight(
    _In_ const SVM_PROCESSOR_CONTEXT* Context
    )
{
    if (Context == nullptr || Context->Vmcb == nullptr ||
        Context->Hsave == nullptr || Context->Iopm == nullptr ||
        Context->Msrpm == nullptr || Context->HostStateVmcb == nullptr ||
#if !SVM_SVM_ONLY_MODE
        Context->Npt.Pml4 == nullptr ||
#endif
        Context->GuestMemory.Pml4 == nullptr ||
        Context->GuestMemory.Pdpt == nullptr ||
        Context->GuestMemory.Pd == nullptr ||
        Context->GuestMemory.Pt == nullptr ||
        Context->GuestMemory.CodePage == nullptr ||
        Context->GuestMemory.StackPage == nullptr ||
        Context->GuestMemory.IdtPage == nullptr)
        return STATUS_INVALID_DEVICE_STATE;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    PROCESSOR_NUMBER current = {};
    KeGetCurrentProcessorNumberEx(&current);
    if (current.Group != Context->ProcessorNumber.Group ||
        current.Number != Context->ProcessorNumber.Number)
        return STATUS_DEVICE_NOT_READY;

    // Re-read architectural CPUID on the exact CPU that will execute VMRUN.
    int cpu[4] = {};
    __cpuid(cpu, (int)0x80000000);
    const ULONG maxExtendedLeaf = (ULONG)cpu[0];
    if (maxExtendedLeaf < 0x8000000A)
        return STATUS_NOT_SUPPORTED;

    // Hypervisor presence is not itself proof that nested SVM is available.
    // Permit only an explicit VMware experimental build, and still require
    // the guest's architectural SVM/NRIPS checks (plus NPT in phase 2). This opt-in does
    // NOT guarantee VMRUN safety; a nested-entry failure can still hang a VM.
    __cpuid(cpu, 1);
    if (((ULONG)cpu[2] & (1u << 31)) != 0)
    {
        int hv[4] = {};
        __cpuid(hv, (int)0x40000000);
        const BOOLEAN isVmware =
            (ULONG)hv[1] == 0x61774D56u && // "VMwa"
            (ULONG)hv[2] == 0x4D566572u && // "reVM"
            (ULONG)hv[3] == 0x65726177u;   // "ware"
#if SVM_ALLOW_VMWARE_NESTED_SVM
        if (!isVmware)
        {
            DbgPrint("[SVM][PREFLIGHT] FAIL: hypervisor is not VMware; vendor EBX=%08X ECX=%08X EDX=%08X; VMRUN blocked\\n",
                (ULONG)hv[1], (ULONG)hv[2], (ULONG)hv[3]);
            return STATUS_NOT_SUPPORTED;
        }
        DbgPrint("[SVM][PREFLIGHT] EXPERIMENTAL: VMware hypervisor detected; nested SVM opt-in enabled; vendor EBX=%08X ECX=%08X EDX=%08X\\n",
            (ULONG)hv[1], (ULONG)hv[2], (ULONG)hv[3]);
#else
        // Keep the vendor detection result explicitly consumed when the
        // VMware nested-SVM opt-in is compiled out (MSVC /W4 C4189).
        (void)isVmware;
        DbgPrint("[SVM][PREFLIGHT] FAIL: hypervisor-present environment; VMware nested SVM opt-in is disabled; vendor EBX=%08X ECX=%08X EDX=%08X\\n",
            (ULONG)hv[1], (ULONG)hv[2], (ULONG)hv[3]);
        return STATUS_NOT_SUPPORTED;
#endif
    }

    __cpuid(cpu, (int)0x80000001);
    if (((ULONG)cpu[2] & (1u << 2)) == 0) // CPUID.SVM
    {
        DbgPrint("[SVM][PREFLIGHT] FAIL: CPUID 0x80000001:ECX.SVM=0\\n");
        return STATUS_NOT_SUPPORTED;
    }

    __cpuid(cpu, (int)0x8000000A);
    const ULONG svmRevision = (ULONG)cpu[0];
    const ULONG maxAsid = (ULONG)cpu[1];
    const ULONG64 svmFeatures = (ULONG)cpu[3];
    if (svmRevision == 0 || maxAsid < 2 ||
        (svmFeatures & (1ULL << 3)) == 0)   // NRIPS
        return STATUS_NOT_SUPPORTED;
#if !SVM_SVM_ONLY_MODE
    if ((svmFeatures & (1ULL << 0)) == 0) // Nested paging required only in phase 2
        return STATUS_NOT_SUPPORTED;
#endif

    const ULONG contextIndex = (ULONG)(Context - g_ProcessorContexts);
    if (contextIndex >= g_SvmStatus.ProcessorCount)
        return STATUS_INVALID_PARAMETER;
    const SVM_CPU_STATUS* cpuStatus = &g_SvmStatus.Cpu[contextIndex];
    if (!cpuStatus->SvmSupported || !cpuStatus->NripsSupported ||
#if !SVM_SVM_ONLY_MODE
        !cpuStatus->NptSupported ||
#endif
        cpuStatus->SvmRevision != svmRevision ||
        cpuStatus->MaxAsid != maxAsid)
        return STATUS_NOT_SUPPORTED;

    const ULONG64 vmcbPa = (ULONG64)Context->VmcbPhysicalAddress.QuadPart;
    const ULONG64 hsavePa = (ULONG64)Context->HsavePhysicalAddress.QuadPart;
    const ULONG64 hostStateVmcbPa = (ULONG64)Context->HostStateVmcbPhysicalAddress.QuadPart;
    if (vmcbPa == 0 || hsavePa == 0 || hostStateVmcbPa == 0 ||
        vmcbPa == hsavePa || vmcbPa == hostStateVmcbPa || hsavePa == hostStateVmcbPa ||
        (((ULONG_PTR)Context->Vmcb) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (((ULONG_PTR)Context->Hsave) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (vmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hsavePa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hostStateVmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        MmGetPhysicalAddress(Context->HostStateVmcb).QuadPart != Context->HostStateVmcbPhysicalAddress.QuadPart ||
        MmGetPhysicalAddress(Context->Vmcb).QuadPart != Context->VmcbPhysicalAddress.QuadPart ||
        MmGetPhysicalAddress(Context->Hsave).QuadPart != Context->HsavePhysicalAddress.QuadPart)
        return STATUS_DATATYPE_MISALIGNMENT;

    if (!Context->AffinityVerified || !Context->SvmAllowed ||
        (Context->VmCr & (1ULL << 4)) != 0 || // VM_CR.SVMDIS
        !Context->VmcbVerified || !Context->HostStateVmcbVerified ||
#if SVM_SVM_ONLY_MODE
        Context->NptConnected ||
#else
        !Context->NptConnected || !Context->Npt.Verified ||
#endif
        !Context->GuestMemory.Verified)
        return STATUS_INVALID_DEVICE_STATE;

    NTSTATUS status = SvmVmcbValidatePreparation(
        Context->Vmcb, Context->VmcbPhysicalAddress,
        Context->Hsave, Context->HsavePhysicalAddress);
    if (!NT_SUCCESS(status))
        return status;

#if !SVM_SVM_ONLY_MODE
    status = SvmVmcbValidateNptConnection(Context->Vmcb, &Context->Npt);
    if (!NT_SUCCESS(status))
        return status;

#else
    if ((Context->Vmcb->Control.NestedControl & 1ULL) != 0 ||
        Context->Vmcb->Control.NestedCr3 != 0)
    {
        DbgPrint("[SVM][PREFLIGHT][FAIL] SVM-only mode has unexpected nested paging state; VMRUN refused\n");
        return STATUS_DATA_ERROR;
    }
#endif

    const SVM_VMCB_CONTROL_AREA* control = &Context->Vmcb->Control;
    const ULONG requiredMisc1 = SVM_VMCB_INTERCEPT_INTR_MISC1 |
        SVM_VMCB_INTERCEPT_NMI_MISC1 | SVM_VMCB_INTERCEPT_HLT_MISC1 |
        SVM_VMCB_INTERCEPT_IOIO_MISC1 | SVM_VMCB_INTERCEPT_MSR_MISC1;
    const ULONG requiredMisc2 = SVM_VMCB_INTERCEPT_VMRUN_MISC2 |
        SVM_VMCB_INTERCEPT_VMMCALL_MISC2;
#if SVM_SVM_ONLY_MODE
    if ((control->NestedControl & 1ULL) != 0 || control->NestedCr3 != 0 ||
        control->GuestAsid == 0 || control->GuestAsid >= maxAsid ||
#else
    if ((control->NestedControl & 1ULL) == 0 ||
        control->NestedCr3 != (ULONG64)Context->Npt.Pml4PhysicalAddress.QuadPart ||
        (control->NestedCr3 & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        control->GuestAsid == 0 || control->GuestAsid >= maxAsid ||
#endif
        control->TlbControl != 1 || control->VmcbCleanBits != 0 ||
        control->InterceptExceptions != SVM_VMCB_INTERCEPT_ALL_EXCEPTIONS ||
        (control->InterceptMisc1 & requiredMisc1) != requiredMisc1 ||
        (control->InterceptMisc2 & requiredMisc2) != requiredMisc2)
    {
        DbgPrint("[SVM][PREFLIGHT][FAIL] VMCB control/intercept configuration mismatch; NestedControl=0x%llX NestedCr3=0x%llX ASID=%u TlbControl=%u CleanBits=0x%X Exceptions=0x%X Misc1=0x%X Misc2=0x%X; VMRUN refused\n",
            (unsigned long long)control->NestedControl,
            (unsigned long long)control->NestedCr3,
            control->GuestAsid, control->TlbControl, control->VmcbCleanBits,
            control->InterceptExceptions, control->InterceptMisc1,
            control->InterceptMisc2);
        return STATUS_DATA_ERROR;
    }

    status = ValidatePreparedGuestState(Context);
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[SVM][PREFLIGHT][FAIL] Guest-state validation status=0x%08X; VMRUN refused\n", status);
        return status;
    }

#if !SVM_SVM_ONLY_MODE
    // Verify every GPA used by the Guest's CR3 walk, instruction fetch,
    // stack, and IDT resolves to its intended host backing page and rights.
    const ULONG64 tableFlags =
        SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER;
    status = SvmNptVerifyGuestMapping(&Context->Npt,
        Context->GuestMemory.GuestCr3, Context->GuestMemory.Pml4HostPa, tableFlags);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestCr3 + SVM_GUEST_PAGE_SIZE,
            Context->GuestMemory.PdptHostPa, tableFlags);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestCr3 + (2 * SVM_GUEST_PAGE_SIZE),
            Context->GuestMemory.PdHostPa, tableFlags);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestCr3 + (3 * SVM_GUEST_PAGE_SIZE),
            Context->GuestMemory.PtHostPa, tableFlags);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestCodeGpa,
            Context->GuestMemory.CodeHostPa,
            SVM_NPT_PRESENT | SVM_NPT_USER);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestStackGpa & SVM_GUEST_ADDRESS_MASK,
            Context->GuestMemory.StackHostPa,
            SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
    if (NT_SUCCESS(status))
        status = SvmNptVerifyGuestMapping(&Context->Npt,
            Context->GuestMemory.GuestIdtGpa,
            Context->GuestMemory.IdtHostPa,
            SVM_NPT_PRESENT | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[SVM][PREFLIGHT][FAIL] NPT Guest paging/table/code/stack/IDT mapping validation status=0x%08X; VMRUN refused\n", status);
        return status;
    }

#else
    // In phase 1, the Guest CR3 and all paging-structure/PTE addresses are
    // real host physical addresses. No second-stage translation is required.
    if ((ULONG64)Context->GuestMemory.Pml4HostPa.QuadPart != Context->Vmcb->StateSave.Cr3)
    {
        DbgPrint("[SVM][PREFLIGHT][FAIL] Guest CR3 mismatch Pml4HostPa=0x%llX VmcbCr3=0x%llX; VMRUN refused\n",
            (unsigned long long)Context->GuestMemory.Pml4HostPa.QuadPart,
            (unsigned long long)Context->Vmcb->StateSave.Cr3);
        return STATUS_DATA_ERROR;
    }
#endif

    // Revalidate the exact staged instruction stream before entry. The
    // range-test path has its own payload and mapping checks; the legacy
    // process-value path retains its original fixed-GVA validation.
#if SVM_SVM_ONLY_MODE
    static const UCHAR expectedPayload[] = {
        0xB8, 0x53, 0x56, 0x4D, 0x31, 0x0F, 0x01, 0xD9
    };
    if (RtlCompareMemory(Context->GuestMemory.CodePage,
            expectedPayload, sizeof(expectedPayload)) != sizeof(expectedPayload))
        return STATUS_DATA_ERROR;
#else
    if (Context->RangeTestEnabled)
    {
        if (Context->TargetRangeMdl == nullptr ||
            Context->TargetRangeSystemVa == nullptr ||
            Context->RangeTestAddress !=
                (Context->TargetRangeBaseVa + Context->RangeTestOffset))
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG rangePageIndex = Context->RangeTestOffset /
            (ULONG)SVM_GUEST_PAGE_SIZE;
        if (rangePageIndex >= Context->TargetRangeMappedPageCount ||
            rangePageIndex >= Context->TargetRangePageCount ||
            Context->TargetRangePages[rangePageIndex].ShadowPage == nullptr)
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG64 rangeGuestPage =
            Context->RangeTestAddress & ~(SVM_GUEST_PAGE_SIZE - 1);
        ULONG64 resolvedRangeGpa = 0;
        ULONG64 resolvedRangeHpa = 0;
        status = SvmGuestMemoryVerifyPageMapping(
            &Context->GuestMemory, &Context->Npt, rangeGuestPage,
            Context->TargetRangePages[rangePageIndex].GuestPhysicalAddress,
            Context->TargetRangePages[rangePageIndex].ShadowHostPa,
            &resolvedRangeGpa, &resolvedRangeHpa);
        if (!NT_SUCCESS(status))
            return status;

        // Recheck the selected word immediately before hardware entry. The
        // target page is pinned, but another thread in the target process may
        // still change its contents after MAP_PROCESS_RANGE staged the copy.
        // Refuse VMRUN if either the original or the private shadow no longer
        // contains the caller's expected value.
        const ULONG rangePageOffset =
            Context->RangeTestOffset & (ULONG)(SVM_GUEST_PAGE_SIZE - 1);
        if (Context->RangeTestOffset >
                (Context->TargetRangePageCount * SVM_GUEST_PAGE_SIZE) -
                    sizeof(ULONG) ||
            Context->TargetRangePages[rangePageIndex].ShadowPage == nullptr)
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG rangeOriginalValue = *(volatile ULONG*)(
            (PUCHAR)Context->TargetRangeSystemVa + Context->RangeTestOffset);
        const ULONG rangeShadowValue = *(volatile ULONG*)(
            (PUCHAR)Context->TargetRangePages[rangePageIndex].ShadowPage +
            rangePageOffset);
        if (rangeOriginalValue != Context->RangeTestExpectedValue ||
            rangeShadowValue != Context->RangeTestExpectedValue)
        {
            DbgPrint("[SVM][PREFLIGHT][FAIL] RANGE value changed before VMRUN Original=%lu Shadow=%lu Expected=%lu; Guest entry refused\\n",
                rangeOriginalValue, rangeShadowValue,
                Context->RangeTestExpectedValue);
            return STATUS_REVISION_MISMATCH;
        }

        // Every dynamically allocated Guest page-table page must also have
        // a valid NPT translation to its pinned host backing page.
        for (PLIST_ENTRY link = Context->GuestMemory.AdditionalTablePages.Flink;
             link != &Context->GuestMemory.AdditionalTablePages;
             link = link->Flink)
        {
            PSVM_GUEST_TABLE_ALLOCATION tableNode =
                CONTAINING_RECORD(link, SVM_GUEST_TABLE_ALLOCATION, Link);
            ULONG64 tableHpa = 0;
            ULONG64 resolvedTableFlags = 0;
            status = SvmNptResolveGpa(&Context->Npt,
                tableNode->GuestPhysicalAddress, &tableHpa, &resolvedTableFlags);
            if (!NT_SUCCESS(status) ||
                (tableHpa & SVM_NPT_ADDRESS_MASK) !=
                    ((ULONG64)tableNode->HostPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
                (resolvedTableFlags & (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER)) !=
                    (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER))
                return NT_SUCCESS(status) ? STATUS_DATA_ERROR : status;
        }

        UCHAR expectedRangePayload[SVM_GUEST_TEST_PAYLOAD_SIZE] = {
            0x48, 0xB8, 0,0,0,0,0,0,0,0,
            0x8B, 0x08,
            0x81, 0xF9, 0,0,0,0,
            0x75, 0x19,
            0xC7, 0x00, 0,0,0,0,
            0x8B, 0x08,
            0x81, 0xF9, 0,0,0,0,
            0x75, 0x09,
            0xB8, 0x53, 0x56, 0x4D, 0x31,
            0x0F, 0x01, 0xD9,
            0xF4,
            0xB8, 0,0,0,0,
            0x0F, 0x01, 0xD9,
            0xF4
        };
        RtlCopyMemory(expectedRangePayload + 2,
            &Context->RangeTestAddress, sizeof(Context->RangeTestAddress));
        RtlCopyMemory(expectedRangePayload + 14,
            &Context->RangeTestExpectedValue, sizeof(ULONG));
        RtlCopyMemory(expectedRangePayload + 22,
            &Context->RangeTestReplacementValue, sizeof(ULONG));
        RtlCopyMemory(expectedRangePayload + 30,
            &Context->RangeTestReplacementValue, sizeof(ULONG));
        if (RtlCompareMemory(Context->GuestMemory.CodePage,
                expectedRangePayload, sizeof(expectedRangePayload)) !=
            sizeof(expectedRangePayload))
            return STATUS_DATA_ERROR;
    }
    else if (Context->DualReadTestEnabled)
    {
        // Validate the bounded same-GVA Guest read loop staged by PrepareProcessValueSnapshot.
        // The payload performs a finite 10,000-read loop and records its count and last value.
        if (Context->TargetPageMdl == nullptr ||
            Context->TargetPageSystemVa == nullptr ||
            Context->GuestMemory.TestOriginalPage == nullptr ||
            Context->GuestMemory.TestShadowPage == nullptr ||
            Context->LastNptValueOffset > (SVM_GUEST_PAGE_SIZE - sizeof(ULONG)))
            return STATUS_INVALID_DEVICE_STATE;

        static const ULONG expectedGuestReadIterationLimit = 10000;
        static const ULONG64 expectedGuestReadCountGva = 0x401100;
        static const ULONG64 expectedGuestReadLastValueGva = 0x401104;
        UCHAR expectedDualPayload[] = {
            0x48, 0xB8, 0,0,0,0,0,0,0,0, // mov rax, same Guest GVA
            0xB9, 0x10,0x27,0x00,0x00,   // mov ecx, 10000
            0x31, 0xD2,                   // xor edx, edx
            0x44, 0x8B, 0x00,             // loop: mov r8d, [rax]
            0xFF, 0xC2,                   // inc edx
            0xFF, 0xC9,                   // dec ecx
            0x75, 0xF7,                   // jnz loop
            0x48, 0xB8, 0x00,0x11,0x40,0x00,0,0,0,0,
            0x89, 0x10,                   // store count
            0x48, 0xB8, 0x04,0x11,0x40,0x00,0,0,0,0,
            0x44, 0x89, 0x00,             // store last read
            0xB8, 0x53, 0x56, 0x4D, 0x31,
            0x0F, 0x01, 0xD9,             // VMMCALL
            0xF4                          // HLT
        };
        const ULONG64 expectedGuestGva = Context->TargetProcessAddress;
        RtlCopyMemory(expectedDualPayload + 2,
            &expectedGuestGva, sizeof(expectedGuestGva));
        RtlCopyMemory(expectedDualPayload + 11,
            &expectedGuestReadIterationLimit, sizeof(expectedGuestReadIterationLimit));
        RtlCopyMemory(expectedDualPayload + 28,
            &expectedGuestReadCountGva, sizeof(expectedGuestReadCountGva));
        RtlCopyMemory(expectedDualPayload + 40,
            &expectedGuestReadLastValueGva, sizeof(expectedGuestReadLastValueGva));

        const SIZE_T dualPayloadMatch = RtlCompareMemory(
            Context->GuestMemory.CodePage,
            expectedDualPayload, sizeof(expectedDualPayload));
        if (dualPayloadMatch != sizeof(expectedDualPayload))
        {
            const SIZE_T mismatchOffset = dualPayloadMatch;
            const UCHAR actualByte =
                static_cast<const UCHAR*>(Context->GuestMemory.CodePage)[mismatchOffset];
            const UCHAR expectedByte = expectedDualPayload[mismatchOffset];
            DbgPrint("[SVM][PREFLIGHT][FAIL] DUALREAD payload mismatch offset=%Iu actual=0x%02X expected=0x%02X length=%Iu; VMRUN refused\\n",
                mismatchOffset, actualByte, expectedByte,
                sizeof(expectedDualPayload));
            return STATUS_DATA_ERROR;
        }

        const ULONG originalBeforeEntry = *(volatile ULONG*)(
            (PUCHAR)Context->TargetPageSystemVa + Context->LastNptValueOffset);
        const ULONG shadowBeforeEntry = *(volatile ULONG*)(
            (PUCHAR)Context->GuestMemory.TestShadowPage + Context->LastNptValueOffset);
        if (originalBeforeEntry != Context->GuestMemory.TestExpectedValue ||
            shadowBeforeEntry != Context->GuestMemory.TestReplacementValue)
        {
            DbgPrint("[SVM][PREFLIGHT][FAIL] DUALREAD staged values changed Original=%lu Shadow=%lu ExpectedOriginal=%lu ExpectedShadow=%lu; Guest entry refused\\n",
                originalBeforeEntry, shadowBeforeEntry,
                Context->GuestMemory.TestExpectedValue,
                Context->GuestMemory.TestReplacementValue);
            return STATUS_REVISION_MISMATCH;
        }
    }
    else
    {
        UCHAR expectedNptTail[] = {
            0x8B, 0x08, 0x81, 0xF9, 0xE7, 0x03, 0, 0, 0x75, 0x0F,
            0xC7, 0x00, 0x09, 0x03, 0, 0, 0xB8, 0x53, 0x56, 0x4D, 0x31,
            0x0F, 0x01, 0xD9, 0xF4, 0xB8, 0, 0, 0, 0, 0x0F, 0x01, 0xD9, 0xF4
        };
        RtlCopyMemory(expectedNptTail + 4,
            &Context->GuestMemory.TestExpectedValue, sizeof(ULONG));
        RtlCopyMemory(expectedNptTail + 12,
            &Context->GuestMemory.TestReplacementValue, sizeof(ULONG));
        ULONG64 payloadTargetGva = 0;
        RtlCopyMemory(&payloadTargetGva,
            static_cast<const UCHAR*>(Context->GuestMemory.CodePage) + 2,
            sizeof(payloadTargetGva));
        if (static_cast<const UCHAR*>(Context->GuestMemory.CodePage)[0] != 0x48 ||
            static_cast<const UCHAR*>(Context->GuestMemory.CodePage)[1] != 0xB8 ||
            payloadTargetGva != Context->GuestMemory.TestDataGva ||
            RtlCompareMemory(
                static_cast<const UCHAR*>(Context->GuestMemory.CodePage) + 10,
                expectedNptTail, sizeof(expectedNptTail)) != sizeof(expectedNptTail))
            return STATUS_DATA_ERROR;
    }
#endif

#if SVM_SVM_ONLY_MODE
    DbgPrint("[SVM][PREFLIGHT] PASS: CPU/SVM/NRIPS, identity GPA=HPA Guest paging, CPU affinity, VMCB/HSAVE, intercepts, Guest state and VMMCALL payload; NestedPaging=OFF\\n");
#else
    DbgPrint("[SVM][PREFLIGHT] PASS: CPU/SVM/NPT/NRIPS, CPU affinity, VMCB/HSAVE, intercepts, Guest state, 7 NPT mappings and VMMCALL payload\\n");
#endif
    return STATUS_SUCCESS;
}

typedef struct _SVM_RESOURCE_RANGE
{
    ULONG64 Base;
    SIZE_T Size;
} SVM_RESOURCE_RANGE, *PSVM_RESOURCE_RANGE;

static NTSTATUS SvmCollectContextResources(
    _In_ const SVM_PROCESSOR_CONTEXT* Context,
    _Out_writes_(18) SVM_RESOURCE_RANGE* Ranges
    )
{
    if (Context == nullptr || Ranges == nullptr ||
        !Context->AffinityVerified || !Context->VmcbVerified || !Context->HostStateVmcbVerified ||
        !Context->GuestMemory.Verified ||
        Context->Vmcb == nullptr || Context->HostStateVmcb == nullptr || Context->Hsave == nullptr ||
        Context->Iopm == nullptr || Context->Msrpm == nullptr ||
#if SVM_SVM_ONLY_MODE
        Context->NptConnected ||
#else
        !Context->Npt.Verified || !Context->NptConnected ||
        Context->Npt.Pml4 == nullptr || Context->Npt.Pdpt == nullptr ||
        Context->Npt.Pd == nullptr || Context->Npt.Pt == nullptr ||
#endif
        Context->GuestMemory.Pml4 == nullptr || Context->GuestMemory.Pdpt == nullptr ||
        Context->GuestMemory.Pd == nullptr || Context->GuestMemory.Pt == nullptr ||
        Context->GuestMemory.CodePage == nullptr || Context->GuestMemory.StackPage == nullptr ||
        Context->GuestMemory.IdtPage == nullptr || Context->GuestMemory.TestOriginalPage == nullptr ||
        Context->GuestMemory.TestShadowPage == nullptr)
        return STATUS_INVALID_PARAMETER;

    PVOID addresses[] = {
        Context->Vmcb, Context->HostStateVmcb, Context->Hsave, Context->Iopm, Context->Msrpm,
#if !SVM_SVM_ONLY_MODE
        Context->Npt.Pml4, Context->Npt.Pdpt, Context->Npt.Pd, Context->Npt.Pt,
#endif
        Context->GuestMemory.Pml4, Context->GuestMemory.Pdpt,
        Context->GuestMemory.Pd, Context->GuestMemory.Pt,
        Context->GuestMemory.CodePage, Context->GuestMemory.StackPage,
        Context->GuestMemory.IdtPage, Context->GuestMemory.TestOriginalPage,
        Context->GuestMemory.TestShadowPage
    };
    ULONG64 expectedPa[] = {
        (ULONG64)Context->VmcbPhysicalAddress.QuadPart,
        (ULONG64)Context->HostStateVmcbPhysicalAddress.QuadPart,
        (ULONG64)Context->HsavePhysicalAddress.QuadPart,
        (ULONG64)Context->IopmPhysicalAddress.QuadPart,
        (ULONG64)Context->MsrpmPhysicalAddress.QuadPart,
#if !SVM_SVM_ONLY_MODE
        (ULONG64)Context->Npt.Pml4PhysicalAddress.QuadPart,
        (ULONG64)Context->Npt.PdptPhysicalAddress.QuadPart,
        (ULONG64)Context->Npt.PdPhysicalAddress.QuadPart,
        (ULONG64)Context->Npt.PtPhysicalAddress.QuadPart,
#endif
        (ULONG64)Context->GuestMemory.Pml4HostPa.QuadPart,
        (ULONG64)Context->GuestMemory.PdptHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.PdHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.PtHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.CodeHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.StackHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.IdtHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.TestOriginalHostPa.QuadPart,
        (ULONG64)Context->GuestMemory.TestShadowHostPa.QuadPart
    };
    SIZE_T sizes[] = {
        0x1000, 0x1000, 0x1000, SVM_IOPM_SIZE, SVM_MSRPM_SIZE,
#if !SVM_SVM_ONLY_MODE
        0x1000, 0x1000, 0x1000, 0x1000,
#endif
        0x1000, 0x1000, 0x1000, 0x1000, 0x1000, 0x1000, 0x1000, 0x1000, 0x1000
    };

    // These are compile-time array-shape invariants. Keeping them out of
    // a runtime if() avoids MSVC C4127 (/WX) on constant expressions.
    static_assert(RTL_NUMBER_OF(addresses) == RTL_NUMBER_OF(expectedPa),
        "Resource address/PA array size mismatch");
    static_assert(RTL_NUMBER_OF(addresses) == RTL_NUMBER_OF(sizes),
        "Resource address/size array mismatch");
    static_assert(RTL_NUMBER_OF(addresses) <= 18,
        "Resource range capacity exceeded");

    for (ULONG i = 0; i < RTL_NUMBER_OF(addresses); ++i)
    {
        const ULONG64 actualPa = (ULONG64)MmGetPhysicalAddress(addresses[i]).QuadPart;
        if (expectedPa[i] == 0 || actualPa != expectedPa[i] ||
            (actualPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
            actualPa > MAXULONG64 - sizes[i])
            return STATUS_DATA_ERROR;
        Ranges[i].Base = actualPa;
        Ranges[i].Size = sizes[i];
    }

    return STATUS_SUCCESS;
}

static NTSTATUS SvmVerifyAllProcessorResourceRanges(ULONG ProcessorCount)
{
    SVM_RESOURCE_RANGE current[18] = {};
    SVM_RESOURCE_RANGE previous[18] = {};
    const ULONG rangeCount =
#if SVM_SVM_ONLY_MODE
        14;
#else
        18;
#endif

    if (ProcessorCount == 0 || ProcessorCount > SVM_MAX_PROCESSORS ||
        g_ProcessorContextCount != ProcessorCount)
        return STATUS_INVALID_DEVICE_STATE;

    for (ULONG i = 0; i < ProcessorCount; ++i)
    {
        NTSTATUS status = SvmCollectContextResources(&g_ProcessorContexts[i], current);
        if (!NT_SUCCESS(status))
            return status;

        for (ULONG j = 0; j <= i; ++j)
        {
            status = SvmCollectContextResources(&g_ProcessorContexts[j], previous);
            if (!NT_SUCCESS(status))
                return status;

            for (ULONG a = 0; a < rangeCount; ++a)
            {
                for (ULONG b = (j == i ? a + 1 : 0); b < rangeCount; ++b)
                {
                    const ULONG64 aEnd = current[a].Base + current[a].Size;
                    const ULONG64 bEnd = previous[b].Base + previous[b].Size;
                    if (current[a].Base < bEnd && previous[b].Base < aEnd)
                        return STATUS_CONFLICTING_ADDRESSES;
                }
            }
        }
    }

    SVM_TRACE("[SVM] Resource integrity: %lu/%lu CPU contexts; %lu ranges per CPU aligned, physically consistent and non-overlapping\\n",
        ProcessorCount, ProcessorCount, rangeCount);
    return STATUS_SUCCESS;
}

static NTSTATUS AllocateProcessorContexts(ULONG processorCount)
{
    if (processorCount == 0 || processorCount > SVM_MAX_PROCESSORS)
        return STATUS_INVALID_PARAMETER;

    FreeProcessorContexts();

    for (ULONG i = 0; i < processorCount; ++i)
    {
        PSVM_PROCESSOR_CONTEXT context = &g_ProcessorContexts[i];
        context->ProcessorNumber.Group = g_SvmStatus.Cpu[i].Group;
        context->ProcessorNumber.Number = g_SvmStatus.Cpu[i].Number;

        NTSTATUS status = VerifyCurrentProcessorAffinity(&context->ProcessorNumber);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] CPU affinity verification failed for context %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }
        context->AffinityVerified = TRUE;

        if (!g_SvmStatus.Cpu[i].SvmSupported)
        {
            DbgPrint(
                "[SVM] CPU G%u:N%u does not support SVM (CPUID SVM=NO)\n",
                context->ProcessorNumber.Group,
                context->ProcessorNumber.Number
            );
            FreeProcessorContexts();
            return STATUS_NOT_SUPPORTED;
        }

        status = CaptureProcessorSvmState(
            &context->ProcessorNumber,
            &context->OriginalEfer,
            &context->OriginalVmHsavePa,
            &context->VmCr
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] CPU SVM MSR capture failed for context %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }
        context->OriginalEferSaved = TRUE;
        context->OriginalVmHsavePaSaved = TRUE;

        if ((context->VmCr & (1ULL << 4)) != 0)
        {
            DbgPrint(
                "[SVM] CPU G%u:N%u cannot use SVM (CPUID SVM=YES, VM_CR.SVMDIS=%u)\n",
                context->ProcessorNumber.Group,
                context->ProcessorNumber.Number,
                (ULONG)((context->VmCr >> 4) & 1)
            );
            FreeProcessorContexts();
            return STATUS_NOT_SUPPORTED;
        }
        context->SvmAllowed = TRUE;

        SVM_DETAIL(
            "[SVM] CPU G%u:N%u original EFER=0x%llX SVME=%s VM_HSAVE_PA=0x%llX VM_CR=0x%llX SVM allowed\n",
            context->ProcessorNumber.Group,
            context->ProcessorNumber.Number,
            (unsigned long long)context->OriginalEfer,
            (context->OriginalEfer & (1ULL << 12)) ? "ENABLED" : "DISABLED",
            (unsigned long long)context->OriginalVmHsavePa,
            (unsigned long long)context->VmCr
        );

        status = SvmVmcbAllocate(&context->Vmcb, &context->VmcbPhysicalAddress);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] VMCB allocation failed for CPU index %lu: 0x%08X\n", i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmVmcbVerifyLayout(context->Vmcb);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] VMCB verification failed for CPU index %lu: 0x%08X\n", i, status);
            FreeProcessorContexts();
            return status;
        }
        context->VmcbVerified = TRUE;

        status = SvmVmcbAllocate(&context->HostStateVmcb, &context->HostStateVmcbPhysicalAddress);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Host State VMCB allocation failed for CPU index %lu: 0x%08X\n", i, status);
            FreeProcessorContexts();
            return status;
        }
        context->HostStateVmcbVerified =
            context->HostStateVmcb != nullptr &&
            (((ULONG_PTR)context->HostStateVmcb & (SVM_VMCB_PAGE_ALIGN - 1)) == 0) &&
            (((ULONG64)context->HostStateVmcbPhysicalAddress.QuadPart & (SVM_VMCB_PAGE_ALIGN - 1)) == 0) &&
            MmGetPhysicalAddress(context->HostStateVmcb).QuadPart == context->HostStateVmcbPhysicalAddress.QuadPart;
        if (!context->HostStateVmcbVerified)
        {
            DbgPrint("[SVM] Host State VMCB verification failed for CPU index %lu\n", i);
            FreeProcessorContexts();
            return STATUS_DATA_ERROR;
        }

        status = SvmHsaveAllocate(&context->Hsave, &context->HsavePhysicalAddress);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] HSAVE allocation failed for CPU index %lu: 0x%08X\n", i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmPermissionMapsAllocate(
            &context->Iopm,
            &context->IopmPhysicalAddress,
            &context->Msrpm,
            &context->MsrpmPhysicalAddress
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Permission-map storage allocation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmPermissionMapsInitialize(context->Iopm, context->Msrpm);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Permission-map initialization failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmVmcbConnectPermissionMaps(
            context->Vmcb,
            context->Iopm,
            context->IopmPhysicalAddress,
            context->Msrpm,
            context->MsrpmPhysicalAddress
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Permission-map connection failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmVmcbConfigureInterceptionPolicy(
            context->Vmcb,
            g_SvmStatus.Cpu[i].MaxAsid
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] VMCB interception policy failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmVmcbValidatePreparation(
            context->Vmcb,
            context->VmcbPhysicalAddress,
            context->Hsave,
            context->HsavePhysicalAddress
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] VMCB preparation check failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        SVM_GUEST_STATE_SNAPSHOT guestSnapshot = {};
        status = SvmGuestStateCaptureAndReport(
            &context->ProcessorNumber,
            &guestSnapshot
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest-state diagnostic validation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        // The captured Windows execution context is diagnostic input only.
        // It is not a valid guest frame and is never copied into VMCB.StateSave.

        status = SvmGuestMemoryBuildAndVerify(
            &context->GuestMemory,
            SVM_GUEST_GPA_BASE + ((ULONG64)i * SVM_GUEST_GPA_STRIDE),
#if SVM_SVM_ONLY_MODE
            TRUE
#else
            FALSE
#endif
        );
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest memory preparation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

#if !SVM_SVM_ONLY_MODE
        // Build the NPT branch for this Guest GPA region and map every
        // guest page-table/code/stack/IDT page to its actual host backing PA.
        status = SvmNptBuildAndVerify(&context->Npt, context->GuestMemory.GuestCr3);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] NPT build/verification failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        const ULONG64 guestPageFlags = SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER;
        status = SvmNptMapPage(&context->Npt, context->GuestMemory.GuestCr3,
            context->GuestMemory.Pml4HostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestCr3 + SVM_GUEST_PAGE_SIZE,
                context->GuestMemory.PdptHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestCr3 + (2 * SVM_GUEST_PAGE_SIZE),
                context->GuestMemory.PdHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestCr3 + (3 * SVM_GUEST_PAGE_SIZE),
                context->GuestMemory.PtHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestCodeGpa,
                context->GuestMemory.CodeHostPa,
                SVM_NPT_PRESENT | SVM_NPT_USER);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestStackGpa & SVM_GUEST_ADDRESS_MASK,
                context->GuestMemory.StackHostPa,
                SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.GuestIdtGpa,
                context->GuestMemory.IdtHostPa,
                SVM_NPT_PRESENT | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (NT_SUCCESS(status))
            status = SvmNptMapPage(&context->Npt,
                context->GuestMemory.TestDataGpa,
                context->GuestMemory.TestShadowHostPa,
                SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest GPA-to-HPA NPT mapping failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }
        status = SvmNptVerifyGuestMapping(&context->Npt,
            context->GuestMemory.GuestCr3, context->GuestMemory.Pml4HostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestCr3 + SVM_GUEST_PAGE_SIZE,
                context->GuestMemory.PdptHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestCr3 + (2 * SVM_GUEST_PAGE_SIZE),
                context->GuestMemory.PdHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestCr3 + (3 * SVM_GUEST_PAGE_SIZE),
                context->GuestMemory.PtHostPa, guestPageFlags);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestCodeGpa,
                context->GuestMemory.CodeHostPa, SVM_NPT_PRESENT | SVM_NPT_USER);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestStackGpa & SVM_GUEST_ADDRESS_MASK,
                context->GuestMemory.StackHostPa,
                SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.GuestIdtGpa,
                context->GuestMemory.IdtHostPa,
                SVM_NPT_PRESENT | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (NT_SUCCESS(status))
            status = SvmNptVerifyGuestMapping(&context->Npt,
                context->GuestMemory.TestDataGpa,
                context->GuestMemory.TestShadowHostPa,
                SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest NPT walk verification failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }
        SVM_DETAIL("[SVM][NPT] Seven Guest GPA-to-HPA mappings and four-level walks PASS for CPU index %lu\n", i);
        status = SvmVmcbConnectNpt(context->Vmcb, &context->Npt);
        if (NT_SUCCESS(status))
            status = SvmVmcbValidateNptConnection(context->Vmcb, &context->Npt);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM][NPT] VMCB NestedCr3 connection failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }
        context->NptConnected = TRUE;
        SVM_DETAIL("[SVM][NPT] CPU index %lu NestedCr3=0x%llX NPT-enable=ON (software linkage only)\n",
            i, (unsigned long long)context->Vmcb->Control.NestedCr3);


#else
        // SVM-only phase: the Guest page tables contain real host physical
        // addresses. Do not connect NestedCr3 and leave NestedPaging disabled.
        context->Vmcb->Control.NestedCr3 = 0;
        context->Vmcb->Control.NestedControl &= ~1ULL;
        context->NptConnected = FALSE;
        SVM_DETAIL("[SVM][MODE] SVM_ONLY: GPA=HPA identity mapping; NestedPaging=OFF\\n");
#endif

        // Guest page tables use identity-mapped host physical addresses in
        // SVM_ONLY mode, or synthetic GPAs resolved by NPT in SVM_NPT mode.
        // SVM_ONLY uses the actual PML4 host PA as Guest CR3; SVM_NPT uses
        // the synthetic GPA region mapped by the NPT branch above. In either
        // mode, this is an isolated test address space, not copied Windows state.
        // GDT/TSS/IDT and the deterministic exit payload are validated below.
        status = SvmVmcbPrepareGuestStateTemplate(
            context->Vmcb,
            context->GuestMemory.GuestCr3,
            context->GuestMemory.GuestCodeGva,
            context->GuestMemory.GuestStackGva - sizeof(ULONG64));
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest-state template preparation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmGuestTablesBuildAndVerify(&context->GuestMemory, context->Vmcb);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest GDT/TSS preparation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        status = SvmGuestIdtBuildAndVerify(&context->GuestMemory, context->Vmcb);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Guest IDT preparation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        // Validate the assembled VMCB Guest State only after all descriptor
        // tables and guest mappings have been populated. This is a software
        // consistency gate; hardware entry prerequisites remain unconfigured.
        status = ValidatePreparedGuestState(context);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] Final Guest State consistency check failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeProcessorContexts();
            return status;
        }

        if ((((ULONG_PTR)context->Vmcb) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
            (((ULONG64)context->VmcbPhysicalAddress.QuadPart) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
            (((ULONG_PTR)context->Hsave) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
            (((ULONG64)context->HsavePhysicalAddress.QuadPart) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
        {
            FreeProcessorContexts();
            return STATUS_DATATYPE_MISALIGNMENT;
        }

        ++g_ProcessorContextCount;
        SVM_DETAIL("[SVM] CPU Group %u Number %u Context %lu\n",
            context->ProcessorNumber.Group, context->ProcessorNumber.Number, i);
        SVM_DETAIL("[SVM]   VMCB VA=%p PA=%llX Verified=YES\n",
            context->Vmcb, (unsigned long long)context->VmcbPhysicalAddress.QuadPart);
        SVM_DETAIL("[SVM]   HSAVE VA=%p PA=%llX Aligned=YES\n",
            context->Hsave, (unsigned long long)context->HsavePhysicalAddress.QuadPart);
    }
    NTSTATUS integrityStatus = SvmVerifyAllProcessorResourceRanges(processorCount);
    if (!NT_SUCCESS(integrityStatus))
    {
        DbgPrint("[SVM] Per-CPU resource integrity verification FAILED: 0x%08X\n", integrityStatus);
        FreeProcessorContexts();
        return integrityStatus;
    }

#if SVM_SVM_ONLY_MODE
    SVM_TRACE(
        "[SVM] Processor contexts prepared: %lu/%lu; resource ranges unique; SVM_ONLY identity paging prepared; VMRUN deferred (explicit IOCTL only)\n",
        g_ProcessorContextCount,
        processorCount
    );
#else
    SVM_TRACE(
        "[SVM] Processor contexts prepared: %lu/%lu; resource ranges unique; SVM_NPT guest paging prepared; VMRUN deferred (explicit IOCTL only)\n",
        g_ProcessorContextCount,
        processorCount
    );
#endif
    return STATUS_SUCCESS;
}

// Snapshot one caller-selected 32-bit process value into the private NPT
// shadow pair. This is deliberately read-only with respect to the target process.
static NTSTATUS PrepareProcessValueSnapshot(
    _In_ const SVM_PROCESS_VALUE_REQUEST* Request,
    _Inout_ PSVM_PROCESSOR_CONTEXT Context
    )
{
#if SVM_SVM_ONLY_MODE
    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Context);
    return STATUS_NOT_SUPPORTED;
#else
    if (Request == nullptr || Context == nullptr ||
        Request->ProcessId == 0 || Request->Reserved != 0 ||
        Request->Address == 0 ||
        Request->Address > (ULONG64)MmHighestUserAddress ||
        (Request->Address & (sizeof(ULONG) - 1)) != 0 ||
        Context->GuestMemory.TestOriginalPage == nullptr ||
        Context->GuestMemory.TestShadowPage == nullptr ||
        Context->GuestMemory.CodePage == nullptr ||
        Context->GuestMemory.Pd == nullptr ||
        Context->GuestMemory.Pt == nullptr)
        return STATUS_INVALID_PARAMETER;

    const ULONG64 pageOffset = Request->Address & (SVM_GUEST_PAGE_SIZE - 1);
    const ULONG64 processPageVa = Request->Address & ~(SVM_GUEST_PAGE_SIZE - 1);
    const ULONG pml4Index = (ULONG)((Request->Address >> 39) & 0x1FF);
    const ULONG pdptIndex = (ULONG)((Request->Address >> 30) & 0x1FF);
    const ULONG pdIndex = (ULONG)((Request->Address >> 21) & 0x1FF);
    const ULONG ptIndex = (ULONG)((Request->Address >> 12) & 0x1FF);

    // This isolated Guest currently has one PML4, one PDPT and one PT page.
    // Alias one user VA through an unused PTE in that PT. The selected address
    // must be in the first 1-GiB region and must not collide with Guest code,
    // stack, IDT, or the fixed smoke-test data entries (PTE 0..3).
    if (pml4Index != 0 || pdptIndex != 0 || ptIndex < 4 ||
        processPageVa > ((ULONG64)MmHighestUserAddress - (SVM_GUEST_PAGE_SIZE - 1)))
        return STATUS_NOT_SUPPORTED;

    NTSTATUS permissionStatus = SvmNptSetPageWrite(
        &Context->Npt,
        Context->GuestMemory.TestDataGpa & SVM_NPT_ADDRESS_MASK,
        TRUE);
    if (!NT_SUCCESS(permissionStatus))
        return permissionStatus;

    Context->NptWriteFaultExpected = FALSE;
    Context->NptFaultObserved = FALSE;
    Context->NptFaultInfo1 = 0;
    Context->NptFaultGpa = 0;
    Context->NptFaultGuestRip = 0;
    Context->DualReadTestEnabled = FALSE;
    Context->LastGuestOriginalRead = 0;
    Context->LastGuestShadowRead = 0;
    ReleaseTargetProcessPage(Context);

    PEPROCESS targetProcess = nullptr;
    NTSTATUS status = PsLookupProcessByProcessId(
        (HANDLE)(ULONG_PTR)Request->ProcessId, &targetProcess);
    if (!NT_SUCCESS(status))
        return status;

    PMDL targetMdl = IoAllocateMdl(
        (PVOID)(ULONG_PTR)processPageVa, (ULONG)SVM_GUEST_PAGE_SIZE,
        FALSE, FALSE, nullptr);
    if (targetMdl == nullptr)
    {
        ObDereferenceObject(targetProcess);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KAPC_STATE apcState = {};
    BOOLEAN attached = FALSE;
    __try
    {
        KeStackAttachProcess((PRKPROCESS)targetProcess, &apcState);
        attached = TRUE;
        MmProbeAndLockPages(targetMdl, UserMode, IoReadAccess);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
    }

    if (attached)
        KeUnstackDetachProcess(&apcState);
    ObDereferenceObject(targetProcess);

    if (!NT_SUCCESS(status))
    {
        IoFreeMdl(targetMdl);
        return status;
    }

    PVOID targetSystemVa = MmGetSystemAddressForMdlSafe(
        targetMdl, NormalPagePriority | MdlMappingNoExecute);
    if (targetSystemVa == nullptr)
    {
        MmUnlockPages(targetMdl);
        IoFreeMdl(targetMdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Context->TargetPageMdl = targetMdl;
    Context->TargetPageSystemVa = targetSystemVa;
    RtlCopyMemory(Context->GuestMemory.TestOriginalPage,
        targetSystemVa, SVM_GUEST_PAGE_SIZE);

    const ULONG observed = *(volatile ULONG*)((PUCHAR)targetSystemVa + pageOffset);
    if (observed != Request->ExpectedValue)
    {
        DbgPrint("[SVM][NPT][PROCESS] Stale value PID=%lu VA=0x%llX observed=%lu expected=%lu\n",
            Request->ProcessId, (unsigned long long)Request->Address,
            observed, Request->ExpectedValue);
        ReleaseTargetProcessPage(Context);
        return STATUS_REVISION_MISMATCH;
    }

    // Map the exact same numeric process VA inside the isolated Guest.
    // Its Guest PTE points to TestDataGpa, whose NPT leaf points to the
    // private Shadow HPA. The Host still accesses the pinned Original page.
    const ULONG64 guestPtGpa = Context->GuestMemory.GuestCr3 +
        (3 * SVM_GUEST_PAGE_SIZE);
    Context->GuestMemory.Pd->Entry[pdIndex] =
        (guestPtGpa & SVM_GUEST_ADDRESS_MASK) |
        SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER;
    Context->GuestMemory.Pt->Entry[ptIndex] =
        (Context->GuestMemory.TestDataGpa & SVM_GUEST_ADDRESS_MASK) |
        SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
        SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX;

    if ((Context->GuestMemory.Pd->Entry[pdIndex] & SVM_GUEST_ADDRESS_MASK) !=
            (guestPtGpa & SVM_GUEST_ADDRESS_MASK) ||
        (Context->GuestMemory.Pt->Entry[ptIndex] & SVM_GUEST_ADDRESS_MASK) !=
            (Context->GuestMemory.TestDataGpa & SVM_GUEST_ADDRESS_MASK))
    {
        ReleaseTargetProcessPage(Context);
        return STATUS_DATA_ERROR;
    }

    // Copy the source page into an independent Shadow and stage the replacement.
    RtlCopyMemory(Context->GuestMemory.TestShadowPage,
        Context->GuestMemory.TestOriginalPage, SVM_GUEST_PAGE_SIZE);
    *(volatile ULONG*)((PUCHAR)Context->GuestMemory.TestShadowPage + pageOffset) =
        Request->ReplacementValue;

    const ULONG64 sameGuestVa = Request->Address;
    ULONG64 verifiedGuestPa = 0;
    ULONG64 verifiedHostPa = 0;
    status = SvmGuestMemoryVerifyPageMapping(
        &Context->GuestMemory, &Context->Npt,
        processPageVa, Context->GuestMemory.TestDataGpa,
        Context->GuestMemory.TestShadowHostPa,
        &verifiedGuestPa, &verifiedHostPa);
    if (!NT_SUCCESS(status) ||
        (verifiedGuestPa & SVM_GUEST_ADDRESS_MASK) !=
            (Context->GuestMemory.TestDataGpa & SVM_GUEST_ADDRESS_MASK) ||
        (verifiedHostPa & SVM_GUEST_ADDRESS_MASK) !=
            ((ULONG64)Context->GuestMemory.TestShadowHostPa.QuadPart &
                SVM_GUEST_ADDRESS_MASK))
    {
        ReleaseTargetProcessPage(Context);
        return NT_SUCCESS(status) ? STATUS_DATA_ERROR : status;
    }

    // A bounded same-GVA read loop runs entirely within one Guest entry.
    static const ULONG guestReadIterationLimit = 10000;
    static const ULONG64 guestReadCountGva = 0x401100;
    static const ULONG64 guestReadLastValueGva = 0x401104;
    static const UCHAR dualReadPayload[] = {
        0x48, 0xB8, 0,0,0,0,0,0,0,0, // mov rax, same Guest GVA
        0xB9, 0x10,0x27,0x00,0x00,   // mov ecx, 10000
        0x31, 0xD2,                   // xor edx, edx
        0x44, 0x8B, 0x00,             // loop: mov r8d, [rax]
        0xFF, 0xC2,                   // inc edx
        0xFF, 0xC9,                   // dec ecx
        0x75, 0xF7,                   // jnz loop
        0x48, 0xB8, 0x00,0x11,0x40,0x00,0,0,0,0,
        0x89, 0x10,                   // store count
        0x48, 0xB8, 0x04,0x11,0x40,0x00,0,0,0,0,
        0x44, 0x89, 0x00,             // store last read
        0xB8, 0x53, 0x56, 0x4D, 0x31,
        0x0F, 0x01, 0xD9,             // VMMCALL
        0xF4                          // HLT
    };
    RtlCopyMemory(Context->GuestMemory.CodePage, dualReadPayload, sizeof(dualReadPayload));
    RtlCopyMemory((PUCHAR)Context->GuestMemory.CodePage + 2, &sameGuestVa, sizeof(sameGuestVa));
    RtlZeroMemory((PUCHAR)Context->GuestMemory.StackPage + 0x100, 0x08);
    PUCHAR guestCode = (PUCHAR)Context->GuestMemory.CodePage;
    const ULONG64 guestCountAddress = guestReadCountGva;
    const ULONG64 guestLastAddress = guestReadLastValueGva;
    Context->GuestMemory.GuestPayloadVerified =
        guestCode[0] == 0x48 && guestCode[1] == 0xB8 &&
        RtlCompareMemory(guestCode + 2, &sameGuestVa, sizeof(sameGuestVa)) == sizeof(sameGuestVa) &&
        guestCode[10] == 0xB9 && RtlCompareMemory(guestCode + 11, &guestReadIterationLimit, sizeof(guestReadIterationLimit)) == sizeof(guestReadIterationLimit) &&
        guestCode[15] == 0x31 && guestCode[16] == 0xD2 &&
        guestCode[17] == 0x44 && guestCode[18] == 0x8B && guestCode[19] == 0x00 &&
        guestCode[20] == 0xFF && guestCode[21] == 0xC2 &&
        guestCode[22] == 0xFF && guestCode[23] == 0xC9 &&
        guestCode[24] == 0x75 && guestCode[25] == 0xF7 &&
        guestCode[26] == 0x48 && guestCode[27] == 0xB8 &&
        RtlCompareMemory(guestCode + 28, &guestCountAddress, sizeof(guestCountAddress)) == sizeof(guestCountAddress) &&
        guestCode[36] == 0x89 && guestCode[37] == 0x10 &&
        guestCode[38] == 0x48 && guestCode[39] == 0xB8 &&
        RtlCompareMemory(guestCode + 40, &guestLastAddress, sizeof(guestLastAddress)) == sizeof(guestLastAddress) &&
        guestCode[48] == 0x44 && guestCode[49] == 0x89 && guestCode[50] == 0x00 &&
        guestCode[51] == 0xB8 && guestCode[56] == 0x0F && guestCode[57] == 0x01 &&
        guestCode[58] == 0xD9 && guestCode[59] == 0xF4;
    if (!Context->GuestMemory.GuestPayloadVerified) { ReleaseTargetProcessPage(Context); return STATUS_DATA_ERROR; }
    Context->GuestMemory.TestDataGva = Request->Address;
    Context->GuestMemory.TestExpectedValue = Request->ExpectedValue;
    Context->GuestMemory.TestReplacementValue = Request->ReplacementValue;
    Context->TargetProcessId = Request->ProcessId;
    Context->TargetProcessAddress = Request->Address;
    Context->LastNptValueOffset = pageOffset;
    Context->LastNptShadowValue = Request->ReplacementValue;
    Context->LastNptOriginalValue = Request->ExpectedValue;
    Context->DualReadTestEnabled = TRUE;
    Context->NptWriteFaultExpected = FALSE;
    Context->NptFaultObserved = FALSE;
    Context->NptFaultInfo1 = 0;
    Context->NptFaultGpa = 0;
    Context->NptFaultGuestRip = 0;

    // Reset the one-shot guard so this explicit request performs one bounded
    // same-GVA VMRUN against the Guest mapping to the private Shadow HPA.
    Context->VmrunExecuted = FALSE;
    Context->VmrunPassed = FALSE;
    KeMemoryBarrier();

    DbgPrint("[SVM][NPT][SAMEGVA] PID=%lu GVA=0x%llX GPA=0x%llX -> ShadowHPA=0x%llX; HostOriginalHPA=0x%llX Original=%lu GuestShadow=%lu\n",
        Request->ProcessId, (unsigned long long)sameGuestVa,
        (unsigned long long)verifiedGuestPa,
        (unsigned long long)verifiedHostPa,
        (unsigned long long)MmGetPhysicalAddress(targetSystemVa).QuadPart,
        observed, Request->ReplacementValue);
    return STATUS_SUCCESS;
#endif
}

// Lock one bounded process range and map independent shadow pages into the
// isolated Guest. This prepares translations only; it never executes VMRUN.
static NTSTATUS PrepareProcessRangeSnapshot(
    _In_ const SVM_PROCESS_RANGE_REQUEST* Request,
    _Inout_ PSVM_PROCESSOR_CONTEXT Context
    )
{
#if SVM_SVM_ONLY_MODE
    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Context);
    return STATUS_NOT_SUPPORTED;
#else
    if (Request == nullptr || Context == nullptr ||
        Request->ProcessId == 0 || Request->Length == 0 ||
        Request->Length > (SVM_PROCESS_RANGE_MAX_PAGES * SVM_GUEST_PAGE_SIZE) ||
        Request->Address == 0 ||
        Request->Address > (ULONG64)MmHighestUserAddress ||
        Request->Length - 1 > ((ULONG64)MmHighestUserAddress - Request->Address) ||
        // A 32-bit Guest test must fit wholly inside the requested byte range.
        // Reject short ranges before the later Length - sizeof(ULONG) bound
        // check, which would otherwise underflow for Length < 4.
        (Request->TestAddress != 0 && Request->Length < sizeof(ULONG)) ||
        Context->TargetRangeMdl != nullptr ||
        !Context->GuestMemory.Verified || !Context->Npt.Verified ||
        !Context->NptConnected)
        return STATUS_INVALID_PARAMETER;

    const ULONG64 offset = Request->Address & (SVM_GUEST_PAGE_SIZE - 1);
    const ULONG64 baseVa = Request->Address & ~(SVM_GUEST_PAGE_SIZE - 1);
    const ULONG64 span = offset + Request->Length;
    const ULONG pageCount = (ULONG)((span + SVM_GUEST_PAGE_SIZE - 1) /
        SVM_GUEST_PAGE_SIZE);
    if (pageCount == 0 || pageCount > SVM_PROCESS_RANGE_MAX_PAGES ||
        baseVa > ((ULONG64)MmHighestUserAddress - (pageCount * SVM_GUEST_PAGE_SIZE - 1)))
        return STATUS_INVALID_PARAMETER;

    // Do not alias the Guest's fixed code, stack, IDT, or smoke-test pages.
    const ULONG64 guestReservedStart = SVM_GUEST_CODE_GVA;
    const ULONG64 guestReservedEnd = SVM_GUEST_CODE_GVA + (4 * SVM_GUEST_PAGE_SIZE);
    if (baseVa < guestReservedEnd &&
        (baseVa + (pageCount * SVM_GUEST_PAGE_SIZE)) > guestReservedStart)
        return STATUS_CONFLICTING_ADDRESSES;

    PEPROCESS process = nullptr;
    NTSTATUS status = PsLookupProcessByProcessId(
        (HANDLE)(ULONG_PTR)Request->ProcessId, &process);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG mdlLength = pageCount * (ULONG)SVM_GUEST_PAGE_SIZE;
    PMDL mdl = IoAllocateMdl((PVOID)(ULONG_PTR)baseVa, mdlLength,
        FALSE, FALSE, nullptr);
    if (mdl == nullptr)
    {
        ObDereferenceObject(process);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KAPC_STATE apc = {};
    BOOLEAN attached = FALSE;
    __try
    {
        KeStackAttachProcess((PRKPROCESS)process, &apc);
        attached = TRUE;
        MmProbeAndLockPages(mdl, UserMode, IoModifyAccess);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
    }
    if (attached)
        KeUnstackDetachProcess(&apc);
    ObDereferenceObject(process);
    if (!NT_SUCCESS(status))
    {
        IoFreeMdl(mdl);
        return status;
    }

    PVOID systemVa = MmGetSystemAddressForMdlSafe(
        mdl, NormalPagePriority | MdlMappingNoExecute);
    if (systemVa == nullptr)
    {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Context->TargetRangeMdl = mdl;
    Context->TargetRangeSystemVa = systemVa;
    Context->TargetRangeBaseVa = baseVa;
    Context->TargetProcessId = Request->ProcessId;
    Context->TargetRangePageCount = pageCount;

    // Verify pinned MDL PFNs against the physical pages backing the system VA.
    PPFN_NUMBER mdlPfns = MmGetMdlPfnArray(mdl);
    if (mdlPfns == nullptr)
    {
        ReleaseTargetProcessRange(Context);
        return STATUS_INVALID_ADDRESS;
    }

    for (ULONG i = 0; i < pageCount; ++i)
    {
        const ULONG64 mdlPhysicalPage = ((ULONG64)mdlPfns[i]) << PAGE_SHIFT;
        const PHYSICAL_ADDRESS systemPhysicalAddress =
            MmGetPhysicalAddress((PUCHAR)systemVa +
                ((SIZE_T)i * SVM_GUEST_PAGE_SIZE));
        const ULONG64 systemPhysicalPage =
            ((ULONG64)systemPhysicalAddress.QuadPart) &
            ~(SVM_GUEST_PAGE_SIZE - 1);

        if (mdlPhysicalPage != systemPhysicalPage)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] ORIGINAL PFN AUDIT page=%lu/%lu MDL-HPA=0x%llX SystemVA-HPA=0x%llX; refusing shadow map\n",
                i + 1, pageCount,
                (unsigned long long)mdlPhysicalPage,
                (unsigned long long)systemPhysicalPage);
            ReleaseTargetProcessRange(Context);
            return STATUS_DATA_ERROR;
        }

        Context->TargetRangePages[i].OriginalHostPa.QuadPart =
            (LONGLONG)mdlPhysicalPage;
        SVM_EVENT("[SVM][NPT][PROCESS] ORIGINAL PFN AUDIT PASS page=%lu/%lu PID=%lu VA=0x%llX HPA=0x%llX\n",
            i + 1, pageCount, Request->ProcessId,
            (unsigned long long)(baseVa +
                ((ULONG64)i * SVM_GUEST_PAGE_SIZE)),
            (unsigned long long)mdlPhysicalPage);
    }

    // Only allocate/publish shadow pages after the complete PFN audit passes.
    for (ULONG i = 0; i < pageCount; ++i)
    {
        PHYSICAL_ADDRESS lowest = {};
        PHYSICAL_ADDRESS highest = {};
        PHYSICAL_ADDRESS boundary = {};
        highest.QuadPart = MAXLONGLONG;
        PVOID shadow = MmAllocateContiguousMemorySpecifyCache(
            SVM_GUEST_PAGE_SIZE, lowest, highest, boundary, MmCached);
        if (shadow == nullptr)
        {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        PHYSICAL_ADDRESS shadowPa = MmGetPhysicalAddress(shadow);
        if ((((ULONG_PTR)shadow & (SVM_GUEST_PAGE_SIZE - 1)) != 0) ||
            (((ULONG64)shadowPa.QuadPart & (SVM_GUEST_PAGE_SIZE - 1)) != 0) ||
            (((ULONG64)shadowPa.QuadPart & ~SVM_GUEST_ADDRESS_MASK) != 0))
        {
            MmFreeContiguousMemory(shadow);
            status = STATUS_DATATYPE_MISALIGNMENT;
            break;
        }

        RtlCopyMemory(shadow,
            (PUCHAR)systemVa + (i * SVM_GUEST_PAGE_SIZE),
            SVM_GUEST_PAGE_SIZE);

        ULONG64 guestPa = 0;
        status = SvmGuestMemoryReserveGpa(&Context->GuestMemory, &guestPa);
        if (!NT_SUCCESS(status))
        {
            MmFreeContiguousMemory(shadow);
            break;
        }

        const ULONG64 guestVa = baseVa + (i * SVM_GUEST_PAGE_SIZE);
        status = SvmGuestMemoryMapPage(
            &Context->GuestMemory, &Context->Npt, guestVa, guestPa,
            shadowPa, SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
                SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX);
        if (!NT_SUCCESS(status))
        {
            MmFreeContiguousMemory(shadow);
            break;
        }

        Context->TargetRangePages[i].ShadowPage = shadow;
        Context->TargetRangePages[i].ShadowHostPa = shadowPa;
        Context->TargetRangePages[i].GuestPhysicalAddress = guestPa;
        ++Context->TargetRangeMappedPageCount;
        SVM_EVENT("[SVM][NPT][PROCESS] MAP page=%lu/%lu GVA=0x%llX GPA=0x%llX OriginalHPA=0x%llX ShadowHPA=0x%llX\n",
            i + 1, pageCount, (unsigned long long)guestVa,
            (unsigned long long)guestPa,
            (unsigned long long)Context->TargetRangePages[i].OriginalHostPa.QuadPart,
            (unsigned long long)shadowPa.QuadPart);
    }

    if (!NT_SUCCESS(status))
    {
        // Keep any already-published shadow pages alive until NPT teardown.
        // The range is marked incomplete and cannot be re-used in this context.
        SVM_EVENT("[SVM][NPT][PROCESS] Range mapping failed after %lu/%lu pages: 0x%08X; resources retained until FREE VMCB\n",
            Context->TargetRangeMappedPageCount, pageCount, status);
        return status;
    }

    // Verify Guest VA -> synthetic GPA -> shadow HPA and prove the
    // host shadow backing is independent from the pinned original process page.
    for (ULONG i = 0; i < pageCount; ++i)
    {
        const ULONG64 guestVa = baseVa + ((ULONG64)i * SVM_GUEST_PAGE_SIZE);
        ULONG64 resolvedGpa = 0;
        ULONG64 resolvedHpa = 0;
        status = SvmGuestMemoryVerifyPageMapping(
            &Context->GuestMemory, &Context->Npt, guestVa,
            Context->TargetRangePages[i].GuestPhysicalAddress,
            Context->TargetRangePages[i].ShadowHostPa,
            &resolvedGpa, &resolvedHpa);
        if (!NT_SUCCESS(status))
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] RANGE WALK page=%lu/%lu status=0x%08X GVA=0x%llX expectedGPA=0x%llX expectedHPA=0x%llX\n",
                i + 1, pageCount, status, (unsigned long long)guestVa,
                (unsigned long long)Context->TargetRangePages[i].GuestPhysicalAddress,
                (unsigned long long)Context->TargetRangePages[i].ShadowHostPa.QuadPart);
            return status;
        }

        PVOID originalPage = (PUCHAR)systemVa + (i * SVM_GUEST_PAGE_SIZE);
        PVOID shadowPage = Context->TargetRangePages[i].ShadowPage;
        const SIZE_T copiedBytes = RtlCompareMemory(
            originalPage, shadowPage, SVM_GUEST_PAGE_SIZE);
        if (copiedBytes != SVM_GUEST_PAGE_SIZE)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] SHADOW COPY page=%lu/%lu matching-bytes=%Iu expected=%llu original=%p shadow=%p\n",
                i + 1, pageCount, copiedBytes,
                (unsigned long long)SVM_GUEST_PAGE_SIZE,
                originalPage, shadowPage);
            return STATUS_DATA_ERROR;
        }

        const ULONG originalWord = *(volatile ULONG*)originalPage;
        const ULONG probeWord = originalWord ^ 0xA5A55A5AUL;
        *(volatile ULONG*)shadowPage = probeWord;
        KeMemoryBarrier();
        const ULONG shadowReadback = *(volatile ULONG*)shadowPage;
        const ULONG originalReadback = *(volatile ULONG*)originalPage;
        *(volatile ULONG*)shadowPage = originalWord;
        KeMemoryBarrier();

        if (shadowReadback != probeWord || originalReadback != originalWord ||
            *(volatile ULONG*)shadowPage != originalWord)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] HOST SHADOW ISOLATION page=%lu/%lu original=%08X shadow=%08X expected=%08X\n",
                i + 1, pageCount, originalReadback,
                *(volatile ULONG*)shadowPage, originalWord);
            return STATUS_DATA_ERROR;
        }

        SVM_EVENT("[SVM][NPT][PROCESS] RANGE WALK PASS page=%lu/%lu GVA=0x%llX GPA=0x%llX OriginalHPA=0x%llX ShadowHPA=0x%llX; SHADOW COPY PASS; HOST SHADOW ISOLATION PASS\n",
            i + 1, pageCount, (unsigned long long)guestVa,
            (unsigned long long)resolvedGpa,
            (unsigned long long)Context->TargetRangePages[i].OriginalHostPa.QuadPart,
            (unsigned long long)resolvedHpa);
    }

    // Optional range-specific Guest payload: it dereferences the requested
    // Process VA in the isolated Guest page tables, compares the shadow word,
    // writes only the shadow mapping, then exits through VMMCALL.
    if (Request->TestAddress != 0)
    {
        const ULONG64 testAddress = Request->TestAddress;
        if ((testAddress & (sizeof(ULONG) - 1)) != 0 ||
            testAddress < Request->Address ||
            testAddress > (Request->Address + Request->Length - sizeof(ULONG)) ||
            ((testAddress & (SVM_GUEST_PAGE_SIZE - 1)) >
                (SVM_GUEST_PAGE_SIZE - sizeof(ULONG))))
            return STATUS_INVALID_PARAMETER;

        const ULONG64 pageDelta = (testAddress - baseVa) / SVM_GUEST_PAGE_SIZE;
        const ULONG pageOffset = (ULONG)(testAddress & (SVM_GUEST_PAGE_SIZE - 1));
        if (pageDelta >= pageCount ||
            Context->TargetRangePages[pageDelta].ShadowPage == nullptr)
            return STATUS_INVALID_PARAMETER;

        PVOID originalWordVa = (PUCHAR)systemVa +
            ((ULONG)pageDelta * SVM_GUEST_PAGE_SIZE) + pageOffset;
        const ULONG observed = *(volatile ULONG*)originalWordVa;
        if (observed != Request->ExpectedValue)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] RANGE TEST value mismatch PID=%lu VA=0x%llX expected=%lu observed=%lu page-offset=0x%X; no Guest execution\n",
                Request->ProcessId, (unsigned long long)testAddress,
                Request->ExpectedValue, observed, pageOffset);
            return STATUS_DATA_ERROR;
        }

        UCHAR guestPayload[SVM_GUEST_TEST_PAYLOAD_SIZE] = {};
        static const UCHAR payloadTemplate[SVM_GUEST_TEST_PAYLOAD_SIZE] = {
            0x48, 0xB8, 0,0,0,0,0,0,0,0, // mov rax, imm64
            0x8B, 0x08,                   // mov ecx, [rax]
            0x81, 0xF9, 0,0,0,0,         // cmp ecx, imm32
            0x75, 0x19,                   // jne failure block (includes Guest readback check)
            0xC7, 0x00, 0,0,0,0,         // mov dword ptr [rax], imm32 (NPT selects Shadow HPA)
            0x8B, 0x08,                   // mov ecx, [rax] (read back through the same Guest GVA)
            0x81, 0xF9, 0,0,0,0,         // cmp ecx, replacement
            0x75, 0x09,                   // jne failure block
            0xB8, 0x53, 0x56, 0x4D, 0x31,// mov eax, "SVM1" only after Guest readback matches
            0x0F, 0x01, 0xD9,             // vmmcall
            0xF4,                         // hlt
            0xB8, 0,0,0,0,               // failure: xor-result marker
            0x0F, 0x01, 0xD9,             // vmmcall
            0xF4                          // hlt
        };
        RtlCopyMemory(guestPayload, payloadTemplate, sizeof(guestPayload));
        RtlCopyMemory(&guestPayload[2], &testAddress, sizeof(testAddress));
        RtlCopyMemory(&guestPayload[14], &Request->ExpectedValue,
            sizeof(Request->ExpectedValue));
        RtlCopyMemory(&guestPayload[22], &Request->ReplacementValue,
            sizeof(Request->ReplacementValue));
        RtlCopyMemory(&guestPayload[30], &Request->ReplacementValue,
            sizeof(Request->ReplacementValue));
        RtlCopyMemory(Context->GuestMemory.CodePage, guestPayload,
            sizeof(guestPayload));
        Context->GuestMemory.GuestPayloadVerified =
            RtlCompareMemory(Context->GuestMemory.CodePage, guestPayload,
                sizeof(guestPayload)) == sizeof(guestPayload);
        if (!Context->GuestMemory.GuestPayloadVerified)
            return STATUS_DATA_ERROR;

        Context->RangeTestEnabled = TRUE;
        Context->RangeTestAddress = testAddress;
        Context->RangeTestOffset = (ULONG)(pageDelta * SVM_GUEST_PAGE_SIZE) +
            pageOffset;
        Context->RangeTestExpectedValue = Request->ExpectedValue;
        Context->RangeTestReplacementValue = Request->ReplacementValue;
        SVM_EVENT("[SVM][NPT][PROCESS] RANGE GUEST PAYLOAD PASS VA=0x%llX page=%lu offset=0x%X expected=%lu replacement=%lu; payload staged only, VMRUN not executed\n",
            (unsigned long long)testAddress, (ULONG)pageDelta, pageOffset,
            Request->ExpectedValue, Request->ReplacementValue);
    }

    KeMemoryBarrier();
    SVM_EVENT("[SVM][NPT][PROCESS] RANGE VERIFY PASS PID=%lu VA=0x%llX Length=0x%X Pages=%lu; page-table and NPT translations verified; host shadow isolation verified; VMRUN not executed\n",
        Request->ProcessId, (unsigned long long)Request->Address,
        Request->Length, pageCount);
    return STATUS_SUCCESS;
#endif
}


// Apply a single explicit 32-bit value to the already-mapped private Shadow page.
// The original process page is only sampled and is never written by this path.
static NTSTATUS WriteMappedShadowValue(
    _In_ const SVM_SHADOW_WRITE_REQUEST* Request,
    _Inout_ PSVM_PROCESSOR_CONTEXT Context
    )
{
    if (Request == nullptr || Context == nullptr ||
        Request->ProcessId == 0 ||
        Context->TargetProcessId != Request->ProcessId ||
        Context->TargetRangeMdl == nullptr ||
        Context->TargetRangeSystemVa == nullptr ||
        !Context->RangeTestEnabled ||
        Context->GuestMemory.CodePage == nullptr ||
        !Context->GuestMemory.GuestPayloadVerified ||
        Request->Address != Context->RangeTestAddress ||
        Request->Address < Context->TargetRangeBaseVa ||
        (Request->Address & (sizeof(ULONG) - 1)) != 0)
        return STATUS_INVALID_DEVICE_STATE;

    const ULONG64 relative = Request->Address - Context->TargetRangeBaseVa;
    const ULONG pageIndex = (ULONG)(relative / SVM_GUEST_PAGE_SIZE);
    const ULONG pageOffset = (ULONG)(relative & (SVM_GUEST_PAGE_SIZE - 1));
    if (pageIndex >= Context->TargetRangeMappedPageCount ||
        pageIndex >= Context->TargetRangePageCount ||
        pageOffset > (SVM_GUEST_PAGE_SIZE - sizeof(ULONG)) ||
        Context->TargetRangePages[pageIndex].ShadowPage == nullptr ||
        Request->ExpectedOriginalValue != Context->RangeTestExpectedValue)
        return STATUS_INVALID_PARAMETER;

    volatile ULONG* original = (volatile ULONG*)(
        (PUCHAR)Context->TargetRangeSystemVa +
        ((SIZE_T)pageIndex * SVM_GUEST_PAGE_SIZE) + pageOffset);
    volatile ULONG* shadow = (volatile ULONG*)(
        (PUCHAR)Context->TargetRangePages[pageIndex].ShadowPage + pageOffset);

    const ULONG originalBefore = *original;
    if (originalBefore != Request->ExpectedOriginalValue)
        return STATUS_REVISION_MISMATCH;

    *shadow = Request->ReplacementValue;
    KeMemoryBarrier();

    const ULONG shadowAfter = *shadow;
    const ULONG originalAfter = *original;
    if (shadowAfter != Request->ReplacementValue ||
        originalAfter != Request->ExpectedOriginalValue)
    {
        SVM_EVENT("[SVM][NPT][SHADOW-WRITE][FAIL] PID=%lu GVA=0x%llX Original=%lu Shadow=%lu ExpectedOriginal=%lu Replacement=%lu\\n",
            Request->ProcessId, (unsigned long long)Request->Address,
            originalAfter, shadowAfter, Request->ExpectedOriginalValue,
            Request->ReplacementValue);
        return STATUS_DATA_ERROR;
    }

    // Keep the bounded Guest test payload in sync with the newly selected
    // Shadow value so its later read/write/read verification uses this value.
    Context->RangeTestReplacementValue = Request->ReplacementValue;
    RtlCopyMemory((PUCHAR)Context->GuestMemory.CodePage + 22,
        &Request->ReplacementValue, sizeof(Request->ReplacementValue));
    RtlCopyMemory((PUCHAR)Context->GuestMemory.CodePage + 30,
        &Request->ReplacementValue, sizeof(Request->ReplacementValue));
    KeMemoryBarrier();

    SVM_EVENT("[SVM][NPT][SHADOW-WRITE] PASS PID=%lu GVA=0x%llX Original=%lu Shadow=%lu; Guest payload synchronized; Original page untouched\\n",
        Request->ProcessId, (unsigned long long)Request->Address,
        originalAfter, shadowAfter);
    return STATUS_SUCCESS;
}

// Re-enter the same Guest exactly once after an NPT write fault has been
// resolved. The VMCB RIP is intentionally left at the faulting instruction;
// TlbControl=1 forces a fresh translation after the NPT leaf becomes writable.
NTSTATUS RunGuestReentryOnce(_Inout_ PSVM_PROCESSOR_CONTEXT Context)
{
    if (Context == nullptr || Context->Vmcb == nullptr ||
        Context->Hsave == nullptr || Context->HostStateVmcb == nullptr ||
        !Context->AffinityVerified || !Context->NptConnected)
        return STATUS_INVALID_DEVICE_STATE;

    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    PROCESSOR_NUMBER currentProcessor = {};
    targetAffinity.Group = Context->ProcessorNumber.Group;
    targetAffinity.Mask = ((KAFFINITY)1) << Context->ProcessorNumber.Number;
    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);
    KeGetCurrentProcessorNumberEx(&currentProcessor);
    if (currentProcessor.Group != Context->ProcessorNumber.Group ||
        currentProcessor.Number != Context->ProcessorNumber.Number)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_UNSUCCESSFUL;
    }

    ULONG64 originalEfer = 0, originalHsavePa = 0, vmCr = 0;
    NTSTATUS status = STATUS_SUCCESS;
    __try
    {
        originalEfer = __readmsr(0xC0000080);
        originalHsavePa = __readmsr(0xC0010117);
        vmCr = __readmsr(0xC0010114);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
    }
    if (!NT_SUCCESS(status))
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return status;
    }
    if ((vmCr & (1ULL << 4)) != 0 || (originalEfer & (1ULL << 12)) != 0)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_DEVICE_BUSY;
    }

    const ULONG64 vmcbPa = (ULONG64)Context->VmcbPhysicalAddress.QuadPart;
    const ULONG64 hsavePa = (ULONG64)Context->HsavePhysicalAddress.QuadPart;
    const ULONG64 hostStateVmcbPa =
        (ULONG64)Context->HostStateVmcbPhysicalAddress.QuadPart;
    if (vmcbPa == 0 || hsavePa == 0 || hostStateVmcbPa == 0 ||
        (vmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hsavePa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hostStateVmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    // Preserve the faulting Guest RIP and register state. Reset only exit
    // metadata and force a full TLB flush before retrying the Guest store.
    Context->Vmcb->Control.ExitCode = 0;
    Context->Vmcb->Control.ExitInfo1 = 0;
    Context->Vmcb->Control.ExitInfo2 = 0;
    Context->Vmcb->Control.ExitInterruptInfo = 0;
    Context->Vmcb->Control.NextRip = 0;
    Context->Vmcb->Control.TlbControl = 1;
    Context->Vmcb->Control.VmcbCleanBits = 0;
    KeMemoryBarrier();

    const ULONG64 hostCr2 = __readcr2();
    // A pair of volatile sentinels brackets the caller's stack frame across
    // VMRUN. Guest execution uses its own mapped stack; these values must
    // remain unchanged when the assembly transition returns to the host.
    volatile ULONG64 hostStackCanary[2] = {
        0x53564D484F535431ULL,
        0x53564D484F535432ULL
    };
    BOOLEAN hsaveWritten = FALSE, eferWritten = FALSE;
    BOOLEAN vmrunWrapperEntered = FALSE;
    NTSTATUS entryException = STATUS_SUCCESS;
    NTSTATUS restoreException = STATUS_SUCCESS;
    KIRQL oldIrql = PASSIVE_LEVEL;
    KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
    __try
    {
        __writemsr(0xC0010117, hsavePa);
        hsaveWritten = TRUE;
        if (__readmsr(0xC0010117) != hsavePa)
            ExRaiseStatus(STATUS_DATA_ERROR);

        __writemsr(0xC0000080, originalEfer | (1ULL << 12));
        eferWritten = TRUE;
        KeMemoryBarrier();

        PROCESSOR_NUMBER entryProcessor = {};
        KeGetCurrentProcessorNumberEx(&entryProcessor);
        if (entryProcessor.Group != Context->ProcessorNumber.Group ||
            entryProcessor.Number != Context->ProcessorNumber.Number ||
            (__readmsr(0xC0000080) & (1ULL << 12)) == 0 ||
            __readmsr(0xC0010117) != hsavePa)
            ExRaiseStatus(STATUS_DEVICE_NOT_READY);

        vmrunWrapperEntered = TRUE;
        SvmVmrunInstructionRaw(vmcbPa, hostCr2, hostStateVmcbPa);
        if (hostStackCanary[0] != 0x53564D484F535431ULL ||
            hostStackCanary[1] != 0x53564D484F535432ULL)
        {
            DbgPrint("[SVM][VMRUN][HOST-CONTEXT][FAIL] Host stack canary changed across VMRUN\\n");
            ExRaiseStatus(STATUS_DATA_ERROR);
        }
        DbgPrint("[SVM][VMRUN][HOST-CONTEXT] Stack canary PASS; host call frame survived VMRUN\\n");
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        entryException = GetExceptionCode();
        // Only undo CLGI when control actually entered the assembly wrapper.
        // A pre-entry exception must not change the caller's Global Interrupt Flag.
    }

    SvmWriteCr2Raw(hostCr2);
    if (hsaveWritten)
    {
        __try { __writemsr(0xC0010117, originalHsavePa); }
        __except (EXCEPTION_EXECUTE_HANDLER) { restoreException = GetExceptionCode(); }
    }
    // STGI is deliberately deferred until the original VM_HSAVE_PA is back.
    // It must run while EFER.SVME is still set, before restoring original EFER.
    if (vmrunWrapperEntered)
    {
        __try { SvmStgiRaw(); }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (NT_SUCCESS(restoreException))
                restoreException = GetExceptionCode();
        }
    }
    if (eferWritten)
    {
        __try { __writemsr(0xC0000080, originalEfer); }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (NT_SUCCESS(restoreException))
                restoreException = GetExceptionCode();
        }
    }
    KeMemoryBarrier();
    KeLowerIrql(oldIrql);

    ULONG64 restoredEfer = 0, restoredHsavePa = 0;
    __try
    {
        restoredEfer = __readmsr(0xC0000080);
        restoredHsavePa = __readmsr(0xC0010117);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { status = GetExceptionCode(); }

    KeRevertToUserGroupAffinityThread(&previousAffinity);
    if (!NT_SUCCESS(restoreException)) return restoreException;
    if (!NT_SUCCESS(entryException)) return entryException;
    if (!NT_SUCCESS(status)) return status;
    if (restoredEfer != originalEfer || restoredHsavePa != originalHsavePa)
        return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}

// Execute the deterministic VMMCALL payload on one pinned logical CPU.
// This is deliberately opt-in through IOCTL_SVM_RUN_VMRUN; DriverEntry and
// resource allocation never enter SVM. The caller holds g_VmcbMutex at PASSIVE_LEVEL.
static NTSTATUS RunSingleCpuVmrunSmokeTest()
{
#if !defined(_M_AMD64)
    return STATUS_NOT_SUPPORTED;
#elif !SVM_ENABLE_EXPERIMENTAL_VMRUN
    // Fail closed until the updated driver has been built and reviewed.
    DbgPrint("[SVM][VMRUN] BLOCKED: experimental VMRUN is disabled by the safety gate; no SVM MSRs or SVM instructions were touched.\n");
    return STATUS_NOT_SUPPORTED;
#else
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        g_ProcessorContextCount == 0 ||
        g_ProcessorContextCount != g_SvmStatus.ProcessorCount)
        return STATUS_DEVICE_NOT_READY;

    if (!g_SvmStatus.Cpu[0].NripsSupported)
        return STATUS_NOT_SUPPORTED;
#if !SVM_SVM_ONLY_MODE
    if (!g_SvmStatus.Cpu[0].NptSupported)
        return STATUS_NOT_SUPPORTED;
#endif

    PSVM_PROCESSOR_CONTEXT context = &g_ProcessorContexts[0];
    if (!context->AffinityVerified || !context->SvmAllowed ||
        !context->VmcbVerified || !context->HostStateVmcbVerified ||
#if SVM_SVM_ONLY_MODE
        context->NptConnected ||
#else
        !context->NptConnected ||
#endif
        !context->GuestMemory.Verified || context->Vmcb == nullptr ||
        context->Hsave == nullptr)
        return STATUS_INVALID_DEVICE_STATE;
    if (context->VmrunExecuted)
        return STATUS_DEVICE_BUSY;

    NTSTATUS status = ValidatePreparedGuestState(context);
    DbgPrint("[SVM][VMRUN][STAGE] ValidatePreparedGuestState=0x%08X\\n", status);
    if (NT_SUCCESS(status))
    {
        status = SvmVmcbValidatePreparation(
            context->Vmcb,
            context->VmcbPhysicalAddress,
            context->Hsave,
            context->HsavePhysicalAddress);
        DbgPrint("[SVM][VMRUN][STAGE] SvmVmcbValidatePreparation=0x%08X\\n", status);
    }
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[SVM][VMRUN] Pre-entry validation failed: 0x%08X\n", status);
        return status;
    }

    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    PROCESSOR_NUMBER currentProcessor = {};
    targetAffinity.Group = context->ProcessorNumber.Group;
    targetAffinity.Mask = ((KAFFINITY)1) << context->ProcessorNumber.Number;
    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);
    KeGetCurrentProcessorNumberEx(&currentProcessor);

    if (currentProcessor.Group != context->ProcessorNumber.Group ||
        currentProcessor.Number != context->ProcessorNumber.Number)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_UNSUCCESSFUL;
    }

    // Run the consolidated, read-only preflight on the exact pinned CPU.
    // No SVM MSR is changed and no SVM instruction is issued unless every
    // software/CPUID/current-mode translation/Guest-state condition passes.
    status = SvmVmrunPreflight(context);
    if (!NT_SUCCESS(status))
    {
        DbgPrint("[SVM][PREFLIGHT] BLOCKED: prerequisite check failed NTSTATUS=0x%08X; VMRUN not issued\n", status);
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return status;
    }

    // Read the SVM MSRs on the pinned target CPU. Never replace an active
    // SVM owner's HSAVE pointer or inherit an already-enabled SVME context.
    ULONG64 originalEfer = 0;
    ULONG64 originalHsavePa = 0;
    ULONG64 vmCr = 0;
    __try
    {
        originalEfer = __readmsr(0xC0000080);
        originalHsavePa = __readmsr(0xC0010117);
        vmCr = __readmsr(0xC0010114);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
    }

    if (!NT_SUCCESS(status))
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return status;
    }

    if ((vmCr & (1ULL << 4)) != 0 ||
        (originalEfer & (1ULL << 12)) != 0)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        DbgPrint("[SVM][VMRUN] Refusing entry: VM_CR.SVMDIS=%u EFER.SVME=%u (existing SVM owner may be active)\n",
            (ULONG)((vmCr >> 4) & 1),
            (ULONG)((originalEfer >> 12) & 1));
        return STATUS_DEVICE_BUSY;
    }

    const ULONG64 vmcbPa = (ULONG64)context->VmcbPhysicalAddress.QuadPart;
    const ULONG64 hsavePa = (ULONG64)context->HsavePhysicalAddress.QuadPart;
    const ULONG64 hostStateVmcbPa = (ULONG64)context->HostStateVmcbPhysicalAddress.QuadPart;
    if (vmcbPa == 0 || hsavePa == 0 || hostStateVmcbPa == 0 ||
        (vmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hsavePa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hostStateVmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        vmcbPa == hsavePa || vmcbPa == hostStateVmcbPa || hsavePa == hostStateVmcbPa)
    {
        KeRevertToUserGroupAffinityThread(&previousAffinity);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    // The isolated Guest payload uses integer MOV/CMP/store/VMMCALL/HLT only
    // and does not access SIMD/FPU state. The assembly wrapper snapshots the
    // host's VMLOAD-managed segment/syscall state with VMSAVE and restores it
    // with VMLOAD immediately after VMEXIT, before restoring CR2 and STGI.
    context->Vmcb->Control.ExitCode = 0;
    context->Vmcb->Control.ExitInfo1 = 0;
    context->Vmcb->Control.ExitInfo2 = 0;
    context->Vmcb->Control.ExitInterruptInfo = 0;
    context->Vmcb->Control.NextRip = 0;
    context->Vmcb->Control.TlbControl = 1;
    context->Vmcb->Control.VmcbCleanBits = 0;
    context->Vmcb->StateSave.Rax = 0;
    context->Vmcb->StateSave.Rflags = 0x2;

    BOOLEAN hsaveWritten = FALSE;
    BOOLEAN eferWritten = FALSE;
    BOOLEAN vmrunWrapperEntered = FALSE;
    const ULONG64 hostCr2 = __readcr2();
    NTSTATUS entryException = STATUS_SUCCESS;
    KIRQL oldIrql = PASSIVE_LEVEL;

    DbgPrint("[SVM][VMRUN] Pre-entry checks passed; requesting single-CPU VMRUN on G%u:N%u\n",
        context->ProcessorNumber.Group, context->ProcessorNumber.Number);

    KeRaiseIrql(DISPATCH_LEVEL, &oldIrql);
    __try
    {
        __writemsr(0xC0010117, hsavePa);
        hsaveWritten = TRUE;
        if (__readmsr(0xC0010117) != hsavePa)
        {
            DbgPrint("[SVM][VMRUN][FAIL] VM_HSAVE_PA readback mismatch expected=0x%llX actual=0x%llX\\n",
                (unsigned long long)hsavePa,
                (unsigned long long)__readmsr(0xC0010117));
            ExRaiseStatus(STATUS_DATA_ERROR);
        }

        __writemsr(0xC0000080, originalEfer | (1ULL << 12));
        eferWritten = TRUE;
        KeMemoryBarrier();

        // Do not execute VMRUN unless both SVM MSR writes are observable
        // on the same pinned logical processor immediately before entry.
        PROCESSOR_NUMBER entryProcessor = {};
        KeGetCurrentProcessorNumberEx(&entryProcessor);
        if (entryProcessor.Group != context->ProcessorNumber.Group ||
            entryProcessor.Number != context->ProcessorNumber.Number ||
            (__readmsr(0xC0000080) & (1ULL << 12)) == 0 ||
            __readmsr(0xC0010117) != hsavePa)
        {
            ExRaiseStatus(STATUS_DEVICE_NOT_READY);
        }

        vmrunWrapperEntered = TRUE;
        SvmVmrunInstructionRaw(vmcbPa, hostCr2, hostStateVmcbPa);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        entryException = GetExceptionCode();

    }

    // VMRUN does not save/restore host CR2. Restore it immediately after the
    // instruction returns, before any pageable or general kernel code runs.
    SvmWriteCr2Raw(hostCr2);

    // Restore VM_HSAVE_PA while EFER.SVME is still enabled.
    NTSTATUS restoreException = STATUS_SUCCESS;
    if (hsaveWritten)
    {
        __try
        {
            __writemsr(0xC0010117, originalHsavePa);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            restoreException = GetExceptionCode();
        }
    }

    // The assembly wrapper returns with GIF still clear. Re-enable interrupt
    // delivery only after the original host-save pointer is restored, and
    // before clearing EFER.SVME (STGI itself requires SVM to remain enabled).
    if (vmrunWrapperEntered)
    {
        __try
        {
            SvmStgiRaw();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (NT_SUCCESS(restoreException))
                restoreException = GetExceptionCode();
        }
    }

    // Only now restore the original EFER value and disable SVME if it was off.
    if (eferWritten)
    {
        __try
        {
            __writemsr(0xC0000080, originalEfer);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (NT_SUCCESS(restoreException))
                restoreException = GetExceptionCode();
        }
    }
    KeMemoryBarrier();
    KeLowerIrql(oldIrql);

    ULONG64 restoredEfer = 0;
    ULONG64 restoredHsavePa = 0;
    __try
    {
        restoredEfer = __readmsr(0xC0000080);
        restoredHsavePa = __readmsr(0xC0010117);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        status = GetExceptionCode();
    }

    KeRevertToUserGroupAffinityThread(&previousAffinity);

    context->VmrunExecuted = (hsaveWritten && eferWritten && NT_SUCCESS(entryException));
    context->VmrunPassed = FALSE;

    if (!NT_SUCCESS(restoreException))
    {
        DbgPrint("[SVM][VMRUN] Host MSR restore raised exception: 0x%08X\n", restoreException);
        return restoreException;
    }
    if (!NT_SUCCESS(entryException))
    {
        DbgPrint("[SVM][VMRUN] Entry/exit raised exception: 0x%08X\n", entryException);
        return entryException;
    }
    if (!NT_SUCCESS(status))
        return status;
    if (restoredEfer != originalEfer || restoredHsavePa != originalHsavePa)
    {
        DbgPrint("[SVM][VMRUN] Host MSR restore mismatch: EFER 0x%llX/0x%llX HSAVE 0x%llX/0x%llX\n",
            (unsigned long long)restoredEfer,
            (unsigned long long)originalEfer,
            (unsigned long long)restoredHsavePa,
            (unsigned long long)originalHsavePa);
        return STATUS_DATA_ERROR;
    }

#if !SVM_SVM_ONLY_MODE
    // The Guest has exited. Restore the leaf permission for the next test;
    // this does not resume Guest execution or erase the captured VMEXIT data.
    if (context->NptWriteFaultExpected)
    {
        status = SvmNptSetPageWrite(
            &context->Npt,
            context->GuestMemory.TestDataGpa & SVM_NPT_ADDRESS_MASK,
            TRUE);
        if (!NT_SUCCESS(status))
            return status;
    }
#endif

    DbgPrint("[SVM][VMRUN] Host returned: ExitCode=0x%llX GuestRAX=0x%llX GuestRIP=0x%llX NextRIP=0x%llX\n",
        (unsigned long long)context->Vmcb->Control.ExitCode,
        (unsigned long long)context->Vmcb->StateSave.Rax,
        (unsigned long long)context->Vmcb->StateSave.Rip,
        (unsigned long long)context->Vmcb->Control.NextRip);

    ULONG64 guestNextRip = 0;
#if !SVM_SVM_ONLY_MODE
    if (context->NptWriteFaultExpected)
    {
        const ULONG64 expectedFaultGpa = context->GuestMemory.TestDataGpa +
            context->LastNptValueOffset;
        const ULONG64 exitInfo1 = context->Vmcb->Control.ExitInfo1;
        const ULONG64 exitGpa = context->Vmcb->Control.ExitInfo2;
        const ULONG64 guestRip = context->Vmcb->StateSave.Rip;
        const ULONG64 expectedFaultRip = context->GuestMemory.GuestCodeGva + 20;

        if (context->Vmcb->Control.ExitCode != SVM_EXIT_NPF ||
            (exitInfo1 & (SVM_NPF_INFO1_PRESENT | SVM_NPF_INFO1_WRITE)) !=
                (SVM_NPF_INFO1_PRESENT | SVM_NPF_INFO1_WRITE) ||
            (exitInfo1 & (1ULL << 32)) == 0 ||
            (exitInfo1 & (1ULL << 33)) != 0 ||
            exitGpa != expectedFaultGpa || guestRip != expectedFaultRip)
        {
            DbgPrint("[SVM][NPF][FAIL] ExitCode=0x%llX Info1=0x%llX GPA=0x%llX expected-GPA=0x%llX RIP=0x%llX expected-RIP=0x%llX\n",
                (unsigned long long)context->Vmcb->Control.ExitCode,
                (unsigned long long)exitInfo1,
                (unsigned long long)exitGpa,
                (unsigned long long)expectedFaultGpa,
                (unsigned long long)guestRip,
                (unsigned long long)expectedFaultRip);
            return STATUS_DATA_ERROR;
        }

        const ULONG shadowAfterFault = *(volatile ULONG*)(
            (PUCHAR)context->GuestMemory.TestShadowPage + context->LastNptValueOffset);
        const ULONG originalSnapshot = *(volatile ULONG*)(
            (PUCHAR)context->GuestMemory.TestOriginalPage + context->LastNptValueOffset);
        if (context->TargetPageSystemVa == nullptr || context->TargetPageMdl == nullptr)
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG pinnedOriginal = *(volatile ULONG*)(
            (PUCHAR)context->TargetPageSystemVa + context->LastNptValueOffset);
        if (shadowAfterFault != context->GuestMemory.TestExpectedValue ||
            originalSnapshot != context->GuestMemory.TestExpectedValue ||
            pinnedOriginal != context->GuestMemory.TestExpectedValue)
        {
            DbgPrint("[SVM][NPF][FAIL] ShadowAfterFault=%lu OriginalSnapshot=%lu PinnedOriginal=%lu Expected=%lu\n",
                shadowAfterFault, originalSnapshot, pinnedOriginal,
                context->GuestMemory.TestExpectedValue);
            return STATUS_DATA_ERROR;
        }

        // Retry the faulting Guest store after the NPT leaf is writable.
        // The VMCB RIP remains at the MOV instruction; one bounded re-entry
        // lets that instruction complete before the Guest reaches VMMCALL.
        status = RunGuestReentryOnce(context);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM][NPF][RESUME][FAIL] Guest re-entry failed: 0x%08X\\n", status);
            return status;
        }

        ULONG64 resumedGuestNextRip = 0;
        status = SvmVmcbValidateVmmcallExit(context->Vmcb, &resumedGuestNextRip);
        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM][NPF][RESUME][FAIL] Expected VMMCALL after retry; ExitCode=0x%llX RIP=0x%llX NextRIP=0x%llX status=0x%08X\\n",
                (unsigned long long)context->Vmcb->Control.ExitCode,
                (unsigned long long)context->Vmcb->StateSave.Rip,
                (unsigned long long)context->Vmcb->Control.NextRip, status);
            return status;
        }

        const ULONG shadowAfterResume = *(volatile ULONG*)(
            (PUCHAR)context->GuestMemory.TestShadowPage + context->LastNptValueOffset);
        const ULONG originalAfterResume = *(volatile ULONG*)(
            (PUCHAR)context->TargetPageSystemVa + context->LastNptValueOffset);
        if (shadowAfterResume != context->GuestMemory.TestReplacementValue ||
            originalAfterResume != context->GuestMemory.TestExpectedValue)
        {
            DbgPrint("[SVM][NPF][RESUME][FAIL] Guest Shadow=%lu expected=%lu Original=%lu expected=%lu\\n",
                shadowAfterResume, context->GuestMemory.TestReplacementValue,
                originalAfterResume, context->GuestMemory.TestExpectedValue);
            return STATUS_DATA_ERROR;
        }

        context->NptFaultObserved = TRUE;
        context->NptFaultInfo1 = exitInfo1;
        context->NptFaultGpa = exitGpa;
        context->NptFaultGuestRip = guestRip;
        context->LastNptShadowValue = shadowAfterResume;
        context->LastNptOriginalValue = originalAfterResume;
        context->VmrunPassed = TRUE;

        SVM_EVENT("[SVM][NPF][RESUME] PASS CPU G%u:N%u NPF-RIP=0x%llX GuestStore=%lu OriginalAtVA=%lu unchanged; ReExit=VMMCALL GuestRAX=0x%llX NextRIP=0x%llX; Host MSR restore PASS\\n",
            context->ProcessorNumber.Group, context->ProcessorNumber.Number,
            (unsigned long long)guestRip,
            shadowAfterResume, originalAfterResume,
            (unsigned long long)context->Vmcb->StateSave.Rax,
            (unsigned long long)resumedGuestNextRip);
        return STATUS_SUCCESS;
    }
#endif
    status = SvmVmcbValidateVmmcallExit(context->Vmcb, &guestNextRip);
    if (!NT_SUCCESS(status))
        return status;

#if !SVM_SVM_ONLY_MODE
    if (context->DualReadTestEnabled)
    {
        if (context->TargetPageSystemVa == nullptr)
            return STATUS_INVALID_DEVICE_STATE;
        const ULONG guestReadCount = *(volatile ULONG*)((PUCHAR)context->GuestMemory.StackPage + 0x100);
        const ULONG guestLastRead = *(volatile ULONG*)((PUCHAR)context->GuestMemory.StackPage + 0x104);
        const ULONG pinnedOriginal = *(volatile ULONG*)((PUCHAR)context->TargetPageSystemVa + context->LastNptValueOffset);
        if (guestReadCount != 10000 || guestLastRead != context->GuestMemory.TestReplacementValue ||
            pinnedOriginal != context->GuestMemory.TestExpectedValue)
        {
            SVM_EVENT("[SVM][NPT][SAMEGVA][FAIL] GVA=0x%llX GuestReadCount=%lu expected=10000 LastGuestRead=%lu expected=%lu HostOriginal=%lu expected=%lu\n",
                (unsigned long long)context->TargetProcessAddress, guestReadCount, guestLastRead,
                context->GuestMemory.TestReplacementValue, pinnedOriginal, context->GuestMemory.TestExpectedValue);
            return STATUS_DATA_ERROR;
        }
        context->LastGuestOriginalRead = guestLastRead;
        context->LastGuestShadowRead = guestLastRead;
        context->LastNptOriginalValue = pinnedOriginal;
        context->VmrunPassed = TRUE;
        SVM_EVENT("[SVM][NPT][SAMEGVA] BOUNDED LOOP PASS GVA=0x%llX GuestReadCount=%lu LastGuestRead=%lu HostOriginal=%lu; one VMRUN, one Guest loop, Shadow HPA isolated\n",
            (unsigned long long)context->TargetProcessAddress, guestReadCount, guestLastRead, pinnedOriginal);
        return STATUS_SUCCESS;
    }
#endif

#if !SVM_SVM_ONLY_MODE
    if (context->RangeTestEnabled)
    {
        if (context->TargetRangeMdl == nullptr ||
            context->TargetRangeSystemVa == nullptr ||
            context->RangeTestAddress < context->TargetRangeBaseVa ||
            context->RangeTestOffset >=
                (context->TargetRangePageCount * SVM_GUEST_PAGE_SIZE))
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG pageIndex = context->RangeTestOffset /
            (ULONG)SVM_GUEST_PAGE_SIZE;
        const ULONG pageOffset = context->RangeTestOffset &
            (ULONG)(SVM_GUEST_PAGE_SIZE - 1);
        if (pageIndex >= context->TargetRangeMappedPageCount ||
            context->TargetRangePages[pageIndex].ShadowPage == nullptr ||
            context->Vmcb->StateSave.Rax != SVM_GUEST_TEST_SIGNATURE)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] RANGE GUEST exit/signature validation failed ExitCode=0x%llX RAX=0x%llX\n",
                (unsigned long long)context->Vmcb->Control.ExitCode,
                (unsigned long long)context->Vmcb->StateSave.Rax);
            return STATUS_DATA_ERROR;
        }

        const ULONG shadowValue = *(volatile ULONG*)(
            (PUCHAR)context->TargetRangePages[pageIndex].ShadowPage + pageOffset);
        volatile LONG* originalWord = (volatile LONG*)(
            (PUCHAR)context->TargetRangeSystemVa + context->RangeTestOffset);
        const ULONG originalBeforeCommit = (ULONG)*originalWord;
        if (shadowValue != context->RangeTestReplacementValue ||
            originalBeforeCommit != context->RangeTestExpectedValue)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] RANGE GUEST verify shadow=%lu expected=%lu original=%lu expected=%lu; writeback skipped\\n",
                shadowValue, context->RangeTestReplacementValue,
                originalBeforeCommit, context->RangeTestExpectedValue);
            return STATUS_DATA_ERROR;
        }

        // Preserve the dual-view contract: Guest writes are confined to the
        // Shadow HPA selected by NPT. Never copy the replacement back to the
        // pinned original process page.
        KeMemoryBarrier();
        const ULONG originalAfterGuest = (ULONG)*originalWord;
        if (originalAfterGuest != context->RangeTestExpectedValue)
        {
            SVM_EVENT("[SVM][NPT][PROCESS][FAIL] ORIGINAL CHANGED VA=0x%llX expected=%lu observed=%lu; no writeback performed\\n",
                (unsigned long long)context->RangeTestAddress,
                context->RangeTestExpectedValue, originalAfterGuest);
            return STATUS_DATA_ERROR;
        }

        context->VmrunPassed = TRUE;
        SVM_EVENT("[SVM][NPT][PROCESS][GUEST] SHADOW-ONLY PASS VA=0x%llX GuestReadback=%lu Shadow=%lu OriginalBefore=%lu OriginalAfter=%lu; Guest readback compare, VMMCALL and Host MSR restore PASS\\n",
            (unsigned long long)context->RangeTestAddress,
            context->RangeTestReplacementValue, shadowValue,
            originalBeforeCommit, originalAfterGuest);
        return STATUS_SUCCESS;
    }

    const ULONG64 pageOffset = context->TargetProcessAddress &
        (SVM_GUEST_PAGE_SIZE - 1);
    const ULONG shadowValue =
        *(volatile ULONG*)((PUCHAR)context->GuestMemory.TestShadowPage + pageOffset);
    const ULONG originalSnapshotValue =
        *(volatile ULONG*)((PUCHAR)context->GuestMemory.TestOriginalPage + pageOffset);
    const ULONG expectedValue = context->GuestMemory.TestExpectedValue;
    const ULONG replacementValue = context->GuestMemory.TestReplacementValue;
    // Standalone VMRUN uses an isolated fixture: Original=25, Shadow starts at 25.
    // Process-backed runs snapshot the target value into TestOriginalPage.
    const ULONG originalExpectedValue =
        (context->TargetPageMdl != nullptr) ? expectedValue : 25;
    if (shadowValue != replacementValue ||
        originalSnapshotValue != originalExpectedValue)
    {
        DbgPrint("[SVM][NPT][TEST] FAIL: shadow=%lu expected=%lu original-snapshot=%lu expected-original=%lu\n",
            shadowValue, replacementValue, originalSnapshotValue, originalExpectedValue);
        return STATUS_DATA_ERROR;
    }

    if (context->TargetPageMdl != nullptr)
    {
        // The original user page is pinned by an MDL for the entire Guest run.
        // Compare through its non-executable system mapping, not by re-resolving
        // a potentially remapped user VA after the process has changed state.
        if (context->TargetPageSystemVa == nullptr)
            return STATUS_INVALID_DEVICE_STATE;

        const ULONG targetValue =
            *(volatile ULONG*)((PUCHAR)context->TargetPageSystemVa + pageOffset);
        if (targetValue != expectedValue)
        {
            DbgPrint("[SVM][NPT][PROCESS] FAIL: pinned original page value=%lu expected=%lu\n",
                targetValue, expectedValue);
            return STATUS_DATA_ERROR;
        }
        DbgPrint("[SVM][NPT][PROCESS] Pinned original process page unchanged PID=%lu VA=0x%llX value=%lu PASS\n",
            context->TargetProcessId,
            (unsigned long long)context->TargetProcessAddress,
            targetValue);
    }
    else
    {
        DbgPrint("[SVM][NPT][TEST] Standalone fixture Original=%lu unchanged; Shadow=%lu verified\n",
            originalSnapshotValue, shadowValue);
    }

    DbgPrint("[SVM][NPT][TEST] PASS: Guest VA=0x%llX read=%lu; NPT GPA=0x%llX -> Shadow HPA=0x%llX write=%lu; original snapshot=%lu unchanged\n",
        (unsigned long long)context->GuestMemory.TestDataGva,
        expectedValue,
        (unsigned long long)context->GuestMemory.TestDataGpa,
        (unsigned long long)context->GuestMemory.TestShadowHostPa.QuadPart,
        shadowValue, originalSnapshotValue);
#endif

    context->VmrunPassed = TRUE;
#if SVM_SVM_ONLY_MODE
    SVM_EVENT("[SVM][VMRUN] PASS CPU G%u:N%u Exit=VMMCALL GuestRAX=0x%08X NextRIP=0x%llX; Host EFER/VM_HSAVE_PA restored\n",
        context->ProcessorNumber.Group,
        context->ProcessorNumber.Number,
        SVM_GUEST_VMMCALL_SIGNATURE,
        (unsigned long long)guestNextRip);
#else
    {
        const ULONG64 valueOffset =
            context->TargetProcessAddress & (SVM_GUEST_PAGE_SIZE - 1);
        const ULONG64 guestDataVa = context->TargetProcessAddress != 0
            ? context->TargetProcessAddress
            : context->GuestMemory.TestDataGva;
        const ULONG originalAtTarget = *(volatile ULONG*)(
            (PUCHAR)context->GuestMemory.TestOriginalPage + valueOffset);
        SVM_EVENT("[SVM][NPT] PASS CPU G%u:N%u NestedPaging=ON GuestVA=0x%llX GuestRead=%lu ShadowWrite=%lu OriginalAtVA=%lu; VMMCALL exit and Host MSR restore PASS\n",
            context->ProcessorNumber.Group, context->ProcessorNumber.Number,
            (unsigned long long)guestDataVa,
            context->GuestMemory.TestExpectedValue,
            context->GuestMemory.TestReplacementValue,
            originalAtTarget);
    }
#endif
    return STATUS_SUCCESS;
#endif // SVM_ENABLE_EXPERIMENTAL_VMRUN
}
static ULONG_PTR SvmDiagnosticBroadcastWorker(_In_ ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);

    PROCESSOR_NUMBER currentProcessor = {};
    KeGetCurrentProcessorNumberEx(&currentProcessor);

    ULONG index = MAXULONG;
    for (ULONG i = 0; i < g_SvmStatus.ProcessorCount; ++i)
    {
        if (g_DiagnosticProcessorNumbers[i].Group == currentProcessor.Group &&
            g_DiagnosticProcessorNumbers[i].Number == currentProcessor.Number)
        {
            index = i;
            break;
        }
    }

    if (index == MAXULONG)
        return 0;

    SVM_CPU_STATUS* cpu = &g_SvmStatus.Cpu[index];
    ULONG cpuInfo[4] = {};

    cpu->Group = currentProcessor.Group;
    cpu->Number = currentProcessor.Number;

    if (IsAmdProcessor())
    {
        __cpuid((int*)cpuInfo, 0x80000000);
        const ULONG maxExtendedLeaf = cpuInfo[0];

        if (maxExtendedLeaf >= 0x80000001)
        {
            __cpuid((int*)cpuInfo, 0x80000001);
            cpu->SvmSupported = (cpuInfo[2] & (1 << 2)) != 0;
        }

        if (cpu->SvmSupported && maxExtendedLeaf >= 0x8000000A)
        {
            __cpuid((int*)cpuInfo, 0x8000000A);
            cpu->SvmRevision = cpuInfo[0];
            cpu->MaxAsid = cpuInfo[1];
            cpu->NptSupported = (cpuInfo[3] & (1 << 0)) != 0;
            cpu->NripsSupported = (cpuInfo[3] & (1 << 3)) != 0;
        }
    }

    // Do not execute RDMSR at IPI_LEVEL; MSR reads are performed per processor
    // at PASSIVE_LEVEL after the broadcast completes.
    cpu->MsrReadSuccess = 0;

    // Each processor writes only to its own array element.
    g_DiagnosticProcessorSeen[index] = TRUE;
    return 0;
}

static VOID ReadDiagnosticMsrsForProcessor(_In_ ULONG Index)
{
    SVM_CPU_STATUS* cpu = &g_SvmStatus.Cpu[Index];
    if (!cpu->SvmSupported || cpu->Number >= (sizeof(KAFFINITY) * 8))
        return;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    GROUP_AFFINITY targetAffinity = {};
    GROUP_AFFINITY previousAffinity = {};
    PROCESSOR_NUMBER currentProcessor = {};

    targetAffinity.Group = cpu->Group;
    targetAffinity.Mask = ((KAFFINITY)1) << cpu->Number;
    KeSetSystemGroupAffinityThread(&targetAffinity, &previousAffinity);
    KeGetCurrentProcessorNumberEx(&currentProcessor);

    if (currentProcessor.Group == cpu->Group &&
        currentProcessor.Number == cpu->Number &&
        IsAmdProcessor())
    {
        __try
        {
            cpu->Efer = __readmsr(0xC0000080);
            cpu->VmCr = __readmsr(0xC0010114);
            cpu->MsrReadSuccess = 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            cpu->Efer = 0;
            cpu->VmCr = 0;
            cpu->MsrReadSuccess = 0;
        }
    }

    KeRevertToUserGroupAffinityThread(&previousAffinity);
}

static VOID DiagnoseAllProcessors()
{
    RtlZeroMemory(&g_SvmStatus, sizeof(g_SvmStatus));
    RtlZeroMemory(g_DiagnosticProcessorNumbers, sizeof(g_DiagnosticProcessorNumbers));
    RtlZeroMemory(g_DiagnosticProcessorSeen, sizeof(g_DiagnosticProcessorSeen));

    g_SvmStatus.Version = 3; // SVM_STATUS includes Nested Page Fault diagnostics.
    g_SvmStatus.VmcbSize = SVM_VMCB_SIZE;
    g_SvmStatus.VmcbAlignment = SVM_VMCB_ALIGNMENT;

    const ULONG activeProcessorCount =
        KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);

    // The shared status structure has a fixed CPU array. Do not silently
    // truncate the machine topology and report a partial scan as complete.
    if (activeProcessorCount > SVM_MAX_PROCESSORS)
    {
        g_SvmStatus.ProcessorCount = SVM_MAX_PROCESSORS;
        g_SvmStatus.DiagnosticSuccess = FALSE;
        SVM_TRACE(
            "[SVM] Active processor count %lu exceeds supported limit %u; diagnostic skipped.\n",
            activeProcessorCount,
            SVM_MAX_PROCESSORS
        );
        return;
    }

    const ULONG processorCount = activeProcessorCount;
    g_SvmStatus.ProcessorCount = processorCount;

    ULONG mappedCount = 0;
    for (ULONG index = 0; index < processorCount; ++index)
    {
        PROCESSOR_NUMBER processorNumber = {};
        NTSTATUS status = KeGetProcessorNumberFromIndex(index, &processorNumber);
        if (!NT_SUCCESS(status))
            continue;

        g_DiagnosticProcessorNumbers[index] = processorNumber;
        ++mappedCount;
    }

    // KeIpiGenericCall invokes the worker on every active logical processor.
    // The worker runs at IPI_LEVEL, so it must not allocate, wait, or touch
    // pageable memory.
    if (mappedCount == processorCount && processorCount != 0)
        KeIpiGenericCall(SvmDiagnosticBroadcastWorker, 0);

    ULONG successfulCount = 0;
    for (ULONG i = 0; i < processorCount; ++i)
    {
        if (g_DiagnosticProcessorSeen[i])
        {
            ReadDiagnosticMsrsForProcessor(i);
            ++successfulCount;
        }
    }

    g_SvmStatus.DiagnosticSuccess =
        (processorCount != 0 && successfulCount == processorCount);

    SVM_TRACE("\n========== SVM CPU SUMMARY ==========\n");
    SVM_TRACE("[SVM] CPU callbacks: %lu/%lu\n", successfulCount, processorCount);

    if (processorCount != 0)
    {
        const SVM_CPU_STATUS* base = &g_SvmStatus.Cpu[0];
        SVM_TRACE("[SVM] Common profile: SVM=%s Rev=%lu ASID=%lu NPT=%s NRIPS=%s\n",
            base->SvmSupported ? "YES" : "NO",
            base->SvmRevision,
            base->MaxAsid,
            base->NptSupported ? "YES" : "NO",
            base->NripsSupported ? "YES" : "NO");

        ULONG differentCpuCount = 0;
        for (ULONG i = 0; i < processorCount; ++i)
        {
            const SVM_CPU_STATUS* cpu = &g_SvmStatus.Cpu[i];
            if (!g_DiagnosticProcessorSeen[i] ||
                cpu->SvmSupported != base->SvmSupported ||
                cpu->SvmRevision != base->SvmRevision ||
                cpu->MaxAsid != base->MaxAsid ||
                cpu->NptSupported != base->NptSupported ||
                cpu->NripsSupported != base->NripsSupported ||
                cpu->MsrReadSuccess != base->MsrReadSuccess ||
                (cpu->MsrReadSuccess &&
                    (cpu->Efer != base->Efer || cpu->VmCr != base->VmCr)))
            {
                ++differentCpuCount;
                SVM_TRACE("[SVM][DIFF] CPU index=%lu G%u:N%u callback=%s SVM=%s Rev=%lu ASID=%lu NPT=%s NRIPS=%s MSR=%s EFER=0x%llX VM_CR=0x%llX\n",
                    i, cpu->Group, cpu->Number,
                    g_DiagnosticProcessorSeen[i] ? "YES" : "NO",
                    cpu->SvmSupported ? "YES" : "NO",
                    cpu->SvmRevision, cpu->MaxAsid,
                    cpu->NptSupported ? "YES" : "NO",
                    cpu->NripsSupported ? "YES" : "NO",
                    cpu->MsrReadSuccess ? "OK" : (cpu->SvmSupported ? "FAILED" : "SKIPPED"),
                    (unsigned long long)cpu->Efer,
                    (unsigned long long)cpu->VmCr);
            }
        }
        if (differentCpuCount == 0)
            SVM_TRACE("[SVM] All %lu CPUs have identical capability/MSR-read status.\n", processorCount);
        else
            SVM_TRACE("[SVM] CPUs with differences or read failures: %lu/%lu\n", differentCpuCount, processorCount);
    }
    SVM_TRACE("========== DIAGNOSTIC COMPLETE ==========\n");
}

// ============================================================
// Create / Close
// ============================================================

static NTSTATUS DispatchCreateClose(
    PDEVICE_OBJECT DeviceObject,
    PIRP Irp
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return STATUS_SUCCESS;
}

// ============================================================
// Device Control
// ============================================================

static NTSTATUS DispatchDeviceControl(
    PDEVICE_OBJECT DeviceObject,
    PIRP Irp
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);
    PAGED_CODE();

    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG controlCode =
        stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG outputLength =
        stack->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG inputLength =
        stack->Parameters.DeviceIoControl.InputBufferLength;
    SVM_PROCESS_VALUE_REQUEST processRequest = {};
    SVM_PROCESS_RANGE_REQUEST processRangeRequest = {};
    SVM_SHADOW_WRITE_REQUEST shadowWriteRequest = {};

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;

    if (controlCode != IOCTL_SVM_GET_STATUS &&
        controlCode != IOCTL_SVM_ALLOCATE_VMCB &&
        controlCode != IOCTL_SVM_FREE_VMCB &&
        controlCode != IOCTL_SVM_RUN_VMRUN &&
        controlCode != IOCTL_SVM_RUN_PROCESS_VALUE &&
        controlCode != IOCTL_SVM_MAP_PROCESS_RANGE &&
        controlCode != IOCTL_SVM_UNMAP_PROCESS_RANGE &&
        controlCode != IOCTL_SVM_RUN_PROCESS_RANGE_TEST &&
        controlCode != IOCTL_SVM_WRITE_SHADOW_VALUE)
    {
        status = STATUS_INVALID_DEVICE_REQUEST;
        goto Complete;
    }

    if (outputLength < sizeof(SVM_STATUS) ||
        Irp->AssociatedIrp.SystemBuffer == nullptr ||
        (controlCode == IOCTL_SVM_RUN_PROCESS_VALUE &&
         inputLength < sizeof(SVM_PROCESS_VALUE_REQUEST)) ||
        ((controlCode == IOCTL_SVM_MAP_PROCESS_RANGE ||
          controlCode == IOCTL_SVM_UNMAP_PROCESS_RANGE) &&
         inputLength < sizeof(SVM_PROCESS_RANGE_REQUEST)) ||
        (controlCode == IOCTL_SVM_WRITE_SHADOW_VALUE &&
         inputLength < sizeof(SVM_SHADOW_WRITE_REQUEST)))
    {
        status = STATUS_BUFFER_TOO_SMALL;
        goto Complete;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Complete;
    }

    if (controlCode == IOCTL_SVM_RUN_PROCESS_VALUE)
        RtlCopyMemory(&processRequest, Irp->AssociatedIrp.SystemBuffer, sizeof(processRequest));
    else if (controlCode == IOCTL_SVM_MAP_PROCESS_RANGE ||
        controlCode == IOCTL_SVM_UNMAP_PROCESS_RANGE)
        RtlCopyMemory(&processRangeRequest, Irp->AssociatedIrp.SystemBuffer, sizeof(processRangeRequest));
    else if (controlCode == IOCTL_SVM_WRITE_SHADOW_VALUE)
        RtlCopyMemory(&shadowWriteRequest, Irp->AssociatedIrp.SystemBuffer, sizeof(shadowWriteRequest));

    status = KeWaitForSingleObject(
        &g_VmcbMutex,
        Executive,
        KernelMode,
        FALSE,
        nullptr
    );

    if (!NT_SUCCESS(status))
    {
        goto Complete;
    }

    if (controlCode == IOCTL_SVM_ALLOCATE_VMCB)
    {
        if (!g_SvmStatus.DiagnosticSuccess ||
            g_SvmStatus.ProcessorCount == 0)
        {
            status = STATUS_DEVICE_NOT_READY;
        }
        else if (g_ProcessorContextCount == 0)
        {
            status = AllocateProcessorContexts(g_SvmStatus.ProcessorCount);
        }
        else
        {
            status = STATUS_DEVICE_BUSY;
        }
    }
    else if (controlCode == IOCTL_SVM_FREE_VMCB)
    {
        if (g_ProcessorContextCount != 0)
        {
            FreeProcessorContexts();
            status = STATUS_SUCCESS;
        }
        else
        {
            status = STATUS_NOT_FOUND;
        }
    }
    else if (controlCode == IOCTL_SVM_RUN_PROCESS_VALUE)
    {
#if !SVM_ENABLE_EXPERIMENTAL_VMRUN
        // Reject before touching a caller-selected process address. With the
        // hardware-entry gate closed, preparing/pinning a target page cannot
        // lead to a Guest run and only creates unnecessary kernel state.
        status = STATUS_NOT_SUPPORTED;
        SVM_EVENT("[SVM][NPT][PROCESS] Rejected before snapshot: experimental VMRUN gate is disabled\\n");
#else
        if (g_ProcessorContextCount == 0 || SVM_SVM_ONLY_MODE)
            status = STATUS_DEVICE_NOT_READY;
        else
        {
            status = PrepareProcessValueSnapshot(&processRequest, &g_ProcessorContexts[0]);
            SVM_EVENT("[SVM][NPT][PROCESS] Snapshot preparation status=0x%08X PID=%lu VA=0x%llX\\n",
                status, processRequest.ProcessId, (unsigned long long)processRequest.Address);
            if (NT_SUCCESS(status))
            {
                status = RunSingleCpuVmrunSmokeTest();
                SVM_EVENT("[SVM][NPT][PROCESS] VMRUN pipeline returned NTSTATUS=0x%08X\\n", status);
            }

            // Always unwind the process-page MDL and any armed NPT permission
            // change, including failures partway through snapshot preparation.
            ReleaseTargetProcessPage(&g_ProcessorContexts[0]);
        }
#endif
    }
    else if (controlCode == IOCTL_SVM_MAP_PROCESS_RANGE)
    {
        if (g_ProcessorContextCount == 0 || SVM_SVM_ONLY_MODE)
            status = STATUS_DEVICE_NOT_READY;
        else
        {
            status = PrepareProcessRangeSnapshot(
                &processRangeRequest, &g_ProcessorContexts[0]);
            SVM_EVENT("[SVM][NPT][PROCESS] Range mapping status=0x%08X PID=%lu VA=0x%llX Length=0x%X\n",
                status, processRangeRequest.ProcessId,
                (unsigned long long)processRangeRequest.Address,
                processRangeRequest.Length);
        }
    }
    else if (controlCode == IOCTL_SVM_UNMAP_PROCESS_RANGE)
    {
        if (g_ProcessorContextCount == 0 || SVM_SVM_ONLY_MODE)
            status = STATUS_DEVICE_NOT_READY;
        else
        {
            PSVM_PROCESSOR_CONTEXT rangeContext = &g_ProcessorContexts[0];
            const ULONG64 requestPage = processRangeRequest.Address &
                ~(SVM_GUEST_PAGE_SIZE - 1);
            if (processRangeRequest.ProcessId == 0 ||
                rangeContext->TargetRangeMdl == nullptr ||
                rangeContext->TargetProcessId != processRangeRequest.ProcessId ||
                requestPage < rangeContext->TargetRangeBaseVa ||
                requestPage >= rangeContext->TargetRangeBaseVa +
                    ((ULONG64)rangeContext->TargetRangePageCount * SVM_GUEST_PAGE_SIZE))
            {
                status = STATUS_NOT_FOUND;
            }
            else
            {
                ReleaseTargetProcessRange(rangeContext);
                status = (rangeContext->TargetRangeMdl == nullptr)
                    ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
                SVM_EVENT("[SVM][NPT][UNMAP] PID=%lu VA=0x%llX status=0x%08X\\n",
                    processRangeRequest.ProcessId,
                    (unsigned long long)processRangeRequest.Address, status);
            }
        }
    }
    else if (controlCode == IOCTL_SVM_WRITE_SHADOW_VALUE)
    {
        if (g_ProcessorContextCount == 0 || SVM_SVM_ONLY_MODE)
            status = STATUS_DEVICE_NOT_READY;
        else
            status = WriteMappedShadowValue(
                &shadowWriteRequest, &g_ProcessorContexts[0]);
    }
    else if (controlCode == IOCTL_SVM_RUN_PROCESS_RANGE_TEST)
    {
        PSVM_PROCESSOR_CONTEXT rangeContext =
            (g_ProcessorContextCount != 0) ? &g_ProcessorContexts[0] : nullptr;
        if (rangeContext == nullptr || SVM_SVM_ONLY_MODE ||
            !rangeContext->RangeTestEnabled ||
            rangeContext->TargetRangeMdl == nullptr ||
            rangeContext->TargetRangeSystemVa == nullptr)
        {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else
        {
            SVM_EVENT("[SVM][NPT][PROCESS] Range Guest execution requested; staged mappings retained until VMEXIT verification and FREE VMCB\\n");
            status = RunSingleCpuVmrunSmokeTest();
            SVM_EVENT("[SVM][NPT][PROCESS] Range Guest execution status=0x%08X\\n", status);
        }
    }
    else if (controlCode == IOCTL_SVM_RUN_VMRUN)
    {
        // The worker has a compile-time fail-closed branch before any SVM MSR access.
        if (g_ProcessorContextCount != 0)
        {
            g_ProcessorContexts[0].NptFaultObserved = FALSE;
            g_ProcessorContexts[0].NptFaultInfo1 = 0;
            g_ProcessorContexts[0].NptFaultGpa = 0;
            g_ProcessorContexts[0].NptFaultGuestRip = 0;
        }
        SVM_EVENT("[SVM][IOCTL] IOCTL_SVM_RUN_VMRUN received; safety gate evaluated by worker\n");
        status = RunSingleCpuVmrunSmokeTest();
        SVM_EVENT("[SVM][IOCTL] VMRUN request returned NTSTATUS=0x%08X\n", status);
    }
    else
    {
        status = STATUS_SUCCESS;
    }

    if (NT_SUCCESS(status))
    {
        PSVM_STATUS result =
            (PSVM_STATUS)Irp->AssociatedIrp.SystemBuffer;

        RtlCopyMemory(result, &g_SvmStatus, sizeof(SVM_STATUS));

        result->Flags = SVM_FLAG_DRIVER_LOADED;
#if !SVM_SVM_ONLY_MODE
        result->NptEnabled = 1;
        if (g_ProcessorContextCount != 0)
        {
            const SVM_PROCESSOR_CONTEXT* nptContext = &g_ProcessorContexts[0];
            if (nptContext->VmrunExecuted)
                result->NptTestExecuted = 1;
            if (controlCode == IOCTL_SVM_WRITE_SHADOW_VALUE &&
                nptContext->TargetRangeSystemVa != nullptr &&
                nptContext->RangeTestEnabled)
            {
                const ULONG64 relative = shadowWriteRequest.Address -
                    nptContext->TargetRangeBaseVa;
                const ULONG pageIndex = (ULONG)(relative / SVM_GUEST_PAGE_SIZE);
                const ULONG pageOffset = (ULONG)(relative & (SVM_GUEST_PAGE_SIZE - 1));
                if (pageIndex < nptContext->TargetRangeMappedPageCount &&
                    nptContext->TargetRangePages[pageIndex].ShadowPage != nullptr)
                {
                    result->OriginalValue = *(volatile ULONG*)(
                        (PUCHAR)nptContext->TargetRangeSystemVa +
                        ((SIZE_T)pageIndex * SVM_GUEST_PAGE_SIZE) + pageOffset);
                    result->ShadowWriteValue = *(volatile ULONG*)(
                        (PUCHAR)nptContext->TargetRangePages[pageIndex].ShadowPage +
                        pageOffset);
                    result->GuestReadValue = result->ShadowWriteValue;
                    result->NptTestPassed =
                        (result->OriginalValue == shadowWriteRequest.ExpectedOriginalValue &&
                         result->ShadowWriteValue == shadowWriteRequest.ReplacementValue) ? 1 : 0;
                }
            }
            else if (nptContext->DualReadTestEnabled && nptContext->VmrunPassed)
            {
                // The process MDL is released before the IOCTL result is copied;
                // report the host-side Original value captured during Guest exit.
                // Both Guest reads use the same target GVA, which NPT maps to
                // the Shadow page; therefore both must equal ReplacementValue.
                const ULONG hostOriginal = nptContext->LastNptOriginalValue;
                result->GuestReadValue = nptContext->LastGuestOriginalRead;
                result->ShadowWriteValue = nptContext->LastGuestShadowRead;
                result->OriginalValue = hostOriginal;
                result->NptTestPassed =
                    (nptContext->LastGuestOriginalRead ==
                        nptContext->GuestMemory.TestReplacementValue &&
                     nptContext->LastGuestShadowRead ==
                        nptContext->GuestMemory.TestReplacementValue &&
                     hostOriginal == nptContext->GuestMemory.TestExpectedValue) ? 1 : 0;
            }
            else if (nptContext->RangeTestEnabled &&
                nptContext->VmrunPassed &&
                nptContext->TargetRangeSystemVa != nullptr)
            {
                const ULONG pageIndex = nptContext->RangeTestOffset /
                    (ULONG)SVM_GUEST_PAGE_SIZE;
                const ULONG pageOffset = nptContext->RangeTestOffset &
                    (ULONG)(SVM_GUEST_PAGE_SIZE - 1);
                if (pageIndex < nptContext->TargetRangeMappedPageCount &&
                    nptContext->TargetRangePages[pageIndex].ShadowPage != nullptr)
                {
                    const ULONG shadowValue = *(volatile ULONG*)(
                        (PUCHAR)nptContext->TargetRangePages[pageIndex].ShadowPage + pageOffset);
                    const ULONG originalValue = *(volatile ULONG*)(
                        (PUCHAR)nptContext->TargetRangeSystemVa + nptContext->RangeTestOffset);
                    result->NptTestPassed =
                        (shadowValue == nptContext->RangeTestReplacementValue &&
                         originalValue == nptContext->RangeTestExpectedValue) ? 1 : 0;
                    // VMMCALL success is reachable only after the Guest reread
                    // compared equal to the staged replacement value.
                    result->GuestReadValue = nptContext->RangeTestReplacementValue;
                    result->ShadowWriteValue = shadowValue;
                    result->OriginalValue = originalValue;
                }
            }
            else if (nptContext->VmrunPassed &&
                nptContext->GuestMemory.TestShadowPage != nullptr &&
                nptContext->GuestMemory.TestOriginalPage != nullptr)
            {
                const ULONG64 valueOffset = nptContext->LastNptValueOffset;
                ULONG shadowValue = *(volatile ULONG*)(
                    (PUCHAR)nptContext->GuestMemory.TestShadowPage + valueOffset);
                ULONG originalValue = *(volatile ULONG*)(
                    (PUCHAR)nptContext->GuestMemory.TestOriginalPage + valueOffset);
                if (nptContext->NptFaultObserved)
                {
                    // Report the values sampled after the retried Guest store:
                    // Shadow must contain the replacement while the pinned
                    // original process page must retain the expected value.
                    shadowValue = nptContext->LastNptShadowValue;
                    originalValue = nptContext->LastNptOriginalValue;
                    result->NptTestPassed =
                        (shadowValue == nptContext->GuestMemory.TestReplacementValue &&
                         originalValue == nptContext->GuestMemory.TestExpectedValue) ? 1 : 0;
                }
                else
                {
                    result->NptTestPassed =
                        (shadowValue == nptContext->GuestMemory.TestReplacementValue &&
                         originalValue == nptContext->GuestMemory.TestExpectedValue) ? 1 : 0;
                }
                result->GuestReadValue = nptContext->GuestMemory.TestExpectedValue;
                result->ShadowWriteValue = shadowValue;
                result->OriginalValue = originalValue;
                result->NptFaultObserved = nptContext->NptFaultObserved ? 1 : 0;
                result->NptFaultInfo1 = nptContext->NptFaultInfo1;
                result->NptFaultGpa = nptContext->NptFaultGpa;
                result->NptFaultGuestRip = nptContext->NptFaultGuestRip;
            }
        }
#endif

        if (g_ProcessorContextCount != 0 &&
            g_ProcessorContexts[0].VmrunExecuted)
            result->Flags |= SVM_FLAG_VMRUN_EXECUTED;
        if (g_ProcessorContextCount != 0 &&
            g_ProcessorContexts[0].VmrunPassed)
            result->Flags |= SVM_FLAG_VMRUN_PASSED;

        if (g_ProcessorContextCount != 0 &&
            g_ProcessorContextCount == g_SvmStatus.ProcessorCount)
        {
            BOOLEAN allVmcbVerified = TRUE;
            BOOLEAN allAffinityVerified = TRUE;
            BOOLEAN allSvmStateSaved = TRUE;
            BOOLEAN allSvmAllowed = TRUE;
            BOOLEAN allAligned = TRUE;
            result->Flags |= SVM_FLAG_VMCB_ALLOCATED;
            result->Flags |= SVM_FLAG_HSAVE_ALLOCATED;

            for (ULONG i = 0; i < g_ProcessorContextCount; ++i)
            {
                const SVM_PROCESSOR_CONTEXT* context = &g_ProcessorContexts[i];
                if (!context->VmcbVerified)
                    allVmcbVerified = FALSE;
                if (!context->AffinityVerified)
                    allAffinityVerified = FALSE;
                if (!context->OriginalEferSaved ||
                    !context->OriginalVmHsavePaSaved)
                    allSvmStateSaved = FALSE;
                if (!context->SvmAllowed)
                    allSvmAllowed = FALSE;

                if (context->Vmcb == nullptr || context->Hsave == nullptr ||
                    (((ULONG_PTR)context->Vmcb) & (SVM_VMCB_ALIGNMENT - 1)) != 0 ||
                    (((ULONG64)context->VmcbPhysicalAddress.QuadPart) & (SVM_VMCB_ALIGNMENT - 1)) != 0 ||
                    (((ULONG_PTR)context->Hsave) & (SVM_VMCB_ALIGNMENT - 1)) != 0 ||
                    (((ULONG64)context->HsavePhysicalAddress.QuadPart) & (SVM_VMCB_ALIGNMENT - 1)) != 0)
                    allAligned = FALSE;
            }

            if (allVmcbVerified)
                result->Flags |= SVM_FLAG_VMCB_VERIFIED;
            if (allAffinityVerified)
                result->Flags |= SVM_FLAG_CPU_AFFINITY_VERIFIED;
            if (allSvmStateSaved && allSvmAllowed)
                SVM_DETAIL("[SVM] All CPU original EFER states saved; SVM permission checks passed\n");
            if (allAligned)
            {
                result->Flags |= SVM_FLAG_VMCB_ALIGNED;
                result->Flags |= SVM_FLAG_HSAVE_ALIGNED;
            }
        }

        information = sizeof(SVM_STATUS);
    }

    KeReleaseMutex(&g_VmcbMutex, FALSE);

Complete:
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = information;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}

// ============================================================
// Unload
// ============================================================

static VOID DriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    PAGED_CODE();

    SVM_EVENT("[SVM][LIFECYCLE] DriverUnload entered\n");

    KeWaitForSingleObject(
        &g_VmcbMutex,
        Executive,
        KernelMode,
        FALSE,
        nullptr
    );

    FreeProcessorContexts();

    KeReleaseMutex(&g_VmcbMutex, FALSE);

    UNICODE_STRING symbolicName;
    RtlInitUnicodeString(&symbolicName, SVM_SYMBOLIC_NAME);
    IoDeleteSymbolicLink(&symbolicName);

    if (g_DeviceObject != nullptr)
    {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;
    }

    SVM_EVENT("[SVM][LIFECYCLE] DriverUnload completed\n");
}

// ============================================================
// Driver Entry
// ============================================================

extern "C"
NTSTATUS DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    UNREFERENCED_PARAMETER(RegistryPath);

    // This must be the first driver-owned message: it proves DriverEntry ran.
    SVM_EVENT("[SVM][LIFECYCLE] DriverEntry entered\n");

    KeInitializeMutex(&g_VmcbMutex, 0);

    UNICODE_STRING deviceName;
    UNICODE_STRING symbolicName;

    RtlInitUnicodeString(&deviceName, SVM_DEVICE_NAME);
    RtlInitUnicodeString(&symbolicName, SVM_SYMBOLIC_NAME);

    NTSTATUS status = IoCreateDevice(
        DriverObject,
        0,
        &deviceName,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &g_DeviceObject
    );

    if (!NT_SUCCESS(status))
    {
        SVM_EVENT("[SVM][ERROR] IoCreateDevice failed: 0x%08X\n", status);
        return status;
    }

    status = IoCreateSymbolicLink(&symbolicName, &deviceName);

    if (!NT_SUCCESS(status))
    {
        SVM_EVENT("[SVM][ERROR] IoCreateSymbolicLink failed: 0x%08X\n", status);
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;
        return status;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
    DriverObject->DriverUnload = DriverUnload;

    // Keep the device unavailable until the initial CPU diagnostic is complete.
    // This prevents an early user-mode GET_STATUS from observing a zeroed,
    // partially initialized SVM_STATUS structure.
    DiagnoseAllProcessors();

    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

#if defined(SVM_VERBOSE_LOG)
    SVM_EVENT("[SVM][LIFECYCLE] DriverEntry completed; device initialized; verbose trace ON\n");
#else
    SVM_EVENT("[SVM][LIFECYCLE] DriverEntry completed; device initialized; verbose trace OFF\n");
#endif
    return STATUS_SUCCESS;
}

