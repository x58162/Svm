#include "SvmGuestMemory.h"
#include "SvmLog.h"

static NTSTATUS
SvmGuestAllocatePage(
    _Out_ PVOID* VirtualAddress,
    _Out_ PHYSICAL_ADDRESS* HostPhysicalAddress
    )
{
    if (VirtualAddress == nullptr || HostPhysicalAddress == nullptr)
        return STATUS_INVALID_PARAMETER;

    *VirtualAddress = nullptr;
    HostPhysicalAddress->QuadPart = 0;

    PHYSICAL_ADDRESS lowest = {};
    PHYSICAL_ADDRESS highest = {};
    PHYSICAL_ADDRESS boundary = {};
    highest.QuadPart = MAXLONGLONG;

    PVOID page = MmAllocateContiguousMemorySpecifyCache(
        SVM_GUEST_PAGE_SIZE, lowest, highest, boundary, MmCached);
    if (page == nullptr)
        return STATUS_INSUFFICIENT_RESOURCES;

    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(page);
    if ((((ULONG_PTR)page) & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart) & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart & ~SVM_GUEST_ADDRESS_MASK) != 0))
    {
        MmFreeContiguousMemory(page);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(page, SVM_GUEST_PAGE_SIZE);
    *VirtualAddress = page;
    *HostPhysicalAddress = pa;
    return STATUS_SUCCESS;
}

VOID
SvmGuestMemoryFree(_Inout_ PSVM_GUEST_MEMORY_CONTEXT Context)
{
    if (Context == nullptr)
        return;

    PAGED_CODE();

    if (Context->TestShadowPage != nullptr)
        MmFreeContiguousMemory(Context->TestShadowPage);
    if (Context->TestOriginalPage != nullptr)
        MmFreeContiguousMemory(Context->TestOriginalPage);
    if (Context->IdtPage != nullptr)
        MmFreeContiguousMemory(Context->IdtPage);
    if (Context->StackPage != nullptr)
        MmFreeContiguousMemory(Context->StackPage);
    if (Context->CodePage != nullptr)
        MmFreeContiguousMemory(Context->CodePage);
    if (Context->Pt != nullptr)
        MmFreeContiguousMemory(Context->Pt);
    if (Context->Pd != nullptr)
        MmFreeContiguousMemory(Context->Pd);
    if (Context->Pdpt != nullptr)
        MmFreeContiguousMemory(Context->Pdpt);
    if (Context->Pml4 != nullptr)
        MmFreeContiguousMemory(Context->Pml4);

    RtlZeroMemory(Context, sizeof(*Context));
}

static BOOLEAN
SvmGuestResolveGva(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* Context,
    _In_ ULONG64 Gva,
    _Out_ PULONG64 Gpa,
    _Out_ PULONG64 LeafEntry
    )
{
    const ULONG pml4Index = (ULONG)((Gva >> 39) & 0x1FF);
    const ULONG pdptIndex = (ULONG)((Gva >> 30) & 0x1FF);
    const ULONG pdIndex = (ULONG)((Gva >> 21) & 0x1FF);
    const ULONG ptIndex = (ULONG)((Gva >> 12) & 0x1FF);
    const ULONG64 offset = Gva & 0xFFFULL;

    const ULONG64 pml4e = Context->Pml4->Entry[pml4Index];
    const ULONG64 pdpte = Context->Pdpt->Entry[pdptIndex];
    const ULONG64 pde = Context->Pd->Entry[pdIndex];
    const ULONG64 pte = Context->Pt->Entry[ptIndex];

    if ((pml4e & SVM_GUEST_PTE_PRESENT) == 0 ||
        (pdpte & SVM_GUEST_PTE_PRESENT) == 0 ||
        (pde & SVM_GUEST_PTE_PRESENT) == 0 ||
        (pte & SVM_GUEST_PTE_PRESENT) == 0)
        return FALSE;

    *Gpa = (pte & SVM_GUEST_ADDRESS_MASK) | offset;
    *LeafEntry = pte;
    return TRUE;
}

