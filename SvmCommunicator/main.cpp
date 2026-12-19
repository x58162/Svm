#include <Windows.h>
#include <iostream>
#include <iomanip>

#include "SvmShared.h"

static void PrintStatus(const SVM_STATUS& status)
{
    std::cout << "\n========== SVM STATUS ==========\n";
    std::cout << "Version            : " << status.Version << "\n";
    std::cout << "Processor Count    : " << status.ProcessorCount << "\n";
    std::cout << "Diagnostic Complete: "
        << (status.DiagnosticSuccess ? "YES" : "NO") << "\n";
    std::cout << "Driver Loaded      : "
        << ((status.Flags & SVM_FLAG_DRIVER_LOADED) ? "YES" : "NO") << "\n";
    std::cout << "VMCB Allocated     : "
        << ((status.Flags & SVM_FLAG_VMCB_ALLOCATED) ? "YES" : "NO") << "\n";
    std::cout << "VMCB Aligned       : "
        << ((status.Flags & SVM_FLAG_VMCB_ALIGNED) ? "YES" : "NO") << "\n";
    std::cout << "VMCB Size          : 0x"
        << std::hex << status.VmcbSize << "\n";
    std::cout << "VMCB Alignment     : 0x"
        << status.VmcbAlignment << std::dec << "\n";

    for (ULONG i = 0; i < status.ProcessorCount &&
         i < SVM_MAX_PROCESSORS; ++i)
    {
        const SVM_CPU_STATUS& cpu = status.Cpu[i];

        std::cout << "\nCPU " << i
            << " Group " << cpu.Group
            << " Number " << static_cast<unsigned>(cpu.Number) << "\n";

        std::cout << "  SVM       : "
            << (cpu.SvmSupported ? "YES" : "NO") << "\n";
        std::cout << "  Revision  : " << cpu.SvmRevision << "\n";
        std::cout << "  Max ASID  : " << cpu.MaxAsid << "\n";
        std::cout << "  NPT       : "
            << (cpu.NptSupported ? "YES" : "NO") << "\n";
        std::cout << "  NRIPS     : "
            << (cpu.NripsSupported ? "YES" : "NO") << "\n";

        if (cpu.MsrReadSuccess)
        {
            std::cout << "  EFER      : 0x"
                << std::hex << cpu.Efer << "\n";
            std::cout << "  SVME      : "
                << ((cpu.Efer & (1ULL << 12)) ? "ENABLED" : "DISABLED")
                << "\n";
            std::cout << "  VM_CR     : 0x"
                << cpu.VmCr << std::dec << "\n";
        }
        else
        {
            std::cout << "  MSR Read  : FAILED\n";
        }
    }

    std::cout << "\n================================\n";
}

static bool SendRequest(
    HANDLE device,
    DWORD code,
    const char* name,
    SVM_STATUS& status)
{
    DWORD bytesReturned = 0;
    ZeroMemory(&status, sizeof(status));

    BOOL ok = DeviceIoControl(
        device,
        code,
        nullptr,
        0,
        &status,
        sizeof(status),
        &bytesReturned,
        nullptr
    );

    if (!ok)
    {
        std::cout << "[FAIL] " << name
            << " Win32 error: " << GetLastError() << "\n";
        return false;
    }

    if (bytesReturned != sizeof(status))
    {
        std::cout << "[FAIL] " << name
            << " unexpected response size: " << bytesReturned << "\n";
        return false;
    }

    std::cout << "[OK] " << name << "\n";
    PrintStatus(status);
    return true;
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
        std::cout << "[FAIL] Cannot connect to SvmDriver. Error: "
            << GetLastError() << "\n";
        std::cout << "Press Enter to exit...";
        std::cin.get();
        return 1;
    }

    std::cout << "[OK] Connected to SvmDriver\n";

    SVM_STATUS status = {};
    bool success = SendRequest(
        device, IOCTL_SVM_GET_STATUS, "GET STATUS", status);

    if (success)
    {
        success = SendRequest(
            device, IOCTL_SVM_ALLOCATE_VMCB, "ALLOCATE VMCB", status);
    }

    if (success)
    {
        success = SendRequest(
            device, IOCTL_SVM_GET_STATUS, "VERIFY VMCB", status);
    }

    if (success)
    {
        success = SendRequest(
            device, IOCTL_SVM_FREE_VMCB, "FREE VMCB", status);
    }

    if (success)
    {
        success = SendRequest(
            device, IOCTL_SVM_GET_STATUS, "FINAL STATUS", status);
    }

    CloseHandle(device);

    std::cout << "\n========================================\n";
    std::cout << (success ? "       TEST COMPLETED\n" : "       TEST FAILED\n");
    std::cout << "========================================\n";
    std::cout << "Press Enter to exit...";
    std::cin.get();

    return success ? 0 : 1;
}
