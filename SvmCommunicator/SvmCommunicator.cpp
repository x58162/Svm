#include <Windows.h>
#include <cstdio>
#include <iostream>
#include <cstring>
#include <cstdlib>
#include "..\\include\\SvmShared.h"

static void PrintStatus(const SVM_STATUS& status)
{
    printf("\n========== SVM STATUS ==========\n");
    printf("Version            : %lu\n", status.Version);
    printf("Processor Count    : %lu\n", status.ProcessorCount);
    printf("Diagnostic Complete: %s\n",
        status.DiagnosticSuccess ? "YES" : "NO");
    printf("Driver Loaded      : %s\n",
        (status.Flags & SVM_FLAG_DRIVER_LOADED) ? "YES" : "NO");
    printf("VMCB Allocated     : %s\n",
        (status.Flags & SVM_FLAG_VMCB_ALLOCATED) ? "YES" : "NO");
    printf("VMCB Aligned       : %s\n",
        (status.Flags & SVM_FLAG_VMCB_ALIGNED) ? "YES" : "NO");
    printf("VMCB Verified      : %s\n",
        (status.Flags & SVM_FLAG_VMCB_VERIFIED) ? "YES" : "NO");
    printf("CPU Affinity Check : %s\n",
        (status.Flags & SVM_FLAG_CPU_AFFINITY_VERIFIED) ? "PASS" : "NO");
    printf("HSAVE Allocated    : %s\n",
        (status.Flags & SVM_FLAG_HSAVE_ALLOCATED) ? "YES" : "NO");
    printf("HSAVE Aligned      : %s\n",
        (status.Flags & SVM_FLAG_HSAVE_ALIGNED) ? "YES" : "NO");
    printf("VMRUN Executed     : %s\n",
        (status.Flags & SVM_FLAG_VMRUN_EXECUTED) ? "YES" : "NO");
    printf("VMRUN Passed       : %s\n",
        (status.Flags & SVM_FLAG_VMRUN_PASSED) ? "YES" : "NO");
    printf("VMCB Size          : 0x%lX\n", status.VmcbSize);
    printf("VMCB Alignment     : 0x%lX\n", status.VmcbAlignment);
    printf("NPT Enabled        : %s\n", status.NptEnabled ? "YES" : "NO");
    printf("NPT Test Executed  : %s\n", status.NptTestExecuted ? "YES" : "NO");
    printf("NPT Test Passed    : %s\n", status.NptTestPassed ? "YES" : "NO");
    if (status.NptTestExecuted)
    {
        printf("Guest Read Value   : %lu\n", status.GuestReadValue);
        printf("Shadow Value       : %lu\n", status.ShadowWriteValue);
        printf("Original Value     : %lu\n", status.OriginalValue);
    }
    printf("NPT Fault Observed : %s\n", status.NptFaultObserved ? "YES" : "NO");
    if (status.NptFaultObserved)
    {
        printf("NPT Fault Info1    : 0x%llX\n", status.NptFaultInfo1);
        printf("NPT Fault GPA      : 0x%llX\n", status.NptFaultGpa);
        printf("NPT Fault Guest RIP: 0x%llX\n", status.NptFaultGuestRip);
    }

    for (ULONG i = 0; i < status.ProcessorCount &&
         i < SVM_MAX_PROCESSORS; ++i)
    {
        const SVM_CPU_STATUS* cpu = &status.Cpu[i];

        printf("\n----------------------------------------\n");
        printf("CPU Index          : %lu\n", i);
        printf("Group              : %u\n", cpu->Group);
        printf("Number             : %u\n", cpu->Number);
        printf("SVM Supported      : %s\n",
            cpu->SvmSupported ? "YES" : "NO");
        printf("SVM Revision       : %lu\n", cpu->SvmRevision);
        printf("Max ASID           : %lu\n", cpu->MaxAsid);
        printf("NPT Supported      : %s\n",
            cpu->NptSupported ? "YES" : "NO");
        printf("NRIPS Supported    : %s\n",
            cpu->NripsSupported ? "YES" : "NO");

        if (cpu->MsrReadSuccess)
        {
            printf("EFER               : 0x%llX\n", cpu->Efer);
            printf("EFER.SVME          : %s\n",
                (cpu->Efer & (1ULL << 12)) ? "ENABLED" : "DISABLED");
            printf("VM_CR              : 0x%llX\n", cpu->VmCr);
            printf("SVMDIS             : %s\n",
                (cpu->VmCr & (1ULL << 4)) ? "BLOCKED" : "ALLOWED");
            printf("LOCK               : %s\n",
                (cpu->VmCr & (1ULL << 3)) ? "LOCKED" : "UNLOCKED");
        }
        else
        {
            printf("MSR Read           : FAILED\n");
        }
    }

    printf("\n================================\n");
}

