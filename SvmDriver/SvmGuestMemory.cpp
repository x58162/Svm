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

    if (Context->AdditionalTablePages.Flink != nullptr &&
        Context->AdditionalTablePages.Blink != nullptr)
    {
        while (!IsListEmpty(&Context->AdditionalTablePages))
        {
            PLIST_ENTRY link = RemoveHeadList(&Context->AdditionalTablePages);
            PSVM_GUEST_TABLE_ALLOCATION node =
                CONTAINING_RECORD(link, SVM_GUEST_TABLE_ALLOCATION, Link);
            if (node->VirtualAddress != nullptr)
                MmFreeContiguousMemory(node->VirtualAddress);
            ExFreePoolWithTag(node, 'tGvS');
        }
    }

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

static PSVM_GUEST_PAGE_TABLE
SvmGuestFindTableByGpa(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* Context,
    _In_ ULONG64 GuestPhysicalAddress
    )
{
    const ULONG64 pageGpa = GuestPhysicalAddress & SVM_GUEST_ADDRESS_MASK;
    if (pageGpa == Context->Pml4Gpa) return Context->Pml4;
    if (pageGpa == Context->PdptGpa) return Context->Pdpt;
    if (pageGpa == Context->PdGpa) return Context->Pd;
    if (pageGpa == Context->PtGpa) return Context->Pt;

    if (Context->AdditionalTablePages.Flink == nullptr ||
        Context->AdditionalTablePages.Blink == nullptr)
        return nullptr;

    for (PLIST_ENTRY link = Context->AdditionalTablePages.Flink;
         link != &Context->AdditionalTablePages; link = link->Flink)
    {
        PSVM_GUEST_TABLE_ALLOCATION node =
            CONTAINING_RECORD(link, SVM_GUEST_TABLE_ALLOCATION, Link);
        if (node->GuestPhysicalAddress == pageGpa)
            return node->VirtualAddress;
    }
    return nullptr;
}

static NTSTATUS
SvmGuestAllocateDynamicTable(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _Out_ PSVM_GUEST_PAGE_TABLE* Table,
    _Out_ PULONG64 GuestPhysicalAddress
    )
{
    if (Context == nullptr || Npt == nullptr || Table == nullptr ||
        GuestPhysicalAddress == nullptr || Context->IdentityMap ||
        !Npt->Verified)
        return STATUS_INVALID_DEVICE_STATE;

    const ULONG64 limit = Context->GuestGpaBase + SVM_GUEST_GPA_STRIDE;
    if (Context->NextDynamicGpa > limit - SVM_GUEST_PAGE_SIZE)
        return STATUS_INSUFFICIENT_RESOURCES;

    auto node = static_cast<PSVM_GUEST_TABLE_ALLOCATION>(
        ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(SVM_GUEST_TABLE_ALLOCATION), 'tGvS'));
    if (node == nullptr)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(node, sizeof(*node));

    PVOID page = nullptr;
    PHYSICAL_ADDRESS hostPa = {};
    NTSTATUS status = SvmGuestAllocatePage(&page, &hostPa);
    if (!NT_SUCCESS(status))
    {
        ExFreePoolWithTag(node, 'tGvS');
        return status;
    }

    const ULONG64 guestPa = Context->NextDynamicGpa;
    status = SvmNptMapPage(Npt, guestPa, hostPa,
        SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER);
    if (!NT_SUCCESS(status))
    {
        MmFreeContiguousMemory(page);
        ExFreePoolWithTag(node, 'tGvS');
        return status;
    }

    node->VirtualAddress = static_cast<PSVM_GUEST_PAGE_TABLE>(page);
    node->HostPhysicalAddress = hostPa;
    node->GuestPhysicalAddress = guestPa;
    InsertTailList(&Context->AdditionalTablePages, &node->Link);
    Context->NextDynamicGpa += SVM_GUEST_PAGE_SIZE;

    *Table = node->VirtualAddress;
    *GuestPhysicalAddress = guestPa;
    return STATUS_SUCCESS;
}

