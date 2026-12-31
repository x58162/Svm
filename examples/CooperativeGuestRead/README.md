# Cooperative Guest Shadow read

This is the first target-side integration step for the SVM/NPT experiment.
It is deliberately opt-in: the target program calls the helper at a point in
its own logic and uses the returned Guest value. It does not patch or silently
redirect normal C++ loads/stores.

## Include

Add the repository `include` directory to the target project's include paths,
then include:

```cpp
#include "SvmCooperativeClient.h"
```

## Example

For a 32-bit value owned by the calling process:

```cpp
volatile ULONG gameValue = 50;
SVM_COOPERATIVE_READ_RESULT view{};
DWORD error = ERROR_SUCCESS;

if (SvmReadGuestShadowU32(&gameValue, 999, &view, &error))
{
    // Use this value in the caller's own calculation/render/update logic.
    const ULONG valueForThisOperation = view.GuestShadowValue;

    // The source value remains unchanged in Host memory.
    // view.HostOriginalValue == 50
    // valueForThisOperation == 999
}
else
{
    // Handle error; do not silently substitute a fabricated value.
}
```

## Current limitations

- x64 user-mode target build is expected.
- The selected source must be a readable, aligned 4-byte value in the
  calling process and must remain stable during the synchronous request.
- The helper currently starts a bounded one-shot Guest request per call.
  It is a correctness/participation proof, not a per-frame performance path.
- The driver must be built with its experimental VMRUN path enabled and its
  existing preflight checks must pass.
- The helper records the calling target thread ID, CPU group/number before
  and after the synchronous request, and elapsed QPC ticks. This identifies
  which cooperative caller submitted the request; it does not claim that the
  whole Windows thread was transferred into Guest execution.
- This API changes only the value explicitly returned to the caller. Other
  code that directly reads `gameValue` continues to see the Host original.
- No ordinary Windows thread is transparently transferred into Guest execution.

## Build the sample

From an x64 Native Tools Command Prompt for Visual Studio, at the repository
root:

```bat
cl /nologo /std:c++17 /EHsc /W4 examples\\CooperativeGuestRead\\CooperativeGuestRead.cpp /Fe:examples\\CooperativeGuestRead\\CooperativeGuestRead.exe
```

Run it while the SVM driver is loaded and its experimental VMRUN path is enabled.

## Expected observation

With `gameValue == 50` and a requested Shadow value of `999`:

- `view.HostOriginalValue` is `50`
- `view.GuestShadowValue` is `999`
- `gameValue` remains `50`

This is the next measurable integration milestone before considering a
separate, bounded persistent cooperative workload.
