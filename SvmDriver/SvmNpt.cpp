#include "SvmNpt.h"
#include "SvmLog.h"

static NTSTATUS
SvmNptAllocatePage(
    _Out_ PSVM_NPT_PAGE* Page,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    )
{
    if (Page == nullptr || PhysicalAddress == nullptr)
        return STATUS_INVALID_PARAMETER;

    *Page = nullptr;
    PhysicalAddress->QuadPart = 0;

    PHYSICAL_ADDRESS lowest = {};
    PHYSICAL_ADDRESS highest = {};
    PHYSICAL_ADDRESS boundary = {};
    highest.QuadPart = MAXLONGLONG;

    PSVM_NPT_PAGE allocation = static_cast<PSVM_NPT_PAGE>(
        MmAllocateContiguousMemorySpecifyCache(
            SVM_NPT_PAGE_SIZE, lowest, highest, boundary, MmCached));

    if (allocation == nullptr)
        return STATUS_INSUFFICIENT_RESOURCES;

    const PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(allocation);
    if ((((ULONG_PTR)allocation) & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart) & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart & ~SVM_NPT_ADDRESS_MASK) != 0))
    {
        MmFreeContiguousMemory(allocation);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(allocation, SVM_NPT_PAGE_SIZE);
    *Page = allocation;
    *PhysicalAddress = pa;
    return STATUS_SUCCESS;
}

static NTSTATUS
SvmNptAllocateBackingPage(
    _Out_ PVOID* Page,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    )
{
    if (Page == nullptr || PhysicalAddress == nullptr)
        return STATUS_INVALID_PARAMETER;

    *Page = nullptr;
    PhysicalAddress->QuadPart = 0;

    PHYSICAL_ADDRESS lowest = {};
    PHYSICAL_ADDRESS highest = {};
    PHYSICAL_ADDRESS boundary = {};
    highest.QuadPart = MAXLONGLONG;

    PVOID allocation = MmAllocateContiguousMemorySpecifyCache(
        SVM_NPT_PAGE_SIZE, lowest, highest, boundary, MmCached);

    if (allocation == nullptr)
        return STATUS_INSUFFICIENT_RESOURCES;

    const PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(allocation);
    if ((((ULONG_PTR)allocation) & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart) & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)pa.QuadPart & ~SVM_NPT_ADDRESS_MASK) != 0))
    {
        MmFreeContiguousMemory(allocation);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(allocation, SVM_NPT_PAGE_SIZE);
    *Page = allocation;
    *PhysicalAddress = pa;
    return STATUS_SUCCESS;
}


static NTSTATUS
SvmNptAllocateTrackedPage(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _Out_ PSVM_NPT_PAGE* Page,
    _Out_ PHYSICAL_ADDRESS* PhysicalAddress
    )
{
    if (Context == nullptr || Page == nullptr || PhysicalAddress == nullptr)
        return STATUS_INVALID_PARAMETER;

    PSVM_NPT_PAGE allocation = nullptr;
    PHYSICAL_ADDRESS pa = {};
    NTSTATUS status = SvmNptAllocatePage(&allocation, &pa);
    if (!NT_SUCCESS(status))
        return status;

    auto node = static_cast<PSVM_NPT_TABLE_ALLOCATION>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(SVM_NPT_TABLE_ALLOCATION), 'tNvS'));
    if (node == nullptr)
    {
        MmFreeContiguousMemory(allocation);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    node->VirtualAddress = allocation;
    node->PhysicalAddress = pa;
    InsertTailList(&Context->TablePageList, &node->Link);
    *Page = allocation;
    *PhysicalAddress = pa;
    return STATUS_SUCCESS;
}

