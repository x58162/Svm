#include "SvmGuestTables.h"
#include "SvmLog.h"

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

static ULONG64
SvmGuestReadTssDescriptorBase(
    _In_ const ULONG64* Gdt
    )
{
    const ULONG64 low = Gdt[3];
    const ULONG64 high = Gdt[4];
    return ((low >> 16) & 0xFFFFFFULL) |
        (((low >> 56) & 0xFFULL) << 24) |
        ((high & 0xFFFFFFFFULL) << 32);
}

static ULONG32
SvmGuestReadTssDescriptorLimit(
    _In_ const ULONG64* Gdt
    )
{
    const ULONG64 low = Gdt[3];
    return (ULONG32)((low & 0xFFFFULL) |
        (((low >> 48) & 0x0FULL) << 16));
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
        (0x8BULL << 40) | // Present, DPL0, system, busy 64-bit TSS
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
    SvmGuestWriteTssDescriptor(gdt, SVM_GUEST_TSS_GVA,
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
    Vmcb->StateSave.Tr.Attributes = 0x008B;
    Vmcb->StateSave.Tr.Limit = sizeof(SVM_GUEST_TSS64) - 1;
    Vmcb->StateSave.Tr.Base = SVM_GUEST_TSS_GVA;

    ULONG validMask = 0;
    if (gdt[0] == 0) validMask |= (1u << 0);
    if (gdt[1] == SvmGuestMakeSegmentDescriptor(0, 0xFFFFF, 0x9B, 0xA))
        validMask |= (1u << 1);
    if (gdt[2] == SvmGuestMakeSegmentDescriptor(0, 0xFFFFF, 0x93, 0xC))
        validMask |= (1u << 2);
    if (((gdt[3] >> 40) & 0xFF) == 0x8B) validMask |= (1u << 3);
    if (SvmGuestReadTssDescriptorBase(gdt) == SVM_GUEST_TSS_GVA)
        validMask |= (1u << 4);
    if (SvmGuestReadTssDescriptorLimit(gdt) == sizeof(SVM_GUEST_TSS64) - 1)
        validMask |= (1u << 5);
    if (gdt[4] == 0) validMask |= (1u << 6);
    if (tss->Reserved0 == 0 && tss->Reserved1 == 0 &&
        tss->Reserved2 == 0 && tss->Reserved3 == 0)
        validMask |= (1u << 7);
    if (tss->Rsp0 == SVM_GUEST_STACK_GVA + SVM_GUEST_PAGE_SIZE &&
        tss->Rsp1 == 0 && tss->Rsp2 == 0)
        validMask |= (1u << 8);
    if (tss->Ist1 == 0 && tss->Ist2 == 0 && tss->Ist3 == 0 &&
        tss->Ist4 == 0 && tss->Ist5 == 0 && tss->Ist6 == 0 &&
        tss->Ist7 == 0)
        validMask |= (1u << 9);
    if (tss->IoMapBase == sizeof(SVM_GUEST_TSS64)) validMask |= (1u << 10);
    if (Vmcb->StateSave.Gdtr.Base == SVM_GUEST_GDT_GVA) validMask |= (1u << 11);
    if (Vmcb->StateSave.Gdtr.Limit == (5 * sizeof(ULONG64)) - 1)
        validMask |= (1u << 12);
    if (Vmcb->StateSave.Tr.Selector == 0x18) validMask |= (1u << 13);
    if (Vmcb->StateSave.Tr.Attributes == 0x008B) validMask |= (1u << 14);
    if (Vmcb->StateSave.Tr.Base == SVM_GUEST_TSS_GVA) validMask |= (1u << 15);
    if (Vmcb->StateSave.Tr.Limit == sizeof(SVM_GUEST_TSS64) - 1)
        validMask |= (1u << 16);

    const ULONG expectedMask = 0x1FFFF;
    const BOOLEAN valid = (validMask == expectedMask);
    if (!valid)
    {
        SVM_DETAIL("[SVM][GDT/TSS] Validation mask=0x%04X expected=0x%04X GDT0=0x%llX GDT1=0x%llX GDT2=0x%llX GDT3=0x%llX GDT4=0x%llX\\n",
            validMask, expectedMask,
            (unsigned long long)gdt[0], (unsigned long long)gdt[1],
            (unsigned long long)gdt[2], (unsigned long long)gdt[3],
            (unsigned long long)gdt[4]);
        SVM_DETAIL("[SVM][GDT/TSS] GDTR base=0x%llX limit=0x%X TR sel=0x%X attr=0x%X base=0x%llX limit=0x%X RSP0=0x%llX IOMAP=0x%X expected GDT=0x%llX TSS=0x%llX\\n",
            (unsigned long long)Vmcb->StateSave.Gdtr.Base,
            Vmcb->StateSave.Gdtr.Limit,
            Vmcb->StateSave.Tr.Selector,
            Vmcb->StateSave.Tr.Attributes,
            (unsigned long long)Vmcb->StateSave.Tr.Base,
            Vmcb->StateSave.Tr.Limit,
            (unsigned long long)tss->Rsp0,
            tss->IoMapBase,
            (unsigned long long)SVM_GUEST_GDT_GVA,
            (unsigned long long)SVM_GUEST_TSS_GVA);
    }

    if (!valid)
    {
        RtlZeroMemory(gdt, 5 * sizeof(ULONG64));
        RtlZeroMemory(tss, sizeof(*tss));
        Vmcb->StateSave.Gdtr = {};
        Vmcb->StateSave.Tr = {};
        return STATUS_DATA_ERROR;
    }

    SVM_DETAIL("[SVM][GDT] Guest GDT built: GVA=0x%llX limit=0x%X entries=5 (null/code/data/TSS) PASS\n",
        (unsigned long long)SVM_GUEST_GDT_GVA,
        Vmcb->StateSave.Gdtr.Limit);
    SVM_DETAIL("[SVM][TSS] Guest TSS64 built: GVA=0x%llX limit=0x%X selector=0x%X RSP0=0x%llX I/O-map-base=0x%X PASS\n",
        (unsigned long long)SVM_GUEST_TSS_GVA,
        Vmcb->StateSave.Tr.Limit,
        Vmcb->StateSave.Tr.Selector,
        (unsigned long long)tss->Rsp0,
        tss->IoMapBase);
    SVM_DETAIL("[SVM][GDT/TSS] Backing pages covered by Guest GVA and NPT mappings; IDTR is populated by the next preparation stage\n");
    return STATUS_SUCCESS;
}
