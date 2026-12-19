#include <ntddk.h>
#include <intrin.h>

#include "..\\include\\SvmShared.h"
#include "SvmVmcb.h"

#pragma intrinsic(__cpuid)
#pragma intrinsic(__readmsr)

static PDEVICE_OBJECT g_DeviceObject = nullptr;
static SVM_STATUS g_SvmStatus = {};

static KMUTEX g_VmcbMutex;
static PSVM_VMCB g_Vmcb = nullptr;
static PHYSICAL_ADDRESS g_VmcbPhysicalAddress = {};
static BOOLEAN g_VmcbVerified = FALSE;

static PVOID g_Hsave[SVM_MAX_PROCESSORS] = {};
static PHYSICAL_ADDRESS g_HsavePhysicalAddress[SVM_MAX_PROCESSORS] = {};
static ULONG g_HsaveCount = 0;

static VOID FreeHostSaveAreas()
{
    for (ULONG i = 0; i < SVM_MAX_PROCESSORS; ++i)
    {
        if (g_Hsave[i] != nullptr)
        {
            SvmHsaveFree(g_Hsave[i]);
            g_Hsave[i] = nullptr;
            g_HsavePhysicalAddress[i].QuadPart = 0;
        }
    }

    g_HsaveCount = 0;
}

static NTSTATUS AllocateHostSaveAreas(ULONG processorCount)
{
    if (processorCount == 0 || processorCount > SVM_MAX_PROCESSORS)
    {
        return STATUS_INVALID_PARAMETER;
    }

    FreeHostSaveAreas();

    for (ULONG i = 0; i < processorCount; ++i)
    {
        NTSTATUS status = SvmHsaveAllocate(
            &g_Hsave[i],
            &g_HsavePhysicalAddress[i]
        );

        if (!NT_SUCCESS(status))
        {
            DbgPrint("[SVM] HSAVE allocation failed for CPU index %lu: 0x%08X\n",
                i, status);
            FreeHostSaveAreas();
            return status;
        }

        if ((((ULONG_PTR)g_Hsave[i]) & (SVM_VMCB_PAGE_ALIGN - 1)) != 0 ||
            (((ULONG64)g_HsavePhysicalAddress[i].QuadPart) &
                (SVM_VMCB_PAGE_ALIGN - 1)) != 0)
        {
            FreeHostSaveAreas();
            return STATUS_DATATYPE_MISALIGNMENT;
        }

        ++g_HsaveCount;
        DbgPrint("[SVM] CPU index %lu HSAVE VA=%p PA=%llX aligned\n",
            i, g_Hsave[i],
            (unsigned long long)g_HsavePhysicalAddress[i].QuadPart);
    }

    return STATUS_SUCCESS;
}

// ============================================================
// SVM CPU diagnostic (preserved from the existing project)
// ============================================================