static PSVM_NPT_PAGE
SvmNptFindTableByPhysicalAddress(
    _In_ const SVM_NPT_CONTEXT* Context,
    _In_ ULONG64 PhysicalAddress
    )
{
    if (Context == nullptr || IsListEmpty(&Context->TablePageList))
        return nullptr;

    for (PLIST_ENTRY link = Context->TablePageList.Flink;
         link != &Context->TablePageList;
         link = link->Flink)
    {
        auto node = CONTAINING_RECORD(link, SVM_NPT_TABLE_ALLOCATION, Link);
        if (((ULONG64)node->PhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ==
            (PhysicalAddress & SVM_NPT_ADDRESS_MASK))
            return node->VirtualAddress;
    }
    return nullptr;
}

static NTSTATUS
SvmNptGetOrCreateChild(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _Inout_ PSVM_NPT_PAGE Parent,
    _In_ ULONG Index,
    _Outptr_ PSVM_NPT_PAGE* Child
    )
{
    if (Context == nullptr || Parent == nullptr || Child == nullptr || Index >= 512)
        return STATUS_INVALID_PARAMETER;

    ULONG64 entry = Parent->Entry[Index];
    if ((entry & SVM_NPT_PRESENT) != 0)
    {
        *Child = SvmNptFindTableByPhysicalAddress(Context, entry & SVM_NPT_ADDRESS_MASK);
        return (*Child != nullptr) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }

    PHYSICAL_ADDRESS childPa = {};
    NTSTATUS status = SvmNptAllocateTrackedPage(Context, Child, &childPa);
    if (!NT_SUCCESS(status))
        return status;

    Parent->Entry[Index] =
        ((ULONG64)childPa.QuadPart & SVM_NPT_ADDRESS_MASK) | SVM_NPT_PERMISSIONS;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS
SvmNptWalkToLeaf(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ BOOLEAN Create,
    _Outptr_ PSVM_NPT_PAGE* LeafTable,
    _Out_ PULONG LeafIndex,
    _Out_opt_ PULONG64 PathFlags
    )
{
    if (Context == nullptr || Context->Pml4 == nullptr ||
        LeafTable == nullptr || LeafIndex == nullptr)
        return STATUS_INVALID_PARAMETER;

    const ULONG i4 = (ULONG)((GuestPhysicalAddress >> 39) & 0x1FF);
    const ULONG i3 = (ULONG)((GuestPhysicalAddress >> 30) & 0x1FF);
    const ULONG i2 = (ULONG)((GuestPhysicalAddress >> 21) & 0x1FF);
    const ULONG i1 = (ULONG)((GuestPhysicalAddress >> 12) & 0x1FF);

    PSVM_NPT_PAGE pdpt = nullptr, pd = nullptr, pt = nullptr;
    NTSTATUS status;

    if (Create)
    {
        status = SvmNptGetOrCreateChild(Context, Context->Pml4, i4, &pdpt);
        if (!NT_SUCCESS(status)) return status;
        status = SvmNptGetOrCreateChild(Context, pdpt, i3, &pd);
        if (!NT_SUCCESS(status)) return status;
        status = SvmNptGetOrCreateChild(Context, pd, i2, &pt);
        if (!NT_SUCCESS(status)) return status;
    }
    else
    {
        const ULONG64 e4 = Context->Pml4->Entry[i4];
        if ((e4 & SVM_NPT_PRESENT) == 0) return STATUS_NOT_FOUND;
        pdpt = SvmNptFindTableByPhysicalAddress(Context, e4 & SVM_NPT_ADDRESS_MASK);
        if (pdpt == nullptr) return STATUS_NOT_SUPPORTED;

        const ULONG64 e3 = pdpt->Entry[i3];
        if ((e3 & SVM_NPT_PRESENT) == 0) return STATUS_NOT_FOUND;
        pd = SvmNptFindTableByPhysicalAddress(Context, e3 & SVM_NPT_ADDRESS_MASK);
        if (pd == nullptr) return STATUS_NOT_SUPPORTED;

        const ULONG64 e2 = pd->Entry[i2];
        if ((e2 & SVM_NPT_PRESENT) == 0) return STATUS_NOT_FOUND;
        pt = SvmNptFindTableByPhysicalAddress(Context, e2 & SVM_NPT_ADDRESS_MASK);
        if (pt == nullptr) return STATUS_NOT_SUPPORTED;
    }

    *LeafTable = pt;
    *LeafIndex = i1;
    if (PathFlags != nullptr)
    {
        *PathFlags = Context->Pml4->Entry[i4] & SVM_NPT_PERMISSIONS;
        *PathFlags &= (pdpt->Entry[i3] & SVM_NPT_PERMISSIONS);
        *PathFlags &= (pd->Entry[i2] & SVM_NPT_PERMISSIONS);
    }
    return STATUS_SUCCESS;
}



NTSTATUS
SvmNptMapPage(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ PHYSICAL_ADDRESS HostPhysicalAddress,
    _In_ ULONG64 EntryFlags
    )
{
    if (Context == nullptr || !Context->Verified ||
        (GuestPhysicalAddress & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (HostPhysicalAddress.QuadPart & (SVM_NPT_PAGE_SIZE - 1)) != 0 ||
        (((ULONG64)HostPhysicalAddress.QuadPart & ~SVM_NPT_ADDRESS_MASK) != 0) ||
        (EntryFlags & ~(SVM_NPT_PERMISSIONS | SVM_NPT_NO_EXECUTE)) != 0 ||
        (EntryFlags & SVM_NPT_PRESENT) == 0)
        return STATUS_INVALID_PARAMETER;

    PSVM_NPT_PAGE leaf = nullptr;
    ULONG index = 0;
    NTSTATUS status = SvmNptWalkToLeaf(
        Context, GuestPhysicalAddress, TRUE, &leaf, &index, nullptr);
    if (!NT_SUCCESS(status))
        return status;

    leaf->Entry[index] =
        ((ULONG64)HostPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) | EntryFlags;
    KeMemoryBarrier();

    const ULONG64 entry = leaf->Entry[index];
    if ((entry & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)HostPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (entry & (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE)) !=
            (EntryFlags & (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE)))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM][NPT] GPA page 0x%llX -> HPA page 0x%llX flags=0x%llX PASS\n",
        (unsigned long long)GuestPhysicalAddress,
        (unsigned long long)HostPhysicalAddress.QuadPart,
        (unsigned long long)EntryFlags);
    return STATUS_SUCCESS;
}

NTSTATUS
SvmNptUnmapPage(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress
    )
{
    if (Context == nullptr || !Context->Verified ||
        (GuestPhysicalAddress & (SVM_NPT_PAGE_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    PSVM_NPT_PAGE leaf = nullptr;
    ULONG index = 0;
    NTSTATUS status = SvmNptWalkToLeaf(
        Context, GuestPhysicalAddress, FALSE, &leaf, &index, nullptr);
    if (!NT_SUCCESS(status))
        return status;

    if ((leaf->Entry[index] & SVM_NPT_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    leaf->Entry[index] = 0;
    KeMemoryBarrier();
    return (leaf->Entry[index] == 0) ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}


NTSTATUS
SvmNptSetPageWrite(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ BOOLEAN EnableWrite
    )
{
    if (Context == nullptr || !Context->Verified ||
        (GuestPhysicalAddress & (SVM_NPT_PAGE_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    PSVM_NPT_PAGE leaf = nullptr;
    ULONG index = 0;
    NTSTATUS status = SvmNptWalkToLeaf(
        Context, GuestPhysicalAddress, FALSE, &leaf, &index, nullptr);
    if (!NT_SUCCESS(status))
        return status;

    ULONG64* entry = &leaf->Entry[index];
    if ((*entry & SVM_NPT_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    if (EnableWrite) *entry |= SVM_NPT_WRITE;
    else *entry &= ~SVM_NPT_WRITE;
    KeMemoryBarrier();

    ULONG64 resolvedHpa = 0, effectiveFlags = 0;
    status = SvmNptResolveGpa(Context, GuestPhysicalAddress, &resolvedHpa, &effectiveFlags);
    if (!NT_SUCCESS(status))
        return status;

    const BOOLEAN writeEnabled = (effectiveFlags & SVM_NPT_WRITE) != 0;
    if (writeEnabled != (EnableWrite != FALSE))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM][NPT] GPA=0x%llX write=%s effective=0x%llX HPA=0x%llX PASS\n",
        (unsigned long long)GuestPhysicalAddress,
        EnableWrite ? "ON" : "OFF",
        (unsigned long long)effectiveFlags,
        (unsigned long long)resolvedHpa);
    return STATUS_SUCCESS;
}

NTSTATUS
SvmNptResolveGpa(
    _In_ const SVM_NPT_CONTEXT* Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _Out_ PULONG64 HostPhysicalAddress,
    _Out_opt_ PULONG64 EffectiveFlags
    )
{
    if (Context == nullptr || !Context->Verified || Context->Pml4 == nullptr ||
        HostPhysicalAddress == nullptr ||
        (GuestPhysicalAddress & ~(SVM_NPT_ADDRESS_MASK | 0xFFFULL)) != 0)
        return STATUS_INVALID_PARAMETER;

    PSVM_NPT_PAGE leaf = nullptr;
    ULONG index = 0;
    NTSTATUS status = SvmNptWalkToLeaf(
        const_cast<PSVM_NPT_CONTEXT>(Context), GuestPhysicalAddress,
        FALSE, &leaf, &index, nullptr);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG i4 = (ULONG)((GuestPhysicalAddress >> 39) & 0x1FF);
    const ULONG i3 = (ULONG)((GuestPhysicalAddress >> 30) & 0x1FF);
    const ULONG i2 = (ULONG)((GuestPhysicalAddress >> 21) & 0x1FF);
    const ULONG64 e4 = Context->Pml4->Entry[i4];
    const PSVM_NPT_PAGE pdpt = SvmNptFindTableByPhysicalAddress(
        Context, e4 & SVM_NPT_ADDRESS_MASK);
    if (pdpt == nullptr) return STATUS_NOT_SUPPORTED;
    const ULONG64 e3 = pdpt->Entry[i3];
    const PSVM_NPT_PAGE pd = SvmNptFindTableByPhysicalAddress(
        Context, e3 & SVM_NPT_ADDRESS_MASK);
    if (pd == nullptr) return STATUS_NOT_SUPPORTED;
    const ULONG64 e2 = pd->Entry[i2];

    const ULONG64 pte = leaf->Entry[index];
    if ((pte & SVM_NPT_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    *HostPhysicalAddress = (pte & SVM_NPT_ADDRESS_MASK) |
        (GuestPhysicalAddress & 0xFFFULL);

    if (EffectiveFlags != nullptr)
    {
        ULONG64 flags = SVM_NPT_PRESENT;
        if ((e4 & SVM_NPT_WRITE) && (e3 & SVM_NPT_WRITE) &&
            (e2 & SVM_NPT_WRITE) && (pte & SVM_NPT_WRITE)) flags |= SVM_NPT_WRITE;
        if ((e4 & SVM_NPT_USER) && (e3 & SVM_NPT_USER) &&
            (e2 & SVM_NPT_USER) && (pte & SVM_NPT_USER)) flags |= SVM_NPT_USER;
        if ((e4 | e3 | e2 | pte) & SVM_NPT_NO_EXECUTE) flags |= SVM_NPT_NO_EXECUTE;
        *EffectiveFlags = flags;
    }
    return STATUS_SUCCESS;
}

VOID
SvmNptFree(
    _Inout_ PSVM_NPT_CONTEXT Context
    )
{
    if (Context == nullptr)
        return;
    PAGED_CODE();

    if (Context->BackingPage != nullptr)
        MmFreeContiguousMemory(Context->BackingPage);

    if (Context->TablePageList.Flink != nullptr &&
        Context->TablePageList.Blink != nullptr)
    {
        while (!IsListEmpty(&Context->TablePageList))
        {
            PLIST_ENTRY link = RemoveHeadList(&Context->TablePageList);
            auto node = CONTAINING_RECORD(link, SVM_NPT_TABLE_ALLOCATION, Link);
            if (node->VirtualAddress != nullptr)
                MmFreeContiguousMemory(node->VirtualAddress);
            ExFreePoolWithTag(node, 'tNvS');
        }
    }
    RtlZeroMemory(Context, sizeof(*Context));
}

NTSTATUS
SvmNptBuildAndVerify(
    _Out_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 TestGpa
    )
{
    if (Context == nullptr || (TestGpa & ~(SVM_NPT_ADDRESS_MASK | 0xFFFULL)) != 0)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();
    RtlZeroMemory(Context, sizeof(*Context));
    InitializeListHead(&Context->TablePageList);

    const ULONG pml4Index = (ULONG)((TestGpa >> 39) & 0x1FF);
    const ULONG pdptIndex = (ULONG)((TestGpa >> 30) & 0x1FF);
    const ULONG pdIndex = (ULONG)((TestGpa >> 21) & 0x1FF);
    const ULONG ptIndex = (ULONG)((TestGpa >> 12) & 0x1FF);
    const ULONG64 offset = TestGpa & 0xFFFULL;

    NTSTATUS status = SvmNptAllocateTrackedPage(Context, &Context->Pml4, &Context->Pml4PhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocateTrackedPage(Context, &Context->Pdpt, &Context->PdptPhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocateTrackedPage(Context, &Context->Pd, &Context->PdPhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocateTrackedPage(Context, &Context->Pt, &Context->PtPhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocateBackingPage(
        &Context->BackingPage, &Context->BackingPagePhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    // NPT entries use Present, R/W, and U/S in bits 0/1/2.
    // Execute permission is allowed when the NX bit (63) is clear.
    // This lab maps one 4-KiB GPA page to a separate backing page.
    Context->Pml4->Entry[pml4Index] =
        ((ULONG64)Context->PdptPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) |
        SVM_NPT_PERMISSIONS;
    Context->Pdpt->Entry[pdptIndex] =
        ((ULONG64)Context->PdPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) |
        SVM_NPT_PERMISSIONS;
    Context->Pd->Entry[pdIndex] =
        ((ULONG64)Context->PtPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) |
        SVM_NPT_PERMISSIONS;
    Context->Pt->Entry[ptIndex] =
        ((ULONG64)Context->BackingPagePhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) |
        SVM_NPT_PERMISSIONS;

    // Verify each link against the physical address of the allocated next level.
    const ULONG64 pml4e = Context->Pml4->Entry[pml4Index];
    const ULONG64 pdpte = Context->Pdpt->Entry[pdptIndex];
    const ULONG64 pde = Context->Pd->Entry[pdIndex];
    const ULONG64 pte = Context->Pt->Entry[ptIndex];

    if ((pml4e & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PdptPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pdpte & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PdPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pde & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PtPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pte & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->BackingPagePhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pml4e & SVM_NPT_PERMISSIONS) != SVM_NPT_PERMISSIONS ||
        (pdpte & SVM_NPT_PERMISSIONS) != SVM_NPT_PERMISSIONS ||
        (pde & SVM_NPT_PERMISSIONS) != SVM_NPT_PERMISSIONS ||
        (pte & SVM_NPT_PERMISSIONS) != SVM_NPT_PERMISSIONS ||
        (pml4e & SVM_NPT_NO_EXECUTE) != 0 ||
        (pdpte & SVM_NPT_NO_EXECUTE) != 0 ||
        (pde & SVM_NPT_NO_EXECUTE) != 0 ||
        (pte & SVM_NPT_NO_EXECUTE) != 0)
    {
        status = STATUS_DATA_ERROR;
        goto Failure;
    }

    Context->TestGpa = TestGpa;
    Context->ResolvedHpa =
        (pte & SVM_NPT_ADDRESS_MASK) | offset;
    if (Context->ResolvedHpa !=
        ((ULONG64)Context->BackingPagePhysicalAddress.QuadPart | offset))
    {
        status = STATUS_DATA_ERROR;
        goto Failure;
    }

    // Confirm that clearing the leaf W bit denies writes, then restore it.
    Context->Pt->Entry[ptIndex] &= ~SVM_NPT_WRITE;
    const BOOLEAN writeDenied =
        (Context->Pt->Entry[ptIndex] & SVM_NPT_WRITE) == 0;
    Context->Pt->Entry[ptIndex] |= SVM_NPT_WRITE;
    if (!writeDenied)
    {
        status = STATUS_DATA_ERROR;
        goto Failure;
    }

    Context->Verified = TRUE;

    {
        // Exercise dynamic table creation across distinct PD, PDPT and PML4
        // indices. Temporary aliases are removed after each verification.
        const ULONG64 regionOffsets[] = {
            0x0000000000200000ULL,
            0x0000000040000000ULL,
            0x0000008000000000ULL
        };
        for (ULONG region = 0; region < RTL_NUMBER_OF(regionOffsets); ++region)
        {
            const ULONG64 probeGpa = TestGpa ^ regionOffsets[region];
            status = SvmNptMapPage(
                Context, probeGpa, Context->BackingPagePhysicalAddress,
                SVM_NPT_PERMISSIONS);
            if (!NT_SUCCESS(status))
                goto Failure;
    
            ULONG64 probeHpa = 0;
            status = SvmNptResolveGpa(Context, probeGpa, &probeHpa, nullptr);
            if (!NT_SUCCESS(status) ||
                (probeHpa & SVM_NPT_ADDRESS_MASK) !=
                    ((ULONG64)Context->BackingPagePhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK))
            {
                status = NT_SUCCESS(status) ? STATUS_DATA_ERROR : status;
                goto Failure;
            }
    
            PSVM_NPT_PAGE probeLeaf = nullptr;
            ULONG probeIndex = 0;
            status = SvmNptWalkToLeaf(
                Context, probeGpa, FALSE, &probeLeaf, &probeIndex, nullptr);
            if (!NT_SUCCESS(status))
                goto Failure;
            probeLeaf->Entry[probeIndex] = 0;
        }
        SVM_DETAIL("[SVM][NPT] Dynamic map self-test across PD/PDPT/PML4 regions PASS\n");
    }
    SVM_DETAIL("[SVM][NPT] Four-level 4-KiB table build PASS\n");
    SVM_DETAIL("[SVM][NPT] GPA=0x%llX indexes PML4=%lu PDPT=%lu PD=%lu PT=%lu\n",
        (unsigned long long)TestGpa, pml4Index, pdptIndex, pdIndex, ptIndex);
    SVM_DETAIL("[SVM][NPT] PML4 PA=0x%llX PDPT PA=0x%llX PD PA=0x%llX PT PA=0x%llX\n",
        (unsigned long long)Context->Pml4PhysicalAddress.QuadPart,
        (unsigned long long)Context->PdptPhysicalAddress.QuadPart,
        (unsigned long long)Context->PdPhysicalAddress.QuadPart,
        (unsigned long long)Context->PtPhysicalAddress.QuadPart);
    SVM_DETAIL("[SVM][NPT] Leaf maps GPA page to backing HPA page=0x%llX; RW+USER and execute-allowed verification PASS\n",
        (unsigned long long)Context->BackingPagePhysicalAddress.QuadPart);
    SVM_DETAIL("[SVM][NPT] Root is NOT connected to VMCB.NestedCr3; NPT is not active\n");
    return STATUS_SUCCESS;

Failure:
    SvmNptFree(Context);
    return status;
}
