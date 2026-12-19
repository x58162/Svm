
#include <Windows.h>
#include <cstdio>
#include "..\\include\\SvmShared.h"

int main()
{
    printf("========================================\n");
    printf("       AMD SVM ALL CPU DIAGNOSTIC\n");
    printf("========================================\n\n");

    HANDLE hDevice = CreateFileW(
        SVM_DEVICE_PATH,
        GENERIC_READ,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    if (hDevice == INVALID_HANDLE_VALUE)
    {
        printf("[!] CreateFile failed: %lu\n",
            GetLastError());

        return 1;
    }

    printf("[+] Connected to SvmDriver\n\n");

    SVM_STATUS status = {};

    DWORD bytesReturned = 0;

    BOOL result = DeviceIoControl(
        hDevice,
        IOCTL_SVM_GET_STATUS,
        nullptr,
        0,
        &status,
        sizeof(status),
        &bytesReturned,
        nullptr
    );

    if (!result)
    {
        printf("[!] DeviceIoControl failed: %lu\n",
            GetLastError());

        CloseHandle(hDevice);
        return 1;
    }

    printf("[+] Received %lu bytes\n", bytesReturned);

    printf("[+] Processor Count: %lu\n",
        status.ProcessorCount);

    printf("[+] Diagnostic Complete: %s\n\n",
        status.DiagnosticSuccess ? "YES" : "NO");

    for (ULONG i = 0; i < status.ProcessorCount; i++)
    {
        SVM_CPU_STATUS* cpu = &status.Cpu[i];

        printf("----------------------------------------\n");

        printf("CPU Index          : %lu\n", i);

        printf("Group              : %lu\n", cpu->Group);

        printf("Number             : %lu\n", cpu->Number);

        printf("SVM Supported      : %s\n",
            cpu->SvmSupported ? "YES" : "NO");

        printf("SVM Revision       : %lu\n",
            cpu->SvmRevision);

        printf("Max ASID           : %lu\n",
            cpu->MaxAsid);

        printf("NPT Supported      : %s\n",
            cpu->NptSupported ? "YES" : "NO");

        printf("NRIPS Supported    : %s\n",
            cpu->NripsSupported ? "YES" : "NO");

        if (cpu->MsrReadSuccess)
        {
            printf("EFER               : 0x%llX\n",
                cpu->Efer);

            printf("EFER.SVME          : %s\n",
                (cpu->Efer & (1ULL << 12))
                ? "ENABLED" : "DISABLED");

            printf("VM_CR              : 0x%llX\n",
                cpu->VmCr);

            printf("SVMDIS             : %s\n",
                (cpu->VmCr & (1ULL << 4))
                ? "BLOCKED" : "ALLOWED");

            printf("LOCK               : %s\n",
                (cpu->VmCr & (1ULL << 3))
                ? "LOCKED" : "UNLOCKED");
        }
        else
        {
            printf("MSR Read           : FAILED\n");
        }
    }

    printf("\n========================================\n");
    printf("       DIAGNOSTIC FINISHED\n");
    printf("========================================\n");

    CloseHandle(hDevice);

    return 0;
}
