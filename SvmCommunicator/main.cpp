#include <Windows.h>
#include <iostream>
#include <iomanip>

#include "SvmShared.h"

static void
PrintStatus(const SVM_STATUS& status)
{
    std::cout << "\n========== SVM STATUS ==========\n";

    std::cout << "Version        : " << status.Version << "\n";

    std::cout << "Flags          : 0x"
        << std::hex << std::uppercase
        << status.Flags << std::dec << "\n";

    std::cout << "VMCB Size      : 0x"
        << std::hex << status.VmcbSize << std::dec << "\n";

    std::cout << "VMCB Alignment : 0x"
        << std::hex << status.VmcbAlignment << std::dec << "\n";

    std::cout << "Driver Loaded  : "
        << ((status.Flags & SVM_FLAG_DRIVER_LOADED) ? "YES" : "NO")
        << "\n";

    std::cout << "VMCB Allocated : "
        << ((status.Flags & SVM_FLAG_VMCB_ALLOCATED) ? "YES" : "NO")
        << "\n";

    std::cout << "VMCB Aligned   : "
        << ((status.Flags & SVM_FLAG_VMCB_ALIGNED) ? "YES" : "NO")
        << "\n";

    std::cout << "================================\n";
}

static bool
SendRequest(
    HANDLE device,
    DWORD controlCode,
    const char* operation,
    bool expectSuccess = true
    )
{
    SVM_STATUS status = {};
    DWORD bytesReturned = 0;

    const BOOL result = DeviceIoControl(
        device,
        controlCode,
        nullptr,
        0,
        &status,
        sizeof(status),
        &bytesReturned,
        nullptr
    );

    if (!result)
    {
        const DWORD error = GetLastError();

        std::cout << "[FAIL] " << operation
            << " Win32 error: " << error << "\n";

        return !expectSuccess;
    }

    std::cout << "[OK] " << operation
        << " Bytes: " << bytesReturned << "\n";

    if (bytesReturned >= sizeof(SVM_STATUS))
    {
        PrintStatus(status);
    }
    else
    {
        std::cout << "[FAIL] Invalid response size\n";
        return false;
    }

    return expectSuccess;
}

int main()
{
    std::cout << "========================================\n";
    std::cout << "       AMD SVM COMMUNICATOR\n";
    std::cout << "========================================\n";

    HANDLE device = CreateFileW(
        SVM_USER_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    if (device == INVALID_HANDLE_VALUE)
    {
        std::cout << "[FAIL] Cannot connect to SvmDriver\n";
        std::cout << "GetLastError: " << GetLastError() << "\n";
        std::cout << "Press Enter to exit...";
        std::cin.get();
        return 1;
    }

    std::cout << "[OK] Connected to SvmDriver\n";

    bool success = true;

    success = SendRequest(
        device,
        SVM_IOCTL_GET_STATUS,
        "GET STATUS"
    ) && success;

    if (success)
    {
        success = SendRequest(
            device,
            SVM_IOCTL_ALLOCATE_VMCB,
            "ALLOCATE VMCB"
        ) && success;
    }

    if (success)
    {
        success = SendRequest(
            device,
            SVM_IOCTL_GET_STATUS,
            "VERIFY VMCB"
        ) && success;
    }

    if (success)
    {
        success = SendRequest(
            device,
            SVM_IOCTL_FREE_VMCB,
            "FREE VMCB"
        ) && success;
    }

    if (success)
    {
        success = SendRequest(
            device,
            SVM_IOCTL_GET_STATUS,
            "FINAL STATUS"
        ) && success;
    }

    CloseHandle(device);

    std::cout << "\n========================================\n";
    std::cout << (success ? "       TEST COMPLETED\n" : "       TEST FAILED\n");
    std::cout << "========================================\n";

    std::cout << "Press Enter to exit...";
    std::cin.get();

    return success ? 0 : 1;
}