static NTSTATUS
SvmGuestGetOrCreateChildTable(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _Inout_ PSVM_GUEST_PAGE_TABLE Parent,
    _In_ ULONG Index,
    _Out_ PSVM_GUEST_PAGE_TABLE* Child
    )
{
    if (Index >= SVM_GUEST_PAGE_ENTRIES || Child == nullptr)
        return STATUS_INVALID_PARAMETER;

    ULONG64 entry = Parent->Entry[Index];
    if ((entry & SVM_GUEST_PTE_PRESENT) != 0)
    {
        if ((entry & (1ULL << 7)) != 0)
            return STATUS_NOT_SUPPORTED; // Do not reinterpret a large-page entry.
        *Child = SvmGuestFindTableByGpa(Context, entry & SVM_GUEST_ADDRESS_MASK);
        return (*Child != nullptr) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
    }

    ULONG64 childGpa = 0;
    NTSTATUS status = SvmGuestAllocateDynamicTable(
        Context, Npt, Child, &childGpa);
    if (!NT_SUCCESS(status))
        return status;

    Parent->Entry[Index] = childGpa |
        SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE | SVM_GUEST_PTE_USER;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static BOOLEAN
SvmGuestResolveGva(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* Context,
    _In_ ULONG64 Gva,
    _Out_ PULONG64 Gpa,
    _Out_ PULONG64 LeafEntry
    )
{
    if (Context == nullptr || Context->Pml4 == nullptr ||
        Gpa == nullptr || LeafEntry == nullptr ||
        Gva > 0x00007FFFFFFFFFFFULL)
        return FALSE;

    const ULONG i4 = (ULONG)((Gva >> 39) & 0x1FF);
    const ULONG i3 = (ULONG)((Gva >> 30) & 0x1FF);
    const ULONG i2 = (ULONG)((Gva >> 21) & 0x1FF);
    const ULONG i1 = (ULONG)((Gva >> 12) & 0x1FF);
    PSVM_GUEST_PAGE_TABLE pdpt = SvmGuestFindTableByGpa(
        Context, Context->Pml4->Entry[i4] & SVM_GUEST_ADDRESS_MASK);
    if ((Context->Pml4->Entry[i4] & SVM_GUEST_PTE_PRESENT) == 0 || pdpt == nullptr)
        return FALSE;

    PSVM_GUEST_PAGE_TABLE pd = SvmGuestFindTableByGpa(
        Context, pdpt->Entry[i3] & SVM_GUEST_ADDRESS_MASK);
    if ((pdpt->Entry[i3] & SVM_GUEST_PTE_PRESENT) == 0 || pd == nullptr)
        return FALSE;

    PSVM_GUEST_PAGE_TABLE pt = SvmGuestFindTableByGpa(
        Context, pd->Entry[i2] & SVM_GUEST_ADDRESS_MASK);
    if ((pd->Entry[i2] & SVM_GUEST_PTE_PRESENT) == 0 || pt == nullptr)
        return FALSE;

    const ULONG64 pte = pt->Entry[i1];
    if ((pte & SVM_GUEST_PTE_PRESENT) == 0)
        return FALSE;

    *Gpa = (pte & SVM_GUEST_ADDRESS_MASK) | (Gva & 0xFFFULL);
    *LeafEntry = pte;
    return TRUE;
}

NTSTATUS
SvmGuestMemoryReserveGpa(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Out_ PULONG64 GuestPhysicalAddress
    )
{
    if (Context == nullptr || GuestPhysicalAddress == nullptr ||
        !Context->Verified || Context->IdentityMap)
        return STATUS_INVALID_DEVICE_STATE;

    const ULONG64 limit = Context->GuestGpaBase + SVM_GUEST_GPA_STRIDE;
    if (limit < Context->GuestGpaBase ||
        Context->NextDynamicGpa > limit - SVM_GUEST_PAGE_SIZE ||
        (Context->NextDynamicGpa & (SVM_GUEST_PAGE_SIZE - 1)) != 0)
        return STATUS_INSUFFICIENT_RESOURCES;

    *GuestPhysicalAddress = Context->NextDynamicGpa;
    Context->NextDynamicGpa += SVM_GUEST_PAGE_SIZE;
    return STATUS_SUCCESS;
}

NTSTATUS
SvmGuestMemoryMapPage(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _In_ ULONG64 GuestVirtualAddress,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS HostPhysicalAddress,
    _In_ ULONG64 EntryFlags
    )
{
    if (Context == nullptr || Npt == nullptr || !Context->Verified ||
        Context->IdentityMap || !Npt->Verified ||
        (GuestVirtualAddress & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        GuestVirtualAddress > 0x00007FFFFFFFFFFFULL ||
        (GuestPhysicalAddress & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        (GuestPhysicalAddress & ~SVM_GUEST_ADDRESS_MASK) != 0 ||
        (HostPhysicalAddress.QuadPart & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)HostPhysicalAddress.QuadPart & ~SVM_GUEST_ADDRESS_MASK) != 0) ||
        (EntryFlags & ~(SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
            SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX)) != 0 ||
        (EntryFlags & SVM_GUEST_PTE_PRESENT) == 0)
        return STATUS_INVALID_PARAMETER;

    PSVM_GUEST_PAGE_TABLE pdpt = nullptr, pd = nullptr, pt = nullptr;
    NTSTATUS status = SvmGuestGetOrCreateChildTable(
        Context, Npt, Context->Pml4,
        (ULONG)((GuestVirtualAddress >> 39) & 0x1FF), &pdpt);
    if (!NT_SUCCESS(status)) return status;

    status = SvmGuestGetOrCreateChildTable(
        Context, Npt, pdpt,
        (ULONG)((GuestVirtualAddress >> 30) & 0x1FF), &pd);
    if (!NT_SUCCESS(status)) return status;

    status = SvmGuestGetOrCreateChildTable(
        Context, Npt, pd,
        (ULONG)((GuestVirtualAddress >> 21) & 0x1FF), &pt);
    if (!NT_SUCCESS(status)) return status;

    const ULONG pteIndex = (ULONG)((GuestVirtualAddress >> 12) & 0x1FF);
    status = SvmNptMapPage(Npt, GuestPhysicalAddress, HostPhysicalAddress,
        SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER);
    if (!NT_SUCCESS(status)) return status;

    pt->Entry[pteIndex] =
        (GuestPhysicalAddress & SVM_GUEST_ADDRESS_MASK) | EntryFlags;
    KeMemoryBarrier();

    ULONG64 resolvedGpa = 0, resolvedLeaf = 0, resolvedHpa = 0;
    if (!SvmGuestResolveGva(Context, GuestVirtualAddress,
            &resolvedGpa, &resolvedLeaf) ||
        (resolvedGpa & SVM_GUEST_ADDRESS_MASK) !=
            (GuestPhysicalAddress & SVM_GUEST_ADDRESS_MASK))
    {
        DbgPrint("[SVM][GUESTMAP][FAIL] GVA walk mismatch GVA=0x%llX resolvedGPA=0x%llX expectedGPA=0x%llX\\n",
            (unsigned long long)GuestVirtualAddress,
            (unsigned long long)resolvedGpa,
            (unsigned long long)GuestPhysicalAddress);
        return STATUS_DATA_ERROR;
    }

    status = SvmNptResolveGpa(Npt, GuestPhysicalAddress, &resolvedHpa, nullptr);
    if (!NT_SUCCESS(status) ||
        (resolvedHpa & SVM_GUEST_ADDRESS_MASK) !=
            ((ULONG64)HostPhysicalAddress.QuadPart & SVM_GUEST_ADDRESS_MASK))
    {
        DbgPrint("[SVM][GUESTMAP][FAIL] NPT walk status=0x%08X GPA=0x%llX resolvedHPA=0x%llX expectedHPA=0x%llX\\n",
            status, (unsigned long long)GuestPhysicalAddress,
            (unsigned long long)resolvedHpa,
            (unsigned long long)HostPhysicalAddress.QuadPart);
        return NT_SUCCESS(status) ? STATUS_DATA_ERROR : status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
SvmGuestMemoryUnmapPage(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT Context,
    _Inout_ PSVM_NPT_CONTEXT Npt,
    _In_ ULONG64 GuestVirtualAddress
    )
{
    if (Context == nullptr || Npt == nullptr || !Context->Verified ||
        Context->IdentityMap || !Npt->Verified ||
        (GuestVirtualAddress & (SVM_GUEST_PAGE_SIZE - 1)) != 0 ||
        GuestVirtualAddress > 0x00007FFFFFFFFFFFULL)
        return STATUS_INVALID_PARAMETER;

    const ULONG i4 = (ULONG)((GuestVirtualAddress >> 39) & 0x1FF);
    const ULONG i3 = (ULONG)((GuestVirtualAddress >> 30) & 0x1FF);
    const ULONG i2 = (ULONG)((GuestVirtualAddress >> 21) & 0x1FF);
    const ULONG i1 = (ULONG)((GuestVirtualAddress >> 12) & 0x1FF);

    const ULONG64 e4 = Context->Pml4->Entry[i4];
    if ((e4 & SVM_GUEST_PTE_PRESENT) == 0)
        return STATUS_NOT_FOUND;
    PSVM_GUEST_PAGE_TABLE pdpt = SvmGuestFindTableByGpa(
        Context, e4 & SVM_GUEST_ADDRESS_MASK);
    if (pdpt == nullptr) return STATUS_NOT_SUPPORTED;

    const ULONG64 e3 = pdpt->Entry[i3];
    if ((e3 & SVM_GUEST_PTE_PRESENT) == 0)
        return STATUS_NOT_FOUND;
    PSVM_GUEST_PAGE_TABLE pd = SvmGuestFindTableByGpa(
        Context, e3 & SVM_GUEST_ADDRESS_MASK);
    if (pd == nullptr) return STATUS_NOT_SUPPORTED;

    const ULONG64 e2 = pd->Entry[i2];
    if ((e2 & SVM_GUEST_PTE_PRESENT) == 0)
        return STATUS_NOT_FOUND;
    PSVM_GUEST_PAGE_TABLE pt = SvmGuestFindTableByGpa(
        Context, e2 & SVM_GUEST_ADDRESS_MASK);
    if (pt == nullptr) return STATUS_NOT_SUPPORTED;

    const ULONG64 pte = pt->Entry[i1];
    if ((pte & SVM_GUEST_PTE_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    NTSTATUS status = SvmNptUnmapPage(
        Npt, pte & SVM_GUEST_ADDRESS_MASK);
    if (!NT_SUCCESS(status))
        return status;

    pt->Entry[i1] = 0;
    KeMemoryBarrier();
    return (pt->Entry[i1] == 0) ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}


NTSTATUS
SvmGuestMemoryVerifyPageMapping(
    _In_ const SVM_GUEST_MEMORY_CONTEXT* Context,
    _In_ const SVM_NPT_CONTEXT* Npt,
    _In_ ULONG64 GuestVirtualAddress,
    _In_ ULONG64 ExpectedGuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS ExpectedHostPhysicalAddress,
    _Out_ PULONG64 ResolvedGuestPhysicalAddress,
    _Out_ PULONG64 ResolvedHostPhysicalAddress
    )
{
    if (Context == nullptr || Npt == nullptr ||
        ResolvedGuestPhysicalAddress == nullptr ||
        ResolvedHostPhysicalAddress == nullptr ||
        !Context->Verified || Context->IdentityMap || !Npt->Verified ||
        (GuestVirtualAddress & (SVM_GUEST_PAGE_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    ULONG64 resolvedGpa = 0;
    ULONG64 leaf = 0;
    if (!SvmGuestResolveGva(Context, GuestVirtualAddress, &resolvedGpa, &leaf))
        return STATUS_NOT_FOUND;

    const ULONG64 expectedGpaPage =
        ExpectedGuestPhysicalAddress & SVM_GUEST_ADDRESS_MASK;
    if ((resolvedGpa & SVM_GUEST_ADDRESS_MASK) != expectedGpaPage ||
        (leaf & (SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
            SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX)) !=
            (SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
                SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX))
    {
        DbgPrint("[SVM][GUESTMAP][FAIL] Verify GVA=0x%llX resolvedGPA=0x%llX expectedGPA=0x%llX leaf=0x%llX expectedFlags=0x%llX\\n",
            (unsigned long long)GuestVirtualAddress,
            (unsigned long long)resolvedGpa,
            (unsigned long long)ExpectedGuestPhysicalAddress,
            (unsigned long long)leaf,
            (unsigned long long)(SVM_GUEST_PTE_PRESENT | SVM_GUEST_PTE_WRITE |
                SVM_GUEST_PTE_USER | SVM_GUEST_PTE_NX));
        return STATUS_DATA_ERROR;
    }

    ULONG64 resolvedHpa = 0;
    NTSTATUS status = SvmNptResolveGpa(
        Npt, resolvedGpa, &resolvedHpa, nullptr);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG64 expectedHpaPage =
        (ULONG64)ExpectedHostPhysicalAddress.QuadPart & SVM_GUEST_ADDRESS_MASK;
    if ((resolvedHpa & SVM_GUEST_ADDRESS_MASK) != expectedHpaPage)
    {
        DbgPrint("[SVM][GUESTMAP][FAIL] Verify NPT GPA=0x%llX resolvedHPA=0x%llX expectedHPA=0x%llX\\n",
            (unsigned long long)resolvedGpa,
            (unsigned long long)resolvedHpa,
            (unsigned long long)ExpectedHostPhysicalAddress.QuadPart);
        return STATUS_DATA_ERROR;
    }

    *ResolvedGuestPhysicalAddress = resolvedGpa;
    *ResolvedHostPhysicalAddress = resolvedHpa;
    return STATUS_SUCCESS;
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
    if (!IdentityMap &&
        GuestGpaBase > (SVM_GUEST_ADDRESS_MASK -
            (SVM_GUEST_GPA_STRIDE - SVM_GUEST_PAGE_SIZE)))
        return STATUS_INTEGER_OVERFLOW;

    RtlZeroMemory(Context, sizeof(*Context));
    InitializeListHead(&Context->AdditionalTablePages);
    Context->GuestGpaBase = GuestGpaBase;
    Context->NextDynamicGpa = GuestGpaBase + 0x00080000ULL;
    Context->IdentityMap = IdentityMap;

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
    // read 25, compare it, write 100, then return the SVM1 signature only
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
            0x81, 0xF9, 0x19, 0x00, 0, 0,
            0x75, 0x0F,
            0xC7, 0x00, 0x64, 0x00, 0, 0,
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

    // Standalone NPT fixture: host-only Original=25; Guest-visible Shadow starts at 25.
    const ULONG originalValue = 25;
    const ULONG shadowValue = 25;
    // Keep the software validation fields synchronized with the default
    // NPT guest payload. Without these defaults, the standalone VMRUN
    // smoke-test fails ValidatePreparedGuestState before any Process
    // Snapshot request has had a chance to populate the fixture values (25/100).
    Context->TestExpectedValue = shadowValue;
    Context->TestReplacementValue = 100;
    RtlCopyMemory(Context->TestOriginalPage, &originalValue, sizeof(originalValue));
    RtlCopyMemory(Context->TestShadowPage, Context->TestOriginalPage, SVM_GUEST_PAGE_SIZE);
    RtlCopyMemory(Context->TestShadowPage, &shadowValue, sizeof(shadowValue));

    Context->Pml4Gpa = pml4Gpa;
    Context->PdptGpa = pdptGpa;
    Context->PdGpa = pdGpa;
    Context->PtGpa = ptGpa;
    Context->GuestCr3 = pml4Gpa;
    Context->GuestCodeGva = SVM_GUEST_CODE_GVA;
    Context->GuestStackGva = SVM_GUEST_STACK_GVA + SVM_GUEST_PAGE_SIZE - sizeof(ULONG64);
    Context->GuestIdtGva = SVM_GUEST_IDT_GVA;

    if (*(volatile ULONG*)Context->TestOriginalPage != 25 ||
        *(volatile ULONG*)Context->TestShadowPage != 25 ||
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
    SVM_DETAIL("[SVM][GUESTMEM] Guest payload staged and byte-verified: mode=%s size=%u; NPT mode reads 25 and writes 100 through Guest GVA\n",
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