static bool SendRequest(
    HANDLE device,
    DWORD controlCode,
    const char* requestName,
    SVM_STATUS& status)
{
    DWORD bytesReturned = 0;
    ZeroMemory(&status, sizeof(status));

    BOOL ok = DeviceIoControl(
        device,
        controlCode,
        nullptr,
        0,
        &status,
        sizeof(status),
        &bytesReturned,
        nullptr
    );

    if (!ok)
    {
        printf("[FAIL] %s. Win32 error: %lu\n",
            requestName, GetLastError());
        return false;
    }

    if (bytesReturned != sizeof(status))
    {
        printf("[FAIL] %s. Unexpected response size: %lu (expected %zu)\n",
            requestName, bytesReturned, sizeof(status));
        return false;
    }

    printf("[OK] %s. Received %lu bytes\n",
        requestName, bytesReturned);
    PrintStatus(status);
    return true;
}


static bool ParseU64(const char* text, unsigned long long& value)
{
    char* end = nullptr;
    value = std::strtoull(text, &end, 0);
    return end != text && *end == '\0';
}

static int ListProcessRegions(
    unsigned long long pid,
    unsigned long long requestedBase,
    unsigned long long requestedLength)
{
    if (pid == 0 || pid > 0xFFFFFFFFULL)
    {
        printf("Invalid PID.\n");
        return 2;
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
        FALSE, (DWORD)pid);
    if (!process)
    {
        printf("[FAIL] OpenProcess PID=%llu error=%lu\n", pid, GetLastError());
        return 1;
    }

    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const ULONG_PTR minAddress = (ULONG_PTR)si.lpMinimumApplicationAddress;
    const ULONG_PTR maxAddress = (ULONG_PTR)si.lpMaximumApplicationAddress;
    ULONG_PTR cursor = requestedBase ? (ULONG_PTR)requestedBase : minAddress;
    if (cursor < minAddress) cursor = minAddress;
    ULONG_PTR limit = maxAddress;
    if (requestedLength)
    {
        if (requestedLength > (unsigned long long)(maxAddress - cursor))
        {
            CloseHandle(process);
            printf("Requested range exceeds user address-space limit.\n");
            return 2;
        }
        limit = cursor + (ULONG_PTR)requestedLength;
    }

    printf("[ADDRESS SEARCH] PID=%llu Range=0x%llX-0x%llX\n",
        pid, (unsigned long long)cursor, (unsigned long long)limit);
    printf("BaseAddress       RegionSize        State    Protect  Type    \n");

    unsigned long long count = 0;
    while (cursor < limit)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        SIZE_T queried = VirtualQueryEx(process, (LPCVOID)cursor, &mbi, sizeof(mbi));
        if (queried != sizeof(mbi))
        {
            const ULONG_PTR next = cursor + si.dwPageSize;
            if (next <= cursor) break;
            cursor = next;
            continue;
        }

        const ULONG_PTR regionBase = (ULONG_PTR)mbi.BaseAddress;
        const ULONG_PTR regionEnd = regionBase + mbi.RegionSize;
        if (regionEnd <= cursor) break;

        const DWORD protection = mbi.Protect & 0xFF;
        const bool readable = protection == PAGE_READONLY ||
            protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
            protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
            protection == PAGE_EXECUTE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && readable &&
            (mbi.Protect & PAGE_GUARD) == 0)
        {
            const ULONG_PTR shownBase = regionBase < cursor ? cursor : regionBase;
            const ULONG_PTR shownEnd = regionEnd > limit ? limit : regionEnd;
            const char* type = mbi.Type == MEM_IMAGE ? "IMAGE" :
                (mbi.Type == MEM_MAPPED ? "MAPPED" :
                (mbi.Type == MEM_PRIVATE ? "PRIVATE" : "OTHER"));
            printf("0x%016llX 0x%016llX COMMIT 0x%02X   %-7s\n",
                (unsigned long long)shownBase,
                (unsigned long long)(shownEnd - shownBase),
                (unsigned int)mbi.Protect, type);
            ++count;
        }
        cursor = regionEnd;
    }

    printf("[ADDRESS SEARCH] %llu readable committed regions found.\n", count);
    CloseHandle(process);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc >= 3 && argc <= 5 && std::strcmp(argv[1], "--regions") == 0)
    {
        unsigned long long pid = 0, base = 0, length = 0;
        if (!ParseU64(argv[2], pid) ||
            (argc >= 4 && !ParseU64(argv[3], base)) ||
            (argc >= 5 && !ParseU64(argv[4], length)))
        {
            printf("Usage: SvmCommunicator.exe --regions PID [BASE [LENGTH]]\n");
            return 2;
        }
        return ListProcessRegions(pid, base, length);
    }

    const bool requestVmrun = (argc == 2 && std::strcmp(argv[1], "--vmrun") == 0);
    const bool requestRangeMap =
        (argc == 5 && std::strcmp(argv[1], "--map-range") == 0);
    const bool requestRangeTest =
        (argc == 8 && std::strcmp(argv[1], "--map-range-test") == 0);
    bool rangeRunBlocked = false;
    bool rangeRunSkipped = false;
    SVM_PROCESS_RANGE_REQUEST rangeRequest = {};
    if (requestRangeMap || requestRangeTest)
    {
        char* endPid = nullptr;
        char* endAddress = nullptr;
        char* endLength = nullptr;
        const unsigned long long pid = std::strtoull(argv[2], &endPid, 0);
        const unsigned long long address = std::strtoull(argv[3], &endAddress, 0);
        const unsigned long long length = std::strtoull(argv[4], &endLength, 0);
        if (endPid == argv[2] || *endPid != '\0' ||
            endAddress == argv[3] || *endAddress != '\0' ||
            endLength == argv[4] || *endLength != '\0' ||
            pid == 0 || pid > 0xFFFFFFFFULL || length == 0 ||
            length > (SVM_PROCESS_RANGE_MAX_PAGES * 0x1000ULL))
        {
            printf("Invalid PID, address, or length. Maximum range is %u bytes.\n",
                SVM_PROCESS_RANGE_MAX_PAGES * 0x1000UL);
            return 2;
        }
        rangeRequest.ProcessId = (ULONG)pid;
        rangeRequest.Address = (ULONG64)address;
        rangeRequest.Length = (ULONG)length;

        if (requestRangeTest)
        {
            char* endTestAddress = nullptr;
            char* endExpected = nullptr;
            char* endReplacement = nullptr;
            const unsigned long long testAddress =
                std::strtoull(argv[5], &endTestAddress, 0);
            const unsigned long long expected =
                std::strtoull(argv[6], &endExpected, 0);
            const unsigned long long replacement =
                std::strtoull(argv[7], &endReplacement, 0);
            if (endTestAddress == argv[5] || *endTestAddress != '\0' ||
                endExpected == argv[6] || *endExpected != '\0' ||
                endReplacement == argv[7] || *endReplacement != '\0' ||
                testAddress == 0 || expected > 0xFFFFFFFFULL ||
                replacement > 0xFFFFFFFFULL)
            {
                printf("Invalid test address, expected value, or replacement value.\n");
                return 2;
            }
            rangeRequest.TestAddress = (ULONG64)testAddress;
            rangeRequest.ExpectedValue = (ULONG)expected;
            rangeRequest.ReplacementValue = (ULONG)replacement;
        }
    }
    if (argc > 1 && !requestVmrun && !requestRangeMap && !requestRangeTest)
    {
        printf("Usage:\n");
        printf("  SvmCommunicator.exe --vmrun\n");
        printf("  SvmCommunicator.exe --map-range PID ADDRESS LENGTH\n");
        printf("  SvmCommunicator.exe --map-range-test PID BASE LENGTH TEST_ADDRESS EXPECTED REPLACEMENT\n");
        return 2;
    }

    printf("========================================\n");
    printf("       AMD SVM COMMUNICATOR\n");
    printf("========================================\n");

    HANDLE hDevice = CreateFileW(
        SVM_USER_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    if (hDevice == INVALID_HANDLE_VALUE)
    {
        printf("[FAIL] Cannot connect to SvmDriver. Error: %lu\n",
            GetLastError());
        return 1;
    }

    printf("[OK] Connected to SvmDriver\n");

    SVM_STATUS status = {};
    bool success = SendRequest(
        hDevice, IOCTL_SVM_GET_STATUS, "GET STATUS", status);

    bool vmcbAllocated = false;
    if (success)
    {
        success = SendRequest(
            hDevice, IOCTL_SVM_ALLOCATE_VMCB, "ALLOCATE VMCB", status);
        vmcbAllocated = success;
    }

    if (success)
    {
        success = SendRequest(
            hDevice, IOCTL_SVM_GET_STATUS, "VERIFY VMCB", status);
    }

    if (success && (requestRangeMap || requestRangeTest))
    {
        DWORD bytesReturned = 0;
        ZeroMemory(&status, sizeof(status));
        const BOOL mapOk = DeviceIoControl(
            hDevice,
            IOCTL_SVM_MAP_PROCESS_RANGE,
            &rangeRequest,
            sizeof(rangeRequest),
            &status,
            sizeof(status),
            &bytesReturned,
            nullptr);
        if (!mapOk)
        {
            printf("[FAIL] MAP PROCESS RANGE. Win32 error: %lu\n", GetLastError());
            success = false;
        }
        else if (bytesReturned != sizeof(status))
        {
            printf("[FAIL] MAP PROCESS RANGE. Unexpected response size: %lu\n",
                bytesReturned);
            success = false;
        }
        else
        {
            printf("[OK] MAP PROCESS RANGE request accepted: PID=%lu VA=0x%llX Length=0x%X\n",
                rangeRequest.ProcessId,
                (unsigned long long)rangeRequest.Address,
                rangeRequest.Length);
            PrintStatus(status);
        }
    }

    if (success && requestRangeTest)
    {
        printf("\n[WARNING] This runs Guest code on CPU 0 and writes only to the mapped Shadow page.\n");
        printf("Type RUN PROCESS RANGE TEST CPU0 to continue: ");
        char rangeConfirmation[48] = {};
        std::cin.getline(rangeConfirmation, sizeof(rangeConfirmation));
        if (std::strcmp(rangeConfirmation, "RUN PROCESS RANGE TEST CPU0") != 0)
        {
            rangeRunSkipped = true;
            printf("[SKIP] Range Guest execution was not confirmed; no VMRUN requested.\n");
        }
        else
        {
        DWORD bytesReturned = 0;
        ZeroMemory(&status, sizeof(status));
        const BOOL runOk = DeviceIoControl(
            hDevice,
            IOCTL_SVM_RUN_PROCESS_RANGE_TEST,
            nullptr,
            0,
            &status,
            sizeof(status),
            &bytesReturned,
            nullptr);
        if (!runOk)
        {
            const DWORD error = GetLastError();
            if (error == ERROR_NOT_SUPPORTED)
            {
                rangeRunBlocked = true;
                printf("[BLOCKED][EXPECTED] Range Guest VMRUN is disabled by the driver safety gate (Win32 error 50).\n");
                printf("Guest read/write    : NOT EXECUTED\n");
                printf("Shadow/Original     : NOT VERIFIED\n");
            }
            else
            {
                printf("[FAIL] RUN PROCESS RANGE TEST. Win32 error: %lu\n", error);
                success = false;
            }
        }
        else if (bytesReturned != sizeof(status))
        {
            printf("[FAIL] RUN PROCESS RANGE TEST. Unexpected response size: %lu\n",
                bytesReturned);
            success = false;
        }
        else
        {
            PrintStatus(status);
            if ((status.Flags & SVM_FLAG_VMRUN_PASSED) == 0 ||
                status.NptTestPassed == 0)
            {
                printf("[FAIL] Range Guest execution returned without a verified Shadow/Original result.\n");
                success = false;
            }
            else
            {
                printf("[OK] Range Guest test verified: read=%lu shadow=%lu original=%lu\n",
                    status.GuestReadValue, status.ShadowWriteValue, status.OriginalValue);
            }
        }
        }
    }

    if (success && requestVmrun)
    {
        printf("\n[WARNING] This explicitly requests a hardware VMRUN on CPU 0.\n");
        printf("Type RUN VMRUN CPU0 to continue: ");
        char confirmation[32] = {};
        std::cin.getline(confirmation, sizeof(confirmation));
        if (std::strcmp(confirmation, "RUN VMRUN CPU0") != 0)
        {
            printf("[SKIP] VMRUN confirmation not received.\n");
        }
        else
        {
            // The driver is intentionally built fail-closed. Win32 error 50
            // (ERROR_NOT_SUPPORTED) means the safety gate rejected VMRUN.
            // Treat that as an expected blocked result, not a test failure.
            DWORD bytesReturned = 0;
            ZeroMemory(&status, sizeof(status));
            const BOOL vmrunOk = DeviceIoControl(
                hDevice,
                IOCTL_SVM_RUN_VMRUN,
                nullptr,
                0,
                &status,
                sizeof(status),
                &bytesReturned,
                nullptr);

            if (!vmrunOk)
            {
                const DWORD error = GetLastError();
                if (error == ERROR_NOT_SUPPORTED)
                {
                    printf("[BLOCKED][EXPECTED] VMRUN disabled by driver safety gate (Win32 error 50).\n");
                    printf("VMRUN Executed     : NO\n");
                    printf("VMRUN Passed       : NOT RUN\n");
                    // Keep success=true so the normal FREE VMCB cleanup still runs.
                }
                else
                {
                    printf("[FAIL] RUN VMRUN CPU0. Win32 error: %lu\n", error);
                    success = false;
                }
            }
            else if (bytesReturned != sizeof(status))
            {
                printf("[FAIL] RUN VMRUN CPU0. Unexpected response size: %lu\n",
                    bytesReturned);
                success = false;
            }
            else
            {
                printf("[OK] RUN VMRUN CPU0 request completed.\n");
                PrintStatus(status);
                if ((status.Flags & SVM_FLAG_VMRUN_PASSED) == 0 ||
                    status.NptTestExecuted == 0 ||
                    status.NptTestPassed == 0 ||
                    status.GuestReadValue != 25 ||
                    status.ShadowWriteValue != 100 ||
                    status.OriginalValue != 25)
                {
                    printf("[FAIL] VMRUN returned, but the synthetic NPT shadow/original test did not pass.\n");
                    success = false;
                }
                else
                {
                    printf("[PASS] Synthetic NPT dual-page check: Guest read=%lu, Shadow=%lu, Original=%lu.\n",
                        status.GuestReadValue,
                        status.ShadowWriteValue,
                        status.OriginalValue);
                }
            }
        }
    }
    else if (success && !requestRangeMap && !requestRangeTest)
    {
        printf("[SKIP] VMRUN not requested. Use --vmrun to opt in.\n");
    }

    if (vmcbAllocated)
    {
        const bool freeSuccess = SendRequest(
            hDevice, IOCTL_SVM_FREE_VMCB, "FREE VMCB", status);
        success = success && freeSuccess;

        const bool finalStatusSuccess = SendRequest(
            hDevice, IOCTL_SVM_GET_STATUS, "FINAL STATUS", status);
        success = success && finalStatusSuccess;
    }

    CloseHandle(hDevice);

    printf("\n========================================\n");
    if (rangeRunBlocked)
        printf("       RANGE PREPARED; VMRUN BLOCKED\n");
    else if (rangeRunSkipped)
        printf("       RANGE PREPARED; GUEST NOT EXECUTED\n");
    else if (requestRangeMap)
        printf("       RANGE MAPPING PREPARED; GUEST NOT EXECUTED\n");
    else
        printf("%s\n", success ? "       TEST COMPLETED" : "       TEST FAILED");
    printf("========================================\n");
    printf("Press Enter to exit...");
    std::cin.get();

    return success ? 0 : 1;
}
