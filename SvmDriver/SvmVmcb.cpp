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
