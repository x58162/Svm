#pragma once

#if defined(_KERNEL_MODE) || defined(_NTDDK_)
#include <ntddk.h>
#else
#include <Windows.h>
#include <winioctl.h>
#include <stddef.h>
#endif

#define SVM_DEVICE_NAME      L"\\Device\\SvmDriver"
#define SVM_SYMBOLIC_NAME    L"\\DosDevices\\SvmDriver"
#define SVM_USER_DEVICE_PATH L"\\\\.\\SvmDriver"
// Backward-compatible name used by the earlier communicator source.
#define SVM_DEVICE_PATH SVM_USER_DEVICE_PATH

#define SVM_MAX_PROCESSORS 256

#define IOCTL_SVM_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_SVM_ALLOCATE_VMCB \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_FREE_VMCB \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_RUN_VMRUN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_RUN_PROCESS_VALUE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_MAP_PROCESS_RANGE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_RUN_PROCESS_RANGE_TEST \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_UNMAP_PROCESS_RANGE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SVM_WRITE_SHADOW_VALUE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Snapshot and map a bounded user-process range into the isolated Guest.
// This IOCTL prepares mappings only; it does not execute VMRUN.
#define SVM_PROCESS_RANGE_MAX_PAGES 16

typedef struct _SVM_PROCESS_RANGE_REQUEST
{
    ULONG ProcessId;
    ULONG Length;
    ULONG64 Address;
    // Optional bounded Guest test. TestAddress=0 keeps map-only behavior.
    ULONG64 TestAddress;
    ULONG ExpectedValue;
    ULONG ReplacementValue;
} SVM_PROCESS_RANGE_REQUEST, *PSVM_PROCESS_RANGE_REQUEST;

// Test one aligned 32-bit value from a caller-selected process address.
// The driver snapshots it into a private original/shadow page pair; Guest
// accesses only the shadow mapping, and the NPT test can deny its write.
typedef struct _SVM_PROCESS_VALUE_REQUEST
{
    ULONG ProcessId;
    ULONG Reserved;
    ULONG64 Address;
    ULONG ExpectedValue;
    ULONG ReplacementValue;
} SVM_PROCESS_VALUE_REQUEST, *PSVM_PROCESS_VALUE_REQUEST;

// Write one aligned 32-bit value only into the private Shadow page of an
// already mapped, explicitly selected process address. Original memory is read-only.
typedef struct _SVM_SHADOW_WRITE_REQUEST
{
    ULONG ProcessId;
    ULONG ExpectedOriginalValue;
    ULONG64 Address;
    ULONG ReplacementValue;
} SVM_SHADOW_WRITE_REQUEST, *PSVM_SHADOW_WRITE_REQUEST;

#define SVM_VMCB_SIZE       0x1000
#define SVM_VMCB_ALIGNMENT  0x1000

#define SVM_FLAG_DRIVER_LOADED  0x00000001
#define SVM_FLAG_VMCB_ALLOCATED 0x00000002
#define SVM_FLAG_VMCB_ALIGNED   0x00000004
#define SVM_FLAG_VMCB_VERIFIED  0x00000008
#define SVM_FLAG_HSAVE_ALLOCATED 0x00000010
#define SVM_FLAG_HSAVE_ALIGNED   0x00000020
#define SVM_FLAG_CPU_AFFINITY_VERIFIED 0x00000040
#define SVM_FLAG_VMRUN_EXECUTED 0x00000080
#define SVM_FLAG_VMRUN_PASSED   0x00000100

typedef struct _SVM_CPU_STATUS
{
    USHORT Group;
    UCHAR Number;
    UCHAR SvmSupported;

    ULONG SvmRevision;
    ULONG MaxAsid;

    UCHAR NptSupported;
    UCHAR NripsSupported;
    UCHAR MsrReadSuccess;
    UCHAR Reserved;

    ULONG64 Efer;
    ULONG64 VmCr;

} SVM_CPU_STATUS, *PSVM_CPU_STATUS;

typedef struct _SVM_STATUS
{
    ULONG Version;
    ULONG ProcessorCount;
    ULONG DiagnosticSuccess;
    ULONG Flags;

    ULONG VmcbSize;
    ULONG VmcbAlignment;

    SVM_CPU_STATUS Cpu[SVM_MAX_PROCESSORS];

    // NPT smoke-test results returned to user-mode clients.
    ULONG NptEnabled;
    ULONG NptTestExecuted;
    ULONG NptTestPassed;
    ULONG GuestReadValue;
    ULONG ShadowWriteValue;
    ULONG OriginalValue;

    // Last observed Nested Page Fault from the read-only NPT write test.
    ULONG NptFaultObserved;
    ULONG64 NptFaultInfo1;
    ULONG64 NptFaultGpa;
    ULONG64 NptFaultGuestRip;

} SVM_STATUS, *PSVM_STATUS;

#if defined(_KERNEL_MODE) || defined(_NTDDK_)
C_ASSERT(sizeof(SVM_CPU_STATUS) == 32);
C_ASSERT(FIELD_OFFSET(SVM_STATUS, Cpu) == 24);
#else
static_assert(sizeof(SVM_CPU_STATUS) == 32, "SVM_CPU_STATUS layout mismatch");
static_assert(offsetof(SVM_STATUS, Cpu) == 24, "SVM_STATUS layout mismatch");
#endif
