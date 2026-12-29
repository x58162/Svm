#pragma once

// Cooperative, opt-in user-mode bridge for a target program's own logic.
// This does NOT redirect ordinary loads/stores. The caller explicitly asks
// the SVM driver to evaluate the selected 32-bit value through its Guest
// Shadow mapping and then consumes the returned value.

#include <Windows.h>
#include <cstdint>
#include "..\\include\\SvmShared.h"

struct SVM_COOPERATIVE_READ_RESULT
{
    ULONG ProcessId;
    ULONG HostOriginalValue;
    ULONG GuestShadowValue;
};

inline bool SvmReadGuestShadowU32(
    const volatile ULONG* source,
    ULONG replacementValue,
    SVM_COOPERATIVE_READ_RESULT* result,
    DWORD* win32Error = nullptr)
{
    if (win32Error)
        *win32Error = ERROR_SUCCESS;
    if (!source || !result)
    {
        if (win32Error)
            *win32Error = ERROR_INVALID_PARAMETER;
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }

    // Read the caller-owned value before asking the driver to snapshot it.
    const ULONG expectedValue = *source;
    const DWORD processId = GetCurrentProcessId();

    HANDLE device = CreateFileW(
        SVM_USER_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (device == INVALID_HANDLE_VALUE)
    {
        if (win32Error)
            *win32Error = GetLastError();
        return false;
    }

    DWORD bytesReturned = 0;
    SVM_STATUS status{};
    bool allocatedHere = false;
    bool ok = DeviceIoControl(
        device, IOCTL_SVM_GET_STATUS,
        nullptr, 0, &status, sizeof(status), &bytesReturned, nullptr) != FALSE;

    if (!ok)
        goto Cleanup;

    if ((status.Flags & SVM_FLAG_VMCB_ALLOCATED) == 0)
    {
        ok = DeviceIoControl(
            device, IOCTL_SVM_ALLOCATE_VMCB,
            nullptr, 0, &status, sizeof(status), &bytesReturned, nullptr) != FALSE;
        if (!ok)
            goto Cleanup;
        allocatedHere = true;
    }

    {
        SVM_PROCESS_VALUE_REQUEST request{};
        request.ProcessId = processId;
        request.Address = static_cast<ULONG64>(
            reinterpret_cast<std::uintptr_t>(source));
        request.ExpectedValue = expectedValue;
        request.ReplacementValue = replacementValue;

        SVM_STATUS output{};
        ok = DeviceIoControl(
            device, IOCTL_SVM_RUN_PROCESS_VALUE,
            &request, sizeof(request),
            &output, sizeof(output), &bytesReturned, nullptr) != FALSE;

        if (ok)
        {
            ok = output.NptTestPassed != 0 &&
                output.GuestReadValue == expectedValue &&
                output.ShadowWriteValue == replacementValue &&
                output.OriginalValue == expectedValue;
            if (!ok)
                SetLastError(ERROR_INVALID_DATA);
            else
            {
                result->ProcessId = processId;
                result->HostOriginalValue = output.OriginalValue;
                result->GuestShadowValue = output.ShadowWriteValue;
            }
        }
    }

Cleanup:
    {
        const DWORD operationError = ok ? ERROR_SUCCESS : GetLastError();
        if (allocatedHere)
        {
            SVM_STATUS ignored{};
            DeviceIoControl(
                device, IOCTL_SVM_FREE_VMCB,
                nullptr, 0, &ignored, sizeof(ignored), &bytesReturned, nullptr);
        }
        CloseHandle(device);
        if (win32Error)
            *win32Error = operationError;
        if (!ok)
            SetLastError(operationError);
    }
    return ok;
}
