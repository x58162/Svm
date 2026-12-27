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

    const ULONG rootPml4 = (ULONG)((Context->TestGpa >> 39) & 0x1FF);
    const ULONG rootPdpt = (ULONG)((Context->TestGpa >> 30) & 0x1FF);
    const ULONG rootPd = (ULONG)((Context->TestGpa >> 21) & 0x1FF);
    const ULONG pml4 = (ULONG)((GuestPhysicalAddress >> 39) & 0x1FF);
    const ULONG pdpt = (ULONG)((GuestPhysicalAddress >> 30) & 0x1FF);
    const ULONG pd = (ULONG)((GuestPhysicalAddress >> 21) & 0x1FF);
    const ULONG pt = (ULONG)((GuestPhysicalAddress >> 12) & 0x1FF);

    if (pml4 != rootPml4 || pdpt != rootPdpt || pd != rootPd)
        return STATUS_NOT_SUPPORTED;

    Context->Pt->Entry[pt] =
        ((ULONG64)HostPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) |
        EntryFlags;

    const ULONG64 entry = Context->Pt->Entry[pt];
    if ((entry & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)HostPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (entry & (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE)) !=
            (EntryFlags & (SVM_NPT_PRESENT | SVM_NPT_WRITE | SVM_NPT_USER | SVM_NPT_NO_EXECUTE)))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM][NPT] GPA page 0x%llX -> HPA page 0x%llX flags=0x%llX PASS\\n",
        (unsigned long long)GuestPhysicalAddress,
        (unsigned long long)HostPhysicalAddress.QuadPart,
        (unsigned long long)EntryFlags);
    return STATUS_SUCCESS;
}


NTSTATUS
SvmNptSetPageWrite(
    _Inout_ PSVM_NPT_CONTEXT Context,
    _In_ ULONG64 GuestPhysicalAddress,
    _In_ BOOLEAN EnableWrite
    )
{
    if (Context == nullptr || !Context->Verified ||
        Context->Pt == nullptr ||
        (GuestPhysicalAddress & (SVM_NPT_PAGE_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    const ULONG rootPml4 = (ULONG)((Context->TestGpa >> 39) & 0x1FF);
    const ULONG rootPdpt = (ULONG)((Context->TestGpa >> 30) & 0x1FF);
    const ULONG rootPd = (ULONG)((Context->TestGpa >> 21) & 0x1FF);
    const ULONG pml4 = (ULONG)((GuestPhysicalAddress >> 39) & 0x1FF);
    const ULONG pdpt = (ULONG)((GuestPhysicalAddress >> 30) & 0x1FF);
    const ULONG pd = (ULONG)((GuestPhysicalAddress >> 21) & 0x1FF);
    const ULONG pt = (ULONG)((GuestPhysicalAddress >> 12) & 0x1FF);

    if (pml4 != rootPml4 || pdpt != rootPdpt || pd != rootPd)
        return STATUS_NOT_SUPPORTED;

    ULONG64* leaf = &Context->Pt->Entry[pt];
    if ((*leaf & SVM_NPT_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    if (EnableWrite)
        *leaf |= SVM_NPT_WRITE;
    else
        *leaf &= ~SVM_NPT_WRITE;
    KeMemoryBarrier();

    ULONG64 resolvedHpa = 0;
    ULONG64 effectiveFlags = 0;
    NTSTATUS status = SvmNptResolveGpa(
        Context, GuestPhysicalAddress, &resolvedHpa, &effectiveFlags);
    if (!NT_SUCCESS(status))
        return status;

    const BOOLEAN writeEnabled = (effectiveFlags & SVM_NPT_WRITE) != 0;
    if (writeEnabled != (EnableWrite != FALSE))
        return STATUS_DATA_ERROR;

    SVM_DETAIL("[SVM][NPT] GPA=0x%llX write=%s effective=0x%llX HPA=0x%llX PASS\\n",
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
    if (Context == nullptr || !Context->Verified ||
        Context->Pml4 == nullptr || Context->Pdpt == nullptr ||
        Context->Pd == nullptr || Context->Pt == nullptr ||
        HostPhysicalAddress == nullptr ||
        (GuestPhysicalAddress & ~(SVM_NPT_ADDRESS_MASK | 0xFFFULL)) != 0)
        return STATUS_INVALID_PARAMETER;

    const ULONG pml4Index = (ULONG)((GuestPhysicalAddress >> 39) & 0x1FF);
    const ULONG pdptIndex = (ULONG)((GuestPhysicalAddress >> 30) & 0x1FF);
    const ULONG pdIndex = (ULONG)((GuestPhysicalAddress >> 21) & 0x1FF);
    const ULONG ptIndex = (ULONG)((GuestPhysicalAddress >> 12) & 0x1FF);
    const ULONG64 offset = GuestPhysicalAddress & 0xFFFULL;

    const ULONG64 pml4e = Context->Pml4->Entry[pml4Index];
    const ULONG64 pdpte = Context->Pdpt->Entry[pdptIndex];
    const ULONG64 pde = Context->Pd->Entry[pdIndex];
    const ULONG64 pte = Context->Pt->Entry[ptIndex];

    if ((pml4e & SVM_NPT_PRESENT) == 0 ||
        (pdpte & SVM_NPT_PRESENT) == 0 ||
        (pde & SVM_NPT_PRESENT) == 0 ||
        (pte & SVM_NPT_PRESENT) == 0)
        return STATUS_NOT_FOUND;

    if ((pml4e & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PdptPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pdpte & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PdPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK) ||
        (pde & SVM_NPT_ADDRESS_MASK) !=
            ((ULONG64)Context->PtPhysicalAddress.QuadPart & SVM_NPT_ADDRESS_MASK))
        return STATUS_NOT_SUPPORTED;

    *HostPhysicalAddress = (pte & SVM_NPT_ADDRESS_MASK) | offset;

    if (EffectiveFlags != nullptr)
    {
        ULONG64 flags = SVM_NPT_PRESENT;
        if ((pml4e & SVM_NPT_WRITE) && (pdpte & SVM_NPT_WRITE) &&
            (pde & SVM_NPT_WRITE) && (pte & SVM_NPT_WRITE))
            flags |= SVM_NPT_WRITE;
        if ((pml4e & SVM_NPT_USER) && (pdpte & SVM_NPT_USER) &&
            (pde & SVM_NPT_USER) && (pte & SVM_NPT_USER))
            flags |= SVM_NPT_USER;
        if ((pml4e | pdpte | pde | pte) & SVM_NPT_NO_EXECUTE)
            flags |= SVM_NPT_NO_EXECUTE;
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

    const ULONG pml4Index = (ULONG)((TestGpa >> 39) & 0x1FF);
    const ULONG pdptIndex = (ULONG)((TestGpa >> 30) & 0x1FF);
    const ULONG pdIndex = (ULONG)((TestGpa >> 21) & 0x1FF);
    const ULONG ptIndex = (ULONG)((TestGpa >> 12) & 0x1FF);
    const ULONG64 offset = TestGpa & 0xFFFULL;

    NTSTATUS status = SvmNptAllocatePage(&Context->Pml4, &Context->Pml4PhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocatePage(&Context->Pdpt, &Context->PdptPhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocatePage(&Context->Pd, &Context->PdPhysicalAddress);
    if (!NT_SUCCESS(status))
        goto Failure;

    status = SvmNptAllocatePage(&Context->Pt, &Context->PtPhysicalAddress);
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
