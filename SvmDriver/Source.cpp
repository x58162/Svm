
#include <ntddk.h>
#include <intrin.h>
#include "SvmShared.h"
#include "SvmVmcb.h"
#pragma intrinsic(__cpuid)
#pragma intrinsic(__readmsr)

PDEVICE_OBJECT g_DeviceObject = nullptr;

SVM_STATUS g_SvmStatus = {};

// ======================================
// SVM CPU Diagnostic
// ======================================

static VOID DiagnoseAllProcessors()
{
    RtlZeroMemory(&g_SvmStatus, sizeof(g_SvmStatus));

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
        affinity.Mask =
            ((KAFFINITY)1) << processorNumber.Number;

        KeSetSystemGroupAffinityThread(
            &affinity,
            &previousAffinity
        );

        SVM_CPU_STATUS* cpu =
            &g_SvmStatus.Cpu[index];

        cpu->Group = processorNumber.Group;
        cpu->Number = processorNumber.Number;

        ULONG cpuInfo[4] = {};

        // Maximum Extended CPUID
        __cpuid((int*)cpuInfo, 0x80000000);

        ULONG maxExtendedLeaf = cpuInfo[0];

        // SVM Support
        if (maxExtendedLeaf >= 0x80000001)
        {
            __cpuid((int*)cpuInfo, 0x80000001);

            cpu->SvmSupported =
                (cpuInfo[2] & (1 << 2)) != 0;
        }

        // SVM Features
        if (cpu->SvmSupported &&
            maxExtendedLeaf >= 0x8000000A)
        {
            __cpuid((int*)cpuInfo, 0x8000000A);

            cpu->SvmRevision = cpuInfo[0];
            cpu->MaxAsid = cpuInfo[1];

            cpu->NptSupported =
                (cpuInfo[3] & (1 << 0)) != 0;

            cpu->NripsSupported =
                (cpuInfo[3] & (1 << 3)) != 0;
        }

        // Read MSRs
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

        // Restore original processor affinity
        KeRevertToUserGroupAffinityThread(
            &previousAffinity
        );
    }

    g_SvmStatus.DiagnosticSuccess =
        successfulCount == processorCount;

    DbgPrint("\n");
    DbgPrint("========== ALL CPU SVM DIAGNOSTIC ==========\n");

    DbgPrint("[SVM] Processor Count: %lu\n",
        g_SvmStatus.ProcessorCount);

    for (ULONG i = 0; i < processorCount; i++)
    {
        SVM_CPU_STATUS* cpu =
            &g_SvmStatus.Cpu[i];

        DbgPrint("\n");
        DbgPrint("[SVM] CPU Index: %lu\n", i);

        DbgPrint("[SVM] Group: %lu Number: %lu\n",
            cpu->Group,
            cpu->Number);

        DbgPrint("[SVM] Hardware Support: %s\n",
            cpu->SvmSupported ? "YES" : "NO");

        DbgPrint("[SVM] Revision: %lu\n",
            cpu->SvmRevision);

        DbgPrint("[SVM] Max ASID: %lu\n",
            cpu->MaxAsid);

        DbgPrint("[SVM] NPT: %s\n",
            cpu->NptSupported ? "YES" : "NO");

        DbgPrint("[SVM] NRIPS: %s\n",
            cpu->NripsSupported ? "YES" : "NO");

        if (cpu->MsrReadSuccess)
        {
            DbgPrint("[SVM] EFER: 0x%llX\n",
                cpu->Efer);

            DbgPrint("[SVM] EFER.SVME: %s\n",
                (cpu->Efer & (1ULL << 12))
                ? "ENABLED" : "DISABLED");

            DbgPrint("[SVM] VM_CR: 0x%llX\n",
                cpu->VmCr);

            DbgPrint("[SVM] SVMDIS: %s\n",
                (cpu->VmCr & (1ULL << 4))
                ? "BLOCKED" : "ALLOWED");

            DbgPrint("[SVM] LOCK: %s\n",
                (cpu->VmCr & (1ULL << 3))
                ? "LOCKED" : "UNLOCKED");
        }
        else
        {
            DbgPrint("[SVM] MSR READ FAILED\n");
        }
    }

    DbgPrint("\n");
    DbgPrint("========== DIAGNOSTIC COMPLETE ==========\n");
}

// ======================================
// Create / Close
// ======================================

static NTSTATUS DispatchCreateClose(
    PDEVICE_OBJECT DeviceObject,
    PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return STATUS_SUCCESS;
}

// ======================================
// Device Control
// ======================================

static NTSTATUS DispatchDeviceControl(
    PDEVICE_OBJECT DeviceObject,
    PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PIO_STACK_LOCATION stack =
        IoGetCurrentIrpStackLocation(Irp);

    ULONG controlCode =
        stack->Parameters.DeviceIoControl.IoControlCode;

    ULONG outputLength =
        stack->Parameters.DeviceIoControl.OutputBufferLength;

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;

    if (controlCode == IOCTL_SVM_GET_STATUS)
    {
        if (outputLength < sizeof(SVM_STATUS))
        {
            status = STATUS_BUFFER_TOO_SMALL;
        }
        else
        {
            PVOID buffer =
                Irp->AssociatedIrp.SystemBuffer;

            if (buffer == nullptr)
            {
                status = STATUS_INVALID_USER_BUFFER;
            }
            else
            {
                RtlCopyMemory(
                    buffer,
                    &g_SvmStatus,
                    sizeof(SVM_STATUS)
                );

                information = sizeof(SVM_STATUS);
                status = STATUS_SUCCESS;
            }
        }
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = information;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    return status;
}

// ======================================
// Unload
// ======================================

static VOID DriverUnload(
    PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    UNICODE_STRING symbolicName;

    RtlInitUnicodeString(
        &symbolicName,
        SVM_SYMBOLIC_NAME
    );

    IoDeleteSymbolicLink(&symbolicName);

    if (g_DeviceObject != nullptr)
    {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;
    }

    DbgPrint("[SvmDriver] Unloaded\n");
}

// ======================================
// Driver Entry
// ======================================

extern "C"
NTSTATUS DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);

    UNICODE_STRING deviceName;
    UNICODE_STRING symbolicName;

    RtlInitUnicodeString(
        &deviceName,
        SVM_DEVICE_NAME
    );

    RtlInitUnicodeString(
        &symbolicName,
        SVM_SYMBOLIC_NAME
    );

    NTSTATUS status =
        IoCreateDevice(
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
        return status;
    }

    status = IoCreateSymbolicLink(
        &symbolicName,
        &deviceName
    );

    if (!NT_SUCCESS(status))
    {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = nullptr;

        return status;
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] =
        DispatchCreateClose;

    DriverObject->MajorFunction[IRP_MJ_CLOSE] =
        DispatchCreateClose;

    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] =
        DispatchDeviceControl;

    DriverObject->DriverUnload = DriverUnload;

    g_DeviceObject->Flags |= DO_BUFFERED_IO;

    DiagnoseAllProcessors();

    g_DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    DbgPrint("[SvmDriver] Loaded\n");

    return STATUS_SUCCESS;
}