static VOID DiagnoseAllProcessors()
{
    RtlZeroMemory(&g_SvmStatus, sizeof(g_SvmStatus));

    g_SvmStatus.Version = 1;
    g_SvmStatus.VmcbSize = SVM_VMCB_SIZE;
    g_SvmStatus.VmcbAlignment = SVM_VMCB_ALIGNMENT;

    ULONG processorCount =
        KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);

    if (processorCount > SVM_MAX_PROCESSORS)
    {
        processorCount = SVM_MAX_PROCESSORS;
    }

    g_SvmStatus.ProcessorCount = processorCount;

    ULONG successfulCount = 0;

    for (ULONG index = 0; index < processorCount; index++)
    {
        PROCESSOR_NUMBER processorNumber = {};

        NTSTATUS status =
            KeGetProcessorNumberFromIndex(index, &processorNumber);

        if (!NT_SUCCESS(status))
        {
            continue;
        }

        GROUP_AFFINITY affinity = {};
        GROUP_AFFINITY previousAffinity = {};

        affinity.Group = processorNumber.Group;
        affinity.Mask = ((KAFFINITY)1) << processorNumber.Number;

        KeSetSystemGroupAffinityThread(&affinity, &previousAffinity);

        SVM_CPU_STATUS* cpu = &g_SvmStatus.Cpu[index];

        cpu->Group = processorNumber.Group;
        cpu->Number = processorNumber.Number;

        ULONG cpuInfo[4] = {};

        __cpuid((int*)cpuInfo, 0x80000000);
        ULONG maxExtendedLeaf = cpuInfo[0];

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

        __try
        {
            cpu->Efer = __readmsr(0xC0000080);
            cpu->VmCr = __readmsr(0xC0010114);
            cpu->MsrReadSuccess = 1;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            cpu->MsrReadSuccess = 0;
        }

        successfulCount++;

        KeRevertToUserGroupAffinityThread(&previousAffinity);
    }

    g_SvmStatus.DiagnosticSuccess =
        (successfulCount == processorCount);

    DbgPrint("\n========== ALL CPU SVM DIAGNOSTIC ==========\n");
    DbgPrint("[SVM] Processor Count: %lu\n", processorCount);

    for (ULONG i = 0; i < processorCount; i++)
    {
        SVM_CPU_STATUS* cpu = &g_SvmStatus.Cpu[i];

        DbgPrint(
            "[SVM] CPU %lu Group %u Number %u | SVM %s | Rev %lu | ASID %lu | NPT %s | NRIPS %s\n",
            i,
            cpu->Group,
            cpu->Number,
            cpu->SvmSupported ? "YES" : "NO",
            cpu->SvmRevision,
            cpu->MaxAsid,
            cpu->NptSupported ? "YES" : "NO",
            cpu->NripsSupported ? "YES" : "NO"
        );

        if (cpu->MsrReadSuccess)
        {
            DbgPrint(
                "[SVM] EFER=0x%llX SVME=%s VM_CR=0x%llX SVMDIS=%s LOCK=%s\n",
                cpu->Efer,
                (cpu->Efer & (1ULL << 12)) ? "ENABLED" : "DISABLED",
                cpu->VmCr,
                (cpu->VmCr & (1ULL << 4)) ? "BLOCKED" : "ALLOWED",
                (cpu->VmCr & (1ULL << 3)) ? "LOCKED" : "UNLOCKED"
            );
        }
        else
        {
            DbgPrint("[SVM] MSR READ FAILED\n");
        }
    }

    DbgPrint("========== DIAGNOSTIC COMPLETE ==========\n");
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

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;

    if (controlCode != IOCTL_SVM_GET_STATUS &&
        controlCode != IOCTL_SVM_ALLOCATE_VMCB &&
        controlCode != IOCTL_SVM_FREE_VMCB)
    {
        status = STATUS_INVALID_DEVICE_REQUEST;
        goto Complete;
    }

    if (outputLength < sizeof(SVM_STATUS) ||
        Irp->AssociatedIrp.SystemBuffer == nullptr)
    {
        status = STATUS_BUFFER_TOO_SMALL;
        goto Complete;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
    {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Complete;
    }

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
        if (g_Vmcb == nullptr)
        {
            status = SvmVmcbAllocate(
                &g_Vmcb,
                &g_VmcbPhysicalAddress
            );

            if (NT_SUCCESS(status))
            {
                status = SvmVmcbVerifyLayout(g_Vmcb);

                if (NT_SUCCESS(status))
                {
                    g_VmcbVerified = TRUE;
                    status = AllocateHostSaveAreas(g_SvmStatus.ProcessorCount);
                }

                if (!NT_SUCCESS(status))
                {
                    FreeHostSaveAreas();
                    SvmVmcbFree(g_Vmcb);
                    g_Vmcb = nullptr;
                    g_VmcbPhysicalAddress.QuadPart = 0;
                    g_VmcbVerified = FALSE;
                }
            }
        }
        else
        {
            status = STATUS_DEVICE_BUSY;
        }
    }
    else if (controlCode == IOCTL_SVM_FREE_VMCB)
    {
        if (g_Vmcb != nullptr)
        {
            FreeHostSaveAreas();
            SvmVmcbFree(g_Vmcb);
            g_Vmcb = nullptr;
            g_VmcbPhysicalAddress.QuadPart = 0;
            g_VmcbVerified = FALSE;
            status = STATUS_SUCCESS;
        }
        else
        {
            status = STATUS_NOT_FOUND;
        }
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

        if (g_HsaveCount == g_SvmStatus.ProcessorCount &&
            g_HsaveCount != 0)
        {
            result->Flags |= SVM_FLAG_HSAVE_ALLOCATED;
            result->Flags |= SVM_FLAG_HSAVE_ALIGNED;
        }

        if (g_Vmcb != nullptr)
        {
            result->Flags |= SVM_FLAG_VMCB_ALLOCATED;

            if (g_VmcbVerified)
            {
                result->Flags |= SVM_FLAG_VMCB_VERIFIED;
            }

            if ((((ULONG_PTR)g_Vmcb) & (SVM_VMCB_ALIGNMENT - 1)) == 0 &&
                (((ULONG64)g_VmcbPhysicalAddress.QuadPart) &
                    (SVM_VMCB_ALIGNMENT - 1)) == 0)
            {
                result->Flags |= SVM_FLAG_VMCB_ALIGNED;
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

    DbgPrint("[SvmDriver] Unloading\n");

    KeWaitForSingleObject(
        &g_VmcbMutex,
        Executive,
        KernelMode,
        FALSE,
        nullptr
    );

    FreeHostSaveAreas();

    if (g_Vmcb != nullptr)
    {
        SvmVmcbFree(g_Vmcb);
        g_Vmcb = nullptr;
        g_VmcbPhysicalAddress.QuadPart = 0;
        g_VmcbVerified = FALSE;
    }

    KeReleaseMutex(&g_VmcbMutex, FALSE);

    UNICODE_STRING symbolicName;
    RtlInitUnicodeString(&symbolicName, SVM_SYMBOLIC_NAME);
    IoDeleteSymbolicLink(&symbolicName);

    if (g_DeviceObject != nullptr)
    {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;
    }

    DbgPrint("[SvmDriver] Unloaded\n");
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
        DbgPrint("[SvmDriver] IoCreateDevice failed: 0x%08X\n", status);
        return status;
    }

    status = IoCreateSymbolicLink(&symbolicName, &deviceName);

    if (!NT_SUCCESS(status))
    {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;
        return status;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
    DriverObject->DriverUnload = DriverUnload;

    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    DiagnoseAllProcessors();

    DbgPrint("[SvmDriver] Loaded\n");
    return STATUS_SUCCESS;
}
