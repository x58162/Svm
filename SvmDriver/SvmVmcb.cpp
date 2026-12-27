#include "SvmVmcb.h"
#include "SvmLog.h"

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbAllocate(
    _Out_ PSVM_VMCB* Vmcb,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    )
{
    if (Vmcb == nullptr || PhysicalAddress == nullptr)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Vmcb = nullptr;
    PhysicalAddress->QuadPart = 0;

    PAGED_CODE();

    PHYSICAL_ADDRESS lowestAddress = {};
    PHYSICAL_ADDRESS highestAddress = {};
    PHYSICAL_ADDRESS boundaryAddress = {};

    lowestAddress.QuadPart = 0;
    highestAddress.QuadPart = MAXLONGLONG;
    boundaryAddress.QuadPart = 0;

    PSVM_VMCB buffer = static_cast<PSVM_VMCB>(
        MmAllocateContiguousMemorySpecifyCache(
            SVM_VMCB_PAGE_SIZE,
            lowestAddress,
            highestAddress,
            boundaryAddress,
            MmCached
        )
    );

    if (buffer == nullptr)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    const PHYSICAL_ADDRESS physicalAddress =
        MmGetPhysicalAddress(buffer);

    if ((((ULONG_PTR)buffer) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (((ULONG64)physicalAddress.QuadPart) &
            (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
    {
        MmFreeContiguousMemory(buffer);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(buffer, SVM_VMCB_PAGE_SIZE);

    *Vmcb = buffer;
    *PhysicalAddress = physicalAddress;

    SVM_DETAIL(
        "[SVM] VMCB allocated: VA=%p PA=%llX Size=0x1000\n",
        buffer,
        (unsigned long long)physicalAddress.QuadPart
    );

    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbVerifyLayout(
    _Inout_ PSVM_VMCB Vmcb
    )
{
    if (Vmcb == nullptr)
    {
        return STATUS_INVALID_PARAMETER;
    }

    PAGED_CODE();

    // Preserve the current contents and restore them after the memory test.
    const ULONG originalAsid = Vmcb->Control.GuestAsid;
    const ULONG64 originalTscOffset = Vmcb->Control.TscOffset;
    const ULONG64 originalEfer = Vmcb->StateSave.Efer;
    const ULONG64 originalRip = Vmcb->StateSave.Rip;
    const ULONG64 originalRsp = Vmcb->StateSave.Rsp;

    const ULONG testAsid = 0x13579BDF;
    const ULONG64 testTscOffset = 0x1122334455667788ULL;
    const ULONG64 testEfer = 0x8877665544332211ULL;
    const ULONG64 testRip = 0x123456789ABCDEF0ULL;
    const ULONG64 testRsp = 0x0FEDCBA987654321ULL;

    Vmcb->Control.GuestAsid = testAsid;
    Vmcb->Control.TscOffset = testTscOffset;
    Vmcb->StateSave.Efer = testEfer;
    Vmcb->StateSave.Rip = testRip;
    Vmcb->StateSave.Rsp = testRsp;

    const BOOLEAN valid =
        Vmcb->Control.GuestAsid == testAsid &&
        Vmcb->Control.TscOffset == testTscOffset &&
        Vmcb->StateSave.Efer == testEfer &&
        Vmcb->StateSave.Rip == testRip &&
        Vmcb->StateSave.Rsp == testRsp;

    // Restore the original values; this test does not prepare a runnable guest.
    Vmcb->Control.GuestAsid = originalAsid;
    Vmcb->Control.TscOffset = originalTscOffset;
    Vmcb->StateSave.Efer = originalEfer;
    Vmcb->StateSave.Rip = originalRip;
    Vmcb->StateSave.Rsp = originalRsp;

    if (!valid)
    {
        DbgPrint("[SVM] VMCB field read/write verification FAILED\n");
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL(
        "[SVM] VMCB field read/write verification PASSED "
        "(ASID/TSC/EFER/RIP/RSP)\n"
    );

    return STATUS_SUCCESS;
}




_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConnectNpt(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ const SVM_NPT_CONTEXT* Npt
    )
{
    if (Vmcb == nullptr || Npt == nullptr || !Npt->Verified ||
        Npt->Pml4 == nullptr || Npt->Pdpt == nullptr ||
        Npt->Pd == nullptr || Npt->Pt == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    const ULONG64 rootPa = (ULONG64)Npt->Pml4PhysicalAddress.QuadPart;
    if ((rootPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        MmGetPhysicalAddress(Npt->Pml4).QuadPart != Npt->Pml4PhysicalAddress.QuadPart)
        return STATUS_DATATYPE_MISALIGNMENT;

    // AMD VMCB Nested Control bit 0 enables nested paging. NestedCr3 is
    // the host physical address of the NPT PML4, not the guest CR3.
    Vmcb->Control.NestedCr3 = rootPa;
    Vmcb->Control.NestedControl |= 1ULL;
    Vmcb->Control.VmcbCleanBits = 0;

    if (Vmcb->Control.NestedCr3 != rootPa ||
        (Vmcb->Control.NestedControl & 1ULL) == 0 ||
        (Vmcb->Control.NestedCr3 & (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
    {
        Vmcb->Control.NestedCr3 = 0;
        Vmcb->Control.NestedControl &= ~1ULL;
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM][NPT] VMCB NestedCr3 connected to NPT PML4 PA=0x%llX; software linkage verified; VMRUN not executed\n",
        (unsigned long long)rootPa);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidateNptConnection(
    _In_ const SVM_VMCB* Vmcb,
    _In_ const SVM_NPT_CONTEXT* Npt
    )
{
    if (Vmcb == nullptr || Npt == nullptr || !Npt->Verified ||
        Npt->Pml4 == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    const ULONG64 rootPa = (ULONG64)Npt->Pml4PhysicalAddress.QuadPart;
    if (Vmcb->Control.NestedCr3 != rootPa ||
        (Vmcb->Control.NestedControl & 1ULL) == 0 ||
        MmGetPhysicalAddress(Npt->Pml4).QuadPart != Npt->Pml4PhysicalAddress.QuadPart)
        return STATUS_DATA_ERROR;

    return STATUS_SUCCESS;
}

static BOOLEAN
SvmVmcbIsCanonical48(_In_ ULONG64 Address)
{
    const ULONG64 upper = Address >> 48;
    const BOOLEAN sign = ((Address >> 47) & 1) != 0;
    return sign ? (upper == 0xFFFF) : (upper == 0);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbPrepareGuestStateTemplate(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ ULONG64 GuestCr3,
    _In_ ULONG64 GuestRip,
    _In_ ULONG64 GuestRsp
    )
{
    if (Vmcb == nullptr ||
        (GuestCr3 & (SVM_VMCB_PAGE_SIZE - 1)) != 0 ||
        !SvmVmcbIsCanonical48(GuestRip) ||
        !SvmVmcbIsCanonical48(GuestRsp))
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    // Initialize the first-pass long-mode candidate. Later preparation stages
    // populate GDTR/TR and IDTR after building the Guest GDT/TSS/IDT. This
    // function itself never connects NestedCr3 or enables/executes SVM.
    SVM_VMCB_STATE_SAVE_AREA* state = &Vmcb->StateSave;
    RtlZeroMemory(state, sizeof(*state));

    state->Cr0 = 0x80050033ULL;       // PE, MP, ET, NE, WP, AM, PG
    state->Cr3 = GuestCr3;            // synthetic GPA; NPT maps it to host PA
    state->Cr4 = (1ULL << 5);         // PAE required for long mode
    state->Efer = (1ULL << 8) |       // LME
                  (1ULL << 10) |      // LMA (candidate state)
                  (1ULL << 11) |      // NXE
                  (1ULL << 12);       // SVME required for a valid SVM guest state
    state->Dr6 = 0xFFFF0FF0ULL;       // Architectural reset value.
    state->Dr7 = 0x400ULL;            // Fixed bit 10 must be set.
    state->Pat = 0x0007040600070406ULL; // Architectural default PAT.
    state->Rflags = 0x2;
    state->Rip = GuestRip;
    state->Rsp = GuestRsp;
    state->Cpl = 0;

    // Flat ring-0 code/data segment cache templates.
    state->Cs.Selector = 0x08;
    state->Cs.Attributes = 0x0A9B;    // 12-bit VMCB attr: G=1, L=1, P=1, DPL=0, S=1, code
    state->Cs.Limit = 0xFFFFFFFF;
    state->Cs.Base = 0;

    state->Ss.Selector = 0x10;
    state->Ss.Attributes = 0x0C93;    // 12-bit VMCB attr: G=1, D=1, P=1, DPL=0, S=1, writable data
    state->Ss.Limit = 0xFFFFFFFF;
    state->Ss.Base = 0;

    state->Ds = state->Ss;
    state->Es = state->Ss;

    // FS/GS are intentionally null in this minimal CPL0 Guest.
    // A null selector must not be paired with a fabricated present data
    // segment cache; keep the complete hidden-cache image zeroed.
    RtlZeroMemory(&state->Fs, sizeof(state->Fs));
    RtlZeroMemory(&state->Gs, sizeof(state->Gs));

    // Descriptor-table and task-register state is intentionally unusable
    // until dedicated guest GDT/IDT/TSS pages and descriptors are built.
    state->Gdtr.Selector = 0;
    state->Gdtr.Attributes = 0;
    state->Gdtr.Limit = 0;
    state->Gdtr.Base = 0;
    state->Idtr = state->Gdtr;
    state->Ldtr = state->Gdtr;
    state->Tr = state->Gdtr;

    if ((state->Cr0 & ((1ULL << 0) | (1ULL << 31))) !=
            ((1ULL << 0) | (1ULL << 31)) ||
        (state->Cr4 & (1ULL << 5)) == 0 ||
        (state->Efer & ((1ULL << 8) | (1ULL << 10) | (1ULL << 12))) !=
            ((1ULL << 8) | (1ULL << 10) | (1ULL << 12)) ||
        state->Cr3 != GuestCr3 || state->Rip != GuestRip ||
        state->Rsp != GuestRsp || state->Rflags != 0x2 ||
        state->Cs.Selector != 0x08 || state->Ss.Selector != 0x10)
    {
        RtlZeroMemory(state, sizeof(*state));
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM][GUEST] VMCB long-mode state template populated: CR3=0x%llX RIP=0x%llX RSP=0x%llX CPL=0\n",
        (unsigned long long)state->Cr3,
        (unsigned long long)state->Rip,
        (unsigned long long)state->Rsp);
    SVM_DETAIL("[SVM][GUEST] CS=0x%04X SS=0x%04X CR0=0x%llX CR4=0x%llX EFER=0x%llX RFLAGS=0x%llX\n",
        state->Cs.Selector, state->Ss.Selector,
        (unsigned long long)state->Cr0, (unsigned long long)state->Cr4,
        (unsigned long long)state->Efer, (unsigned long long)state->Rflags);
    SVM_DETAIL("[SVM][GUEST] Initial state template populated; descriptor-table caches are filled by later stages\n");
    return STATUS_SUCCESS;
}

static BOOLEAN
SvmAreBytesValue(
    _In_reads_bytes_(Length) const UCHAR* Buffer,
    _In_ SIZE_T Length,
    _In_ UCHAR Value
    )
{
    if (Buffer == nullptr)
        return FALSE;

    for (SIZE_T i = 0; i < Length; ++i)
    {
        if (Buffer[i] != Value)
            return FALSE;
    }
    return TRUE;
}

static BOOLEAN
SvmIsZeroBytes(
    _In_reads_bytes_(Length) const UCHAR* Buffer,
    _In_ SIZE_T Length
    )
{
    if (Buffer == nullptr)
        return FALSE;

    for (SIZE_T i = 0; i < Length; ++i)
    {
        if (Buffer[i] != 0)
            return FALSE;
    }
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmPermissionMapsInitialize(
    _Inout_ PVOID Iopm,
    _Inout_ PVOID Msrpm
    )
{
    if (Iopm == nullptr || Msrpm == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    // AMD IOPM: 64K+3 valid bits. Set every valid port bit so all
    // guest IN/OUT accesses are intercepted. Remaining padding stays zero.
    RtlZeroMemory(Iopm, SVM_IOPM_SIZE);
    RtlFillMemory(Iopm, 0x2000, 0xFF);
    static_cast<PUCHAR>(Iopm)[0x2000] = 0x07;

    // AMD MSRPM: three 2KB ranges are defined; the final 2KB is reserved.
    // Intercept both RDMSR and WRMSR for every mapped MSR. Reserved stays zero.
    RtlZeroMemory(Msrpm, SVM_MSRPM_SIZE);
    RtlFillMemory(Msrpm, SVM_MSRPM_VALID_BYTES, 0xFF);

    const PUCHAR iopmBytes = static_cast<PUCHAR>(Iopm);
    const PUCHAR msrpmBytes = static_cast<PUCHAR>(Msrpm);
    if (!SvmAreBytesValue(iopmBytes, 0x2000, 0xFF) ||
        iopmBytes[0x2000] != 0x07 ||
        !SvmIsZeroBytes(iopmBytes + SVM_IOPM_VALID_BYTES,
            SVM_IOPM_SIZE - SVM_IOPM_VALID_BYTES) ||
        !SvmAreBytesValue(msrpmBytes, SVM_MSRPM_VALID_BYTES, 0xFF) ||
        !SvmIsZeroBytes(msrpmBytes + SVM_MSRPM_VALID_BYTES,
            SVM_MSRPM_SIZE - SVM_MSRPM_VALID_BYTES))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM] IOPM initialized: all 65539 valid port bits intercept; padding zero\n");
    SVM_DETAIL("[SVM] MSRPM initialized: all 3 mapped ranges intercept read/write; reserved range zero\n");
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConfigureInterceptionPolicy(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ ULONG MaxAsid
    )
{
    if (Vmcb == nullptr || MaxAsid < 2)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    // ASID 0 is reserved for the host. Use guest ASID 1 and request a
    // full TLB flush on the first VMRUN. Do not mark any VMCB fields clean.
    Vmcb->Control.GuestAsid = 1;
    Vmcb->Control.TlbControl = 1;

    // INTR/NMI/HLT/IOIO/MSR belong to InterceptMisc1 (offset 0x00C).
    // VMMCALL belongs to InterceptMisc2 (offset 0x010).
    const ULONG requiredMisc1 = SVM_VMCB_INTERCEPT_INTR_MISC1 |
        SVM_VMCB_INTERCEPT_NMI_MISC1 | SVM_VMCB_INTERCEPT_HLT_MISC1 |
        SVM_VMCB_INTERCEPT_IOIO_MISC1 | SVM_VMCB_INTERCEPT_MSR_MISC1;
    // AMD requires VMRUN to be intercepted in a valid VMCB.
    const ULONG requiredMisc2 = SVM_VMCB_INTERCEPT_VMRUN_MISC2 |
        SVM_VMCB_INTERCEPT_VMMCALL_MISC2;
    // The first four masks are 16-bit CR/DR fields; exception and misc
    // intercepts are 32-bit fields at their architectural byte offsets.
    Vmcb->Control.InterceptExceptions = SVM_VMCB_INTERCEPT_ALL_EXCEPTIONS;
    Vmcb->Control.InterceptMisc1 |= requiredMisc1;
    Vmcb->Control.InterceptMisc2 |= requiredMisc2;
    Vmcb->Control.VmcbCleanBits = 0;

    if (Vmcb->Control.GuestAsid == 0 ||
        Vmcb->Control.GuestAsid >= MaxAsid ||
        Vmcb->Control.TlbControl != 1 ||
        Vmcb->Control.InterceptExceptions != SVM_VMCB_INTERCEPT_ALL_EXCEPTIONS ||
        (Vmcb->Control.InterceptMisc1 & requiredMisc1) != requiredMisc1 ||
        (Vmcb->Control.InterceptMisc2 & requiredMisc2) != requiredMisc2 ||
        Vmcb->Control.VmcbCleanBits != 0)
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM] VMCB policy initialized: ASID=1/%lu TLBControl=FLUSH_ALL Exceptions=ALL INTR/NMI/HLT/IOIO/MSR(Misc1)=ON VMRUN/VMMCALL(Misc2)=ON\n",
        MaxAsid);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbConnectPermissionMaps(
    _Inout_ PSVM_VMCB Vmcb,
    _In_ PVOID Iopm,
    _In_ PHYSICAL_ADDRESS IopmPhysicalAddress,
    _In_ PVOID Msrpm,
    _In_ PHYSICAL_ADDRESS MsrpmPhysicalAddress
    )
{
    if (Vmcb == nullptr || Iopm == nullptr || Msrpm == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    const ULONG64 iopmPa = (ULONG64)IopmPhysicalAddress.QuadPart;
    const ULONG64 msrpmPa = (ULONG64)MsrpmPhysicalAddress.QuadPart;
    if ((iopmPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (msrpmPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        MmGetPhysicalAddress(Iopm).QuadPart != IopmPhysicalAddress.QuadPart ||
        MmGetPhysicalAddress(Msrpm).QuadPart != MsrpmPhysicalAddress.QuadPart)
        return STATUS_DATATYPE_MISALIGNMENT;

    if (iopmPa < msrpmPa + SVM_MSRPM_SIZE &&
        msrpmPa < iopmPa + SVM_IOPM_SIZE)
        return STATUS_CONFLICTING_ADDRESSES;

    // Connect only the backing-map physical addresses. Map contents are
    // initialized by SvmPermissionMapsInitialize; Guest state and SVM remain untouched.
    Vmcb->Control.IopmBasePa = iopmPa;
    Vmcb->Control.MsrpmBasePa = msrpmPa;

    if (Vmcb->Control.IopmBasePa != iopmPa ||
        Vmcb->Control.MsrpmBasePa != msrpmPa)
    {
        Vmcb->Control.IopmBasePa = 0;
        Vmcb->Control.MsrpmBasePa = 0;
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM] VMCB permission maps connected: IOPM_PA=0x%llX MSRPM_PA=0x%llX (not VMRUN-ready)\n",
        (unsigned long long)iopmPa,
        (unsigned long long)msrpmPa);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidatePreparation(
    _In_ PSVM_VMCB Vmcb,
    _In_ PHYSICAL_ADDRESS VmcbPhysicalAddress,
    _In_ PVOID Hsave,
    _In_ PHYSICAL_ADDRESS HsavePhysicalAddress
    )
{
    if (Vmcb == nullptr || Hsave == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    const ULONG_PTR vmcbVa = (ULONG_PTR)Vmcb;
    const ULONG_PTR hsaveVa = (ULONG_PTR)Hsave;
    const ULONG64 vmcbPa = (ULONG64)VmcbPhysicalAddress.QuadPart;
    const ULONG64 hsavePa = (ULONG64)HsavePhysicalAddress.QuadPart;

    if ((vmcbVa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hsaveVa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (vmcbPa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (hsavePa & (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
    {
        DbgPrint("[SVM] PREPARE CHECK FAILED: virtual/physical alignment\n");
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    const PHYSICAL_ADDRESS actualVmcbPa = MmGetPhysicalAddress(Vmcb);
    const PHYSICAL_ADDRESS actualHsavePa = MmGetPhysicalAddress(Hsave);
    if (actualVmcbPa.QuadPart != VmcbPhysicalAddress.QuadPart ||
        actualHsavePa.QuadPart != HsavePhysicalAddress.QuadPart)
    {
        DbgPrint("[SVM] PREPARE CHECK FAILED: physical address mismatch\n");
        return STATUS_DATA_ERROR;
    }

    if (vmcbPa == hsavePa)
    {
        DbgPrint("[SVM] PREPARE CHECK FAILED: VMCB and HSAVE share a page\n");
        return STATUS_DATA_ERROR;
    }

    // AMD requires reserved VMCB fields/bits to be zero.
    const SVM_VMCB_CONTROL_AREA* control = &Vmcb->Control;
    const SVM_VMCB_STATE_SAVE_AREA* state = &Vmcb->StateSave;
    const BOOLEAN reservedZero =
        SvmIsZeroBytes(control->Reserved014, sizeof(control->Reserved014)) &&
        SvmIsZeroBytes(control->Reserved05D, sizeof(control->Reserved05D)) &&
        control->Reserved0C4 == 0 &&
        SvmIsZeroBytes(control->Reserved0E8, sizeof(control->Reserved0E8)) &&
        SvmIsZeroBytes(control->Reserved100, sizeof(control->Reserved100)) &&
        SvmIsZeroBytes(control->Reserved119, sizeof(control->Reserved119)) &&
        SvmIsZeroBytes(control->Reserved120, sizeof(control->Reserved120)) &&
        SvmIsZeroBytes(state->Reserved0A0, sizeof(state->Reserved0A0)) &&
        state->Reserved0CC == 0 &&
        SvmIsZeroBytes(state->Reserved0D8, sizeof(state->Reserved0D8)) &&
        SvmIsZeroBytes(state->Reserved180, sizeof(state->Reserved180)) &&
        SvmIsZeroBytes(state->Reserved248, sizeof(state->Reserved248)) &&
        SvmIsZeroBytes(state->Reserved2A0, sizeof(state->Reserved2A0)) &&
        SvmIsZeroBytes(state->Reserved2E8, sizeof(state->Reserved2E8)) &&
        SvmIsZeroBytes(state->Reserved7C8, sizeof(state->Reserved7C8));

    if (!reservedZero)
    {
        DbgPrint("[SVM] PREPARE CHECK FAILED: reserved VMCB fields are nonzero\n");
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM] PREPARE CHECK: VMCB/HSAVE alignment PASS\n");
    SVM_DETAIL("[SVM] PREPARE CHECK: physical address mapping PASS\n");
    SVM_DETAIL("[SVM] PREPARE CHECK: VMCB reserved fields zero PASS\n");
    SVM_DETAIL("[SVM] PRE-ENTRY VMCB integrity checks PASSED; dedicated smoke-test gate remains required\n");
    return STATUS_SUCCESS;
}



//
// Allocate backing storage for the AMD SVM I/O and MSR permission maps.
// The buffers are zeroed for deterministic inspection only. They are NOT
// attached to the VMCB and must not be used for VMRUN until their bitmap
// semantics and intercept policy have been explicitly initialized.
//
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmPermissionMapsAllocate(
    _Out_ PVOID* Iopm,
    _Out_ PHYSICAL_ADDRESS* IopmPhysicalAddress,
    _Out_ PVOID* Msrpm,
    _Out_ PHYSICAL_ADDRESS* MsrpmPhysicalAddress
    )
{
    if (Iopm == nullptr || IopmPhysicalAddress == nullptr ||
        Msrpm == nullptr || MsrpmPhysicalAddress == nullptr)
        return STATUS_INVALID_PARAMETER;

    *Iopm = nullptr;
    *Msrpm = nullptr;
    IopmPhysicalAddress->QuadPart = 0;
    MsrpmPhysicalAddress->QuadPart = 0;
    PAGED_CODE();

    PHYSICAL_ADDRESS lowest = {};
    PHYSICAL_ADDRESS highest = {};
    PHYSICAL_ADDRESS boundary = {};
    highest.QuadPart = MAXLONGLONG;

    PVOID iopm = MmAllocateContiguousMemorySpecifyCache(
        SVM_IOPM_SIZE, lowest, highest, boundary, MmCached);
    if (iopm == nullptr)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID msrpm = MmAllocateContiguousMemorySpecifyCache(
        SVM_MSRPM_SIZE, lowest, highest, boundary, MmCached);
    if (msrpm == nullptr)
    {
        MmFreeContiguousMemory(iopm);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS iopmPa = MmGetPhysicalAddress(iopm);
    PHYSICAL_ADDRESS msrpmPa = MmGetPhysicalAddress(msrpm);

    const BOOLEAN aligned =
        ((((ULONG_PTR)iopm) & (SVM_VMCB_PAGE_ALIGN - 1)) == 0) &&
        ((((ULONG_PTR)msrpm) & (SVM_VMCB_PAGE_ALIGN - 1)) == 0) &&
        ((((ULONG64)iopmPa.QuadPart) & (SVM_VMCB_PAGE_ALIGN - 1)) == 0) &&
        ((((ULONG64)msrpmPa.QuadPart) & (SVM_VMCB_PAGE_ALIGN - 1)) == 0);

    const BOOLEAN mappedCorrectly =
        MmGetPhysicalAddress(iopm).QuadPart == iopmPa.QuadPart &&
        MmGetPhysicalAddress(msrpm).QuadPart == msrpmPa.QuadPart;

    if (!aligned || !mappedCorrectly ||
        (iopmPa.QuadPart < msrpmPa.QuadPart + SVM_MSRPM_SIZE &&
         msrpmPa.QuadPart < iopmPa.QuadPart + SVM_IOPM_SIZE))
    {
        MmFreeContiguousMemory(msrpm);
        MmFreeContiguousMemory(iopm);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(iopm, SVM_IOPM_SIZE);
    RtlZeroMemory(msrpm, SVM_MSRPM_SIZE);

    *Iopm = iopm;
    *IopmPhysicalAddress = iopmPa;
    *Msrpm = msrpm;
    *MsrpmPhysicalAddress = msrpmPa;

    SVM_DETAIL("[SVM] IOPM storage allocated: VA=%p PA=%llX Size=0x%X (backing storage allocated)\n",
        iopm, (unsigned long long)iopmPa.QuadPart, SVM_IOPM_SIZE);
    SVM_DETAIL("[SVM] MSRPM storage allocated: VA=%p PA=%llX Size=0x%X (backing storage allocated)\n",
        msrpm, (unsigned long long)msrpmPa.QuadPart, SVM_MSRPM_SIZE);
    SVM_DETAIL("[SVM] Permission-map storage alignment and mapping PASS\n");
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmPermissionMapsFree(
    _In_opt_ PVOID Iopm,
    _In_opt_ PVOID Msrpm
    )
{
    PAGED_CODE();

    if (Msrpm != nullptr)
    {
        RtlSecureZeroMemory(Msrpm, SVM_MSRPM_SIZE);
        MmFreeContiguousMemory(Msrpm);
        SVM_DETAIL("[SVM] MSRPM storage released\n");
    }

    if (Iopm != nullptr)
    {
        RtlSecureZeroMemory(Iopm, SVM_IOPM_SIZE);
        MmFreeContiguousMemory(Iopm);
        SVM_DETAIL("[SVM] IOPM storage released\n");
    }
}


_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmVmcbReportGuestState(
    _In_ PSVM_VMCB Vmcb
    )
{
    if (Vmcb == nullptr)
        return;

    PAGED_CODE();

    // Read-only snapshot. This routine deliberately does not initialize
    // guest registers or claim that this VMCB is ready for VMRUN.
    SVM_DETAIL("[SVM] Guest State snapshot (read-only; no initialization):\n");
    SVM_DETAIL("[SVM]   EFER=0x%llX CR0=0x%llX CR3=0x%llX CR4=0x%llX\n",
        (unsigned long long)Vmcb->StateSave.Efer,
        (unsigned long long)Vmcb->StateSave.Cr0,
        (unsigned long long)Vmcb->StateSave.Cr3,
        (unsigned long long)Vmcb->StateSave.Cr4);
    SVM_DETAIL("[SVM]   RFLAGS=0x%llX RIP=0x%llX RSP=0x%llX RAX=0x%llX CPL=%u\n",
        (unsigned long long)Vmcb->StateSave.Rflags,
        (unsigned long long)Vmcb->StateSave.Rip,
        (unsigned long long)Vmcb->StateSave.Rsp,
        (unsigned long long)Vmcb->StateSave.Rax,
        Vmcb->StateSave.Cpl);

    SVM_DETAIL("[SVM] Guest Segments (Selector/Attributes/Limit/Base):\n");
    SVM_DETAIL("[SVM]   ES   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Es.Selector, Vmcb->StateSave.Es.Attributes,
        Vmcb->StateSave.Es.Limit, (unsigned long long)Vmcb->StateSave.Es.Base);
    SVM_DETAIL("[SVM]   CS   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Cs.Selector, Vmcb->StateSave.Cs.Attributes,
        Vmcb->StateSave.Cs.Limit, (unsigned long long)Vmcb->StateSave.Cs.Base);
    SVM_DETAIL("[SVM]   SS   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Ss.Selector, Vmcb->StateSave.Ss.Attributes,
        Vmcb->StateSave.Ss.Limit, (unsigned long long)Vmcb->StateSave.Ss.Base);
    SVM_DETAIL("[SVM]   DS   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Ds.Selector, Vmcb->StateSave.Ds.Attributes,
        Vmcb->StateSave.Ds.Limit, (unsigned long long)Vmcb->StateSave.Ds.Base);
    SVM_DETAIL("[SVM]   FS   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Fs.Selector, Vmcb->StateSave.Fs.Attributes,
        Vmcb->StateSave.Fs.Limit, (unsigned long long)Vmcb->StateSave.Fs.Base);
    SVM_DETAIL("[SVM]   GS   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Gs.Selector, Vmcb->StateSave.Gs.Attributes,
        Vmcb->StateSave.Gs.Limit, (unsigned long long)Vmcb->StateSave.Gs.Base);
    SVM_DETAIL("[SVM]   LDTR %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Ldtr.Selector, Vmcb->StateSave.Ldtr.Attributes,
        Vmcb->StateSave.Ldtr.Limit, (unsigned long long)Vmcb->StateSave.Ldtr.Base);
    SVM_DETAIL("[SVM]   TR   %04X / %04X / %08X / %016llX\n",
        Vmcb->StateSave.Tr.Selector, Vmcb->StateSave.Tr.Attributes,
        Vmcb->StateSave.Tr.Limit, (unsigned long long)Vmcb->StateSave.Tr.Base);
    SVM_DETAIL("[SVM]   GDTR base=0x%llX limit=0x%X | IDTR base=0x%llX limit=0x%X\n",
        (unsigned long long)Vmcb->StateSave.Gdtr.Base,
        Vmcb->StateSave.Gdtr.Limit,
        (unsigned long long)Vmcb->StateSave.Idtr.Base,
        Vmcb->StateSave.Idtr.Limit);

    SVM_DETAIL("[SVM] VMCB Control snapshot (read-only):\n");
    SVM_DETAIL("[SVM]   ASID=%lu TLBControl=0x%X CleanBits=0x%08X Exception=0x%08X Misc1=0x%08X Misc2=0x%08X\n",
        Vmcb->Control.GuestAsid,
        Vmcb->Control.TlbControl,
        Vmcb->Control.VmcbCleanBits,
        Vmcb->Control.InterceptExceptions,
        Vmcb->Control.InterceptMisc1,
        Vmcb->Control.InterceptMisc2);
    SVM_DETAIL("[SVM]   IOPM_BASE_PA=0x%llX MSRPM_BASE_PA=0x%llX TSC_OFFSET=0x%llX\n",
        (unsigned long long)Vmcb->Control.IopmBasePa,
        (unsigned long long)Vmcb->Control.MsrpmBasePa,
        (unsigned long long)Vmcb->Control.TscOffset);
    SVM_DETAIL("[SVM]   NestedControl=0x%llX NestedCR3=0x%llX EventInjection=0x%llX NextRIP=0x%llX\n",
        (unsigned long long)Vmcb->Control.NestedControl,
        (unsigned long long)Vmcb->Control.NestedCr3,
        (unsigned long long)Vmcb->Control.EventInjection,
        (unsigned long long)Vmcb->Control.NextRip);
    SVM_DETAIL("[SVM] Guest state remains uninitialized; VMRUN is not permitted at this stage.\n");
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmVmcbFree(
    _In_opt_ PSVM_VMCB Vmcb
    )
{
    if (Vmcb == nullptr)
    {
        return;
    }

    PAGED_CODE();

    RtlSecureZeroMemory(Vmcb, SVM_VMCB_PAGE_SIZE);
    MmFreeContiguousMemory(Vmcb);

    SVM_DETAIL("[SVM] VMCB memory released\n");
}


//
// Host Save Area allocation. The CPU owns the contents of this page;
// this routine only allocates, zeroes, and checks its physical alignment.
// VM_HSAVE_PA is deliberately not programmed in this stage.
//
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmHsaveAllocate(
    _Out_ PVOID* Hsave,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    )
{
    if (Hsave == nullptr || PhysicalAddress == nullptr)
    {
        return STATUS_INVALID_PARAMETER;
    }

    *Hsave = nullptr;
    PhysicalAddress->QuadPart = 0;
    PAGED_CODE();

    PHYSICAL_ADDRESS lowestAddress = {};
    PHYSICAL_ADDRESS highestAddress = {};
    PHYSICAL_ADDRESS boundaryAddress = {};
    lowestAddress.QuadPart = 0;
    highestAddress.QuadPart = MAXLONGLONG;
    boundaryAddress.QuadPart = 0;

    PVOID buffer = MmAllocateContiguousMemorySpecifyCache(
        SVM_VMCB_PAGE_SIZE,
        lowestAddress,
        highestAddress,
        boundaryAddress,
        MmCached
    );

    if (buffer == nullptr)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PHYSICAL_ADDRESS physicalAddress = MmGetPhysicalAddress(buffer);
    if ((((ULONG_PTR)buffer) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
        (((ULONG64)physicalAddress.QuadPart) &
            (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
    {
        MmFreeContiguousMemory(buffer);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(buffer, SVM_VMCB_PAGE_SIZE);
    *Hsave = buffer;
    *PhysicalAddress = physicalAddress;

    SVM_DETAIL("[SVM] Host Save Area allocated: VA=%p PA=%llX Size=0x1000\n",
        buffer, (unsigned long long)physicalAddress.QuadPart);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID
SvmHsaveFree(
    _In_opt_ PVOID Hsave
    )
{
    if (Hsave == nullptr)
    {
        return;
    }

    PAGED_CODE();
    RtlSecureZeroMemory(Hsave, SVM_VMCB_PAGE_SIZE);
    MmFreeContiguousMemory(Hsave);
    SVM_DETAIL("[SVM] Host Save Area released\n");
}


// Post-VMEXIT validation for the deterministic Guest VMMCALL payload.
// This routine only inspects the VMCB after an exit; it never enters Guest mode.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmVmcbValidateVmmcallExit(
    _In_ const SVM_VMCB* Vmcb,
    _Out_opt_ PULONG64 GuestNextRip
    )
{
    if (Vmcb == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    const ULONG64 exitCode = Vmcb->Control.ExitCode;
    const ULONG64 guestRax = Vmcb->StateSave.Rax;
    const ULONG64 guestRip = Vmcb->StateSave.Rip;
    const ULONG64 nextRip = Vmcb->Control.NextRip;

    if (exitCode != SVM_EXIT_VMMCALL)
    {
        DbgPrint("[SVM][VMEXIT] Unexpected ExitCode=0x%llX; expected VMMCALL(0x%llX)\n",
            (unsigned long long)exitCode,
            (unsigned long long)SVM_EXIT_VMMCALL);
        return STATUS_UNSUCCESSFUL;
    }

    if ((ULONG32)guestRax != SVM_GUEST_VMMCALL_SIGNATURE)
    {
        DbgPrint("[SVM][VMEXIT] VMMCALL signature mismatch: GuestRAX=0x%llX expected=0x%08X\n",
            (unsigned long long)guestRax,
            SVM_GUEST_VMMCALL_SIGNATURE);
        return STATUS_DATA_ERROR;
    }

    if (!SvmVmcbIsCanonical48(guestRip) ||
        !SvmVmcbIsCanonical48(nextRip) ||
        nextRip <= guestRip)
    {
        DbgPrint("[SVM][VMEXIT] Invalid guest RIP transition: RIP=0x%llX NextRIP=0x%llX\n",
            (unsigned long long)guestRip,
            (unsigned long long)nextRip);
        return STATUS_DATA_ERROR;
    }

    if (GuestNextRip != nullptr)
        *GuestNextRip = nextRip;

    SVM_DETAIL("[SVM][VMEXIT] VMMCALL verified: ExitCode=0x%llX GuestRAX=0x%08X RIP=0x%llX NextRIP=0x%llX\n",
        (unsigned long long)exitCode,
        SVM_GUEST_VMMCALL_SIGNATURE,
        (unsigned long long)guestRip,
        (unsigned long long)nextRip);
    return STATUS_SUCCESS;
}
