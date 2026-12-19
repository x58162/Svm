#include "SvmVmcb.h"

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

    DbgPrint(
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

    DbgPrint(
        "[SVM] VMCB field read/write verification PASSED "
        "(ASID/TSC/EFER/RIP/RSP)\n"
    );

    return STATUS_SUCCESS;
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

    DbgPrint("[SVM] VMCB memory released\n");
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

    DbgPrint("[SVM] Host Save Area allocated: VA=%p PA=%llX Size=0x1000\\n",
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
    DbgPrint("[SVM] Host Save Area released\\n");
}
