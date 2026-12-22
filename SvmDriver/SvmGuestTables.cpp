#include "SvmGuestTables.h"

static ULONG64
SvmGuestMakeSegmentDescriptor(
    _In_ ULONG32 Base,
    _In_ ULONG32 Limit,
    _In_ UCHAR Access,
    _In_ UCHAR Flags
    )
{
    return ((ULONG64)(Limit & 0xFFFF)) |
        ((ULONG64)(Base & 0xFFFF) << 16) |
        ((ULONG64)((Base >> 16) & 0xFF) << 32) |
        ((ULONG64)Access << 40) |
        ((ULONG64)((Limit >> 16) & 0x0F) << 48) |
        ((ULONG64)(Flags & 0x0F) << 52) |
        ((ULONG64)((Base >> 24) & 0xFF) << 56);
}

static VOID
SvmGuestWriteTssDescriptor(
    _Out_writes_(2) ULONG64* Gdt,
    _In_ ULONG64 Base,
    _In_ ULONG32 Limit
    )
{
    const ULONG64 low =
        ((ULONG64)(Limit & 0xFFFF)) |
        ((Base & 0xFFFFFFULL) << 16) |
        (0x89ULL << 40) | // Present, DPL0, system, available 64-bit TSS
        ((ULONG64)((Limit >> 16) & 0x0F) << 48) |
        (((Base >> 24) & 0xFFULL) << 56);

    Gdt[3] = low;
    Gdt[4] = (Base >> 32) & 0xFFFFFFFFULL;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestTablesBuildAndVerify(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* GuestMemory,
    _Inout_ PSVM_VMCB Vmcb
    )
{
    if (GuestMemory == nullptr || Vmcb == nullptr ||
        !GuestMemory->Verified ||
        GuestMemory->CodePage == nullptr ||
        GuestMemory->StackPage == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    // The existing Guest GVA mappings already cover these two backing pages:
    // code page is RO+X (GDT is read-only); stack page is RW+NX (TSS is writable).
    PUCHAR codeBytes = static_cast<PUCHAR>(GuestMemory->CodePage);
    PUCHAR stackBytes = static_cast<PUCHAR>(GuestMemory->StackPage);
    ULONG64* gdt = reinterpret_cast<ULONG64*>(codeBytes + 0x100);
    PSVM_GUEST_TSS64 tss =
        reinterpret_cast<PSVM_GUEST_TSS64>(stackBytes + 0x100);

    RtlZeroMemory(gdt, 5 * sizeof(ULONG64));
    RtlZeroMemory(tss, sizeof(*tss));

    // GDT: null, 64-bit ring-0 code, ring-0 data, 64-bit TSS (two slots).
    gdt[1] = SvmGuestMakeSegmentDescriptor(0, 0xFFFFF, 0x9B, 0xA);
    gdt[2] = SvmGuestMakeSegmentDescriptor(0, 0xFFFFF, 0x93, 0xC);
    SvmGuestWriteTssDescriptor(gdt + 3, SVM_GUEST_TSS_GVA,
        sizeof(SVM_GUEST_TSS64) - 1);

    // RSP0 points to the top of the existing one-page guest stack.
    // No IST handler is installed yet; all IST pointers remain zero.
    tss->Rsp0 = SVM_GUEST_STACK_GVA + SVM_GUEST_PAGE_SIZE;
    tss->IoMapBase = sizeof(SVM_GUEST_TSS64); // no I/O bitmap in descriptor limit

    // Populate the VMCB descriptor-table/task-register caches.
    Vmcb->StateSave.Gdtr.Selector = 0;
    Vmcb->StateSave.Gdtr.Attributes = 0;
    Vmcb->StateSave.Gdtr.Limit = (5 * sizeof(ULONG64)) - 1;
    Vmcb->StateSave.Gdtr.Base = SVM_GUEST_GDT_GVA;

    Vmcb->StateSave.Tr.Selector = 0x18;
    Vmcb->StateSave.Tr.Attributes = 0x0089;
    Vmcb->StateSave.Tr.Limit = sizeof(SVM_GUEST_TSS64) - 1;
    Vmcb->StateSave.Tr.Base = SVM_GUEST_TSS_GVA;

    const BOOLEAN valid =
        gdt[0] == 0 &&
        (gdt[1] & (1ULL << 53)) != 0 && // L bit in code descriptor
        ((gdt[1] >> 40) & 0xFF) == 0x9B &&
        ((gdt[2] >> 40) & 0xFF) == 0x93 &&
        ((gdt[3] >> 40) & 0xFF) == 0x89 &&
        gdt[4] == 0 &&
        tss->Rsp0 == SVM_GUEST_STACK_GVA + SVM_GUEST_PAGE_SIZE &&
        tss->IoMapBase == sizeof(SVM_GUEST_TSS64) &&
        Vmcb->StateSave.Gdtr.Base == SVM_GUEST_GDT_GVA &&
        Vmcb->StateSave.Gdtr.Limit == 39 &&
        Vmcb->StateSave.Tr.Selector == 0x18 &&
        Vmcb->StateSave.Tr.Attributes == 0x0089 &&
        Vmcb->StateSave.Tr.Base == SVM_GUEST_TSS_GVA &&
        Vmcb->StateSave.Tr.Limit == 0x67;

    if (!valid)
    {
        RtlZeroMemory(gdt, 5 * sizeof(ULONG64));
        RtlZeroMemory(tss, sizeof(*tss));
        Vmcb->StateSave.Gdtr = {};
        Vmcb->StateSave.Tr = {};
        return STATUS_DATA_ERROR;
    }

    DbgPrint("[SVM][GDT] Guest GDT built: GVA=0x%llX limit=0x%X entries=5 (null/code/data/TSS) PASS\n",
        (unsigned long long)SVM_GUEST_GDT_GVA,
        Vmcb->StateSave.Gdtr.Limit);
    DbgPrint("[SVM][TSS] Guest TSS64 built: GVA=0x%llX limit=0x%X selector=0x%X RSP0=0x%llX I/O-map-base=0x%X PASS\n",
        (unsigned long long)SVM_GUEST_TSS_GVA,
        Vmcb->StateSave.Tr.Limit,
        Vmcb->StateSave.Tr.Selector,
        (unsigned long long)tss->Rsp0,
        tss->IoMapBase);
    DbgPrint("[SVM][GDT/TSS] Backing pages already covered by Guest GVA and NPT mappings; IDTR remains unset; VMRUN prohibited\n");
    return STATUS_SUCCESS;
}