NTSTATUS
SvmGuestMemoryBuildAndVerify(
    _Out_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _In_ ULONG64 GuestGpaBase,
    _In_ BOOLEAN IdentityMap
    )
{
    if (Context == nullptr ||
        (GuestGpaBase & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        (GuestGpaBase & ~SVM_GUEST_ADDRESS_MASK) != 0)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();
    RtlZeroMemory(Context, sizeof(*Context));

    if (GuestGpaBase > (SVM_GUEST_ADDRESS_MASK - (7 * SVM_GUEST_PAGE_SIZE)))
        return STATUS_INTEGER_OVERFLOW;

    ULONG64 pml4Gpa = GuestGpaBase;
    ULONG64 pdptGpa = GuestGpaBase + SVM_GUEST_PAGE_SIZE;
    ULONG64 pdGpa = GuestGpaBase + (2 * SVM_GUEST_PAGE_SIZE);
    ULONG64 ptGpa = GuestGpaBase + (3 * SVM_GUEST_PAGE_SIZE);
    ULONG64 codeResolvedGpa = 0;
    ULONG64 stackResolvedGpa = 0;
    ULONG64 idtResolvedGpa = 0;
    ULONG64 testDataResolvedGpa = 0;
    ULONG64 codeLeaf = 0;
    ULONG64 stackLeaf = 0;
    ULONG64 idtLeaf = 0;
    ULONG64 testDataLeaf = 0;

    NTSTATUS status = SvmGuestAllocatePage(
        (PVOID*)&Context->Pml4, &Context->Pml4HostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        (PVOID*)&Context->Pdpt, &Context->PdptHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        (PVOID*)&Context->Pd, &Context->PdHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        (PVOID*)&Context->Pt, &Context->PtHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        &Context->CodePage, &Context->CodeHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        &Context->StackPage, &Context->StackHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        &Context->IdtPage, &Context->IdtHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        &Context->TestOriginalPage, &Context->TestOriginalHostPa);
    if (!NT_SUCCESS(status)) goto Failure;
    status = SvmGuestAllocatePage(
        &Context->TestShadowPage, &Context->TestShadowHostPa);
    if (!NT_SUCCESS(status)) goto Failure;

    if (IdentityMap)
    {
        // NPT-disabled mode: Guest physical addresses are real host physical
        // addresses, so all page-table links must use the actual backing PAs.
        pml4Gpa = (ULONG64)Context->Pml4HostPa.QuadPart;
        pdptGpa = (ULONG64)Context->PdptHostPa.QuadPart;
        pdGpa = (ULONG64)Context->PdHostPa.QuadPart;
        ptGpa = (ULONG64)Context->PtHostPa.QuadPart;
    }

    // Synthetic GPA layout: PML4, PDPT, PD, PT, code, stack, IDT.
    // These are guest-physical addresses, not the host PAs returned by MmGetPhysicalAddress.
    Context->GuestCodeGpa = IdentityMap ? (ULONG64)Context->CodeHostPa.QuadPart : GuestGpaBase + (4 * SVM_GUEST_PAGE_SIZE);
    Context->GuestStackGpa = IdentityMap ? (ULONG64)Context->StackHostPa.QuadPart : GuestGpaBase + (5 * SVM_GUEST_PAGE_SIZE);
    Context->GuestIdtGpa = IdentityMap ? (ULONG64)Context->IdtHostPa.QuadPart : GuestGpaBase + (6 * SVM_GUEST_PAGE_SIZE);
    Context->TestDataGpa = IdentityMap ? (ULONG64)Context->TestShadowHostPa.QuadPart : GuestGpaBase + (7 * SVM_GUEST_PAGE_SIZE);
    Context->TestDataGva = SVM_GUEST_CODE_GVA + (3 * SVM_GUEST_PAGE_SIZE);

    UNREFERENCED_PARAMETER(pml4Gpa);
    Context->Pml4->Entry[0] = pdptGpa | SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER;
    Context->Pdpt->Entry[0] = pdGpa | SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER;
    Context->Pd->Entry[2] = ptGpa | SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER;

    // Guest code is read-only/executable; guest stack is read-write/NX.
    Context->Pt->Entry[0] =
        Context->GuestCodeGpa | SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_USER;
    Context->Pt->Entry[1] =
        Context->GuestStackGpa | SVM_GUEST_PTE_PRESENT |
        SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX;
    Context->Pt->Entry[2] =
        Context->GuestIdtGpa | SVM_GUEST_PTE_PRESENT |
        SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX;
    Context->Pt->Entry[3] =
        Context->TestDataGpa | SVM_GUEST_PTE_PRESENT |
        SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX;

    // SVM_ONLY keeps the proven MOV EAX; VMMCALL payload. NPT mode executes
    // a real data access through Guest GVA -> Guest GPA -> NPT HPA:
    // read 999, compare it, write 777, then return the SVM1 signature only
    // if the read matched. A failed comparison returns EAX=0.
    UCHAR guestTestPayload[SVM_GUEST_TEST_PAYLOAD_SIZE] = {};
    if (IdentityMap)
    {
        static const UCHAR svmOnlyPayload[] = {
            0xB8, 0x53, 0x56, 0x4D, 0x31,
            0x0F, 0x01, 0xD9,
            0xF4, 0xEB, 0xFE
        };
        RtlCopyMemory(guestTestPayload, svmOnlyPayload, sizeof(svmOnlyPayload));
    }
    else
    {
        static const UCHAR nptPayload[] = {
            0x48, 0xB8,
            0, 0, 0, 0, 0, 0, 0, 0,
            0x8B, 0x08,
            0x81, 0xF9, 0xE7, 0x03, 0, 0,
            0x75, 0x0F,
            0xC7, 0x00, 0x09, 0x03, 0, 0,
            0xB8, 0x53, 0x56, 0x4D, 0x31,
            0x0F, 0x01, 0xD9,
            0xF4,
            0xB8, 0, 0, 0, 0,
            0x0F, 0x01, 0xD9,
            0xF4
        };
        RtlCopyMemory(guestTestPayload, nptPayload, sizeof(nptPayload));
        RtlCopyMemory(&guestTestPayload[2], &Context->TestDataGva,
            sizeof(Context->TestDataGva));
    }
    RtlCopyMemory(Context->CodePage, guestTestPayload, sizeof(guestTestPayload));
    Context->GuestPayloadVerified =
        RtlCompareMemory(Context->CodePage, guestTestPayload,
            sizeof(guestTestPayload)) == sizeof(guestTestPayload);
    RtlZeroMemory(Context->StackPage, SVM_GUEST_PAGE_SIZE);
    RtlZeroMemory(Context->IdtPage, SVM_GUEST_PAGE_SIZE);

    // Immutable original and separate guest-visible shadow page.
    const ULONG originalValue = 100;
    const ULONG shadowValue = 999;
    // Keep the software validation fields synchronized with the default
    // NPT guest payload. Without these defaults, the standalone VMRUN
    // smoke-test fails ValidatePreparedGuestState before any Process
    // Snapshot request has had a chance to populate the request-specific
    // values (999/777).
    Context->TestExpectedValue = shadowValue;
    Context->TestReplacementValue = 777;
    RtlCopyMemory(Context->TestOriginalPage, &originalValue, sizeof(originalValue));
    RtlCopyMemory(Context->TestShadowPage, Context->TestOriginalPage, SVM_GUEST_PAGE_SIZE);
    RtlCopyMemory(Context->TestShadowPage, &shadowValue, sizeof(shadowValue));

    Context->GuestCr3 = pml4Gpa;
    Context->GuestCodeGva = SVM_GUEST_CODE_GVA;
    Context->GuestStackGva = SVM_GUEST_STACK_GVA + SVM_GUEST_PAGE_SIZE - sizeof(ULONG64);
    Context->GuestIdtGva = SVM_GUEST_IDT_GVA;

    if (*(volatile ULONG*)Context->TestOriginalPage != 100 ||
        *(volatile ULONG*)Context->TestShadowPage != 999 ||
        !Context->GuestPayloadVerified ||
        !SvmGuestResolveGva(Context, Context->GuestCodeGva,
            &codeResolvedGpa, &codeLeaf) ||
        !SvmGuestResolveGva(Context, Context->GuestStackGva,
            &stackResolvedGpa, &stackLeaf) ||
        !SvmGuestResolveGva(Context, Context->GuestIdtGva,
            &idtResolvedGpa, &idtLeaf) ||
        !SvmGuestResolveGva(Context, Context->TestDataGva,
            &testDataResolvedGpa, &testDataLeaf) ||
        (codeResolvedGpa & SVM_GUEST_ADDRESS_MASK) != Context->GuestCodeGpa ||
        (stackResolvedGpa & SVM_GUEST_ADDRESS_MASK) != Context->GuestStackGpa ||
        (idtResolvedGpa & SVM_GUEST_ADDRESS_MASK) != Context->GuestIdtGpa ||
        (testDataResolvedGpa & SVM_GUEST_ADDRESS_MASK) != Context->TestDataGpa ||
        (codeLeaf & (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX)) != 0 ||
        (stackLeaf & (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX)) !=
            (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX) ||
        (idtLeaf & (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX)) != SVM_GUEST_PTE_NX ||
        (testDataLeaf & (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX)) !=
            (SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_NX))
    {
        status = STATUS_DATA_ERROR;
        goto Failure;
    }

    if (IdentityMap)
    {
        const ULONG64 addressMask = SVM_GUEST_ADDRESS_MASK;
        const BOOLEAN identityEntriesValid =
            Context->GuestCr3 == (ULONG64)Context->Pml4HostPa.QuadPart &&
            (Context->Pml4->Entry[0] & addressMask) == (ULONG64)Context->PdptHostPa.QuadPart &&
            (Context->Pdpt->Entry[0] & addressMask) == (ULONG64)Context->PdHostPa.QuadPart &&
            (Context->Pd->Entry[2] & addressMask) == (ULONG64)Context->PtHostPa.QuadPart &&
            (Context->Pt->Entry[0] & addressMask) == (ULONG64)Context->CodeHostPa.QuadPart &&
            (Context->Pt->Entry[1] & addressMask) == (ULONG64)Context->StackHostPa.QuadPart &&
            (Context->Pt->Entry[2] & addressMask) == (ULONG64)Context->IdtHostPa.QuadPart &&
            (Context->Pt->Entry[3] & addressMask) == (ULONG64)Context->TestShadowHostPa.QuadPart;
        if (!identityEntriesValid)
        {
            status = STATUS_DATA_ERROR;
            goto Failure;
        }
        SVM_DETAIL("[SVM][GUESTMEM] SVM_ONLY identity walk verified: CR3/PML4->PDPT->PD->PT and Code/Stack/IDT/Shadow PTEs all GPA=HPA\\n");
    }

    Context->Verified = TRUE;
    SVM_DETAIL("[SVM][GUESTMEM] Four-level Guest page-table model PASS (mode=%s)\\n", IdentityMap ? "SVM_ONLY identity GPA=HPA" : "NPT synthetic GPA");
    SVM_DETAIL("[SVM][GUESTMEM] Guest payload staged and byte-verified: mode=%s size=%u; NPT mode reads 999 and writes 777 through Guest GVA\n",
        IdentityMap ? "SVM_ONLY" : "SVM_NPT", (ULONG)SVM_GUEST_TEST_PAYLOAD_SIZE);
    SVM_DETAIL("[SVM][GUESTMEM] GuestCR3(GPA)=0x%llX Code GVA=0x%llX -> GPA=0x%llX\n",
        (unsigned long long)Context->GuestCr3,
        (unsigned long long)Context->GuestCodeGva,
        (unsigned long long)codeResolvedGpa);
    SVM_DETAIL("[SVM][GUESTMEM] Stack GVA=0x%llX -> GPA=0x%llX (RW+NX)\n",
        (unsigned long long)Context->GuestStackGva,
        (unsigned long long)stackResolvedGpa);
    SVM_DETAIL("[SVM][GUESTMEM] Host backing PAs: PML4=0x%llX PDPT=0x%llX PD=0x%llX PT=0x%llX Code=0x%llX Stack=0x%llX IDT=0x%llX\n",
        (unsigned long long)Context->Pml4HostPa.QuadPart,
        (unsigned long long)Context->PdptHostPa.QuadPart,
        (unsigned long long)Context->PdHostPa.QuadPart,
        (unsigned long long)Context->PtHostPa.QuadPart,
        (unsigned long long)Context->CodeHostPa.QuadPart,
        (unsigned long long)Context->StackHostPa.QuadPart,
        (unsigned long long)Context->IdtHostPa.QuadPart);
    SVM_DETAIL("[SVM][GUESTMEM] IDT GVA=0x%llX -> GPA=0x%llX (RO+NX) PASS\n",
        (unsigned long long)Context->GuestIdtGva,
        (unsigned long long)idtResolvedGpa);
    SVM_DETAIL("[SVM][SHADOW] Original PA=0x%llX value=%lu; shadow PA=0x%llX value=%lu; guest GVA=0x%llX GPA=0x%llX (RW+NX)\n",
        (unsigned long long)Context->TestOriginalHostPa.QuadPart,
        *(volatile ULONG*)Context->TestOriginalPage,
        (unsigned long long)Context->TestShadowHostPa.QuadPart,
        *(volatile ULONG*)Context->TestShadowPage,
        (unsigned long long)Context->TestDataGva,
        (unsigned long long)Context->TestDataGpa);
    SVM_DETAIL("[SVM][GUESTMEM] GPA values are synthetic; eight Guest GPA pages are mapped through NPT. The original test page is host-only and remains separate from the guest-visible shadow page.\n");
    return STATUS_SUCCESS;

Failure:
    SvmGuestMemoryFree(Context);
    return status;
}
