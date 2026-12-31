#include <Windows.h>
#include <cstdio>
#include <cwchar>
#include "../../include/SvmCooperativeClient.h"

int wmain()
{
    // Stand-in for a 4-byte value owned and read by this process.
    volatile ULONG targetValue = 50;

    SVM_COOPERATIVE_READ_RESULT view{};
    DWORD error = ERROR_SUCCESS;
    if (!SvmReadGuestShadowU32(
            &targetValue, 999, &view, &error))
    {
        std::fwprintf(stderr,
            L"SvmReadGuestShadowU32 failed: Win32=%lu\n", error);
        return 1;
    }

    std::wprintf(
        L"PID=%lu CallerTID=%lu CPU=G%u:N%u->G%u:N%u QPCticks=%llu "
        L"HostOriginal=%lu GuestShadow=%lu LocalValue=%lu\n",
        view.ProcessId,
        view.CallerThreadId,
        view.StartProcessorGroup,
        static_cast<unsigned>(view.StartProcessorNumber),
        view.EndProcessorGroup,
        static_cast<unsigned>(view.EndProcessorNumber),
        static_cast<unsigned long long>(view.ElapsedQpcTicks),
        view.HostOriginalValue,
        view.GuestShadowValue,
        targetValue);

    // The target explicitly consumes the Guest value for this operation.
    const ULONG valueUsedByThisOperation = view.GuestShadowValue;
    std::wprintf(L"ValueUsedByThisOperation=%lu\n",
        valueUsedByThisOperation);

    return (view.HostOriginalValue == 50 &&
            view.GuestShadowValue == 999 &&
            targetValue == 50 &&
            valueUsedByThisOperation == 999) ? 0 : 2;
}
