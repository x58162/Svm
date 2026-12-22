# SVM Learning Lab

Windows x64 AMD SVM learning project.

## Repository layout

- `include/SvmShared.h`: shared R3/R0 IOCTL definitions and CPU/VMCB status.
- `SvmDriver/Source.cpp`: kernel driver, per-processor SVM diagnostic, and IOCTL dispatch.
- `SvmDriver/SvmVmcb.h`: opaque, page-aligned 4 KB VMCB allocation type.
- `SvmDriver/SvmVmcb.cpp`: contiguous VMCB page allocation and release.
- `SvmCommunicator/main.cpp`: user-mode DeviceIoControl test client.

## Current scope

This stage preserves the existing all-processor SVM preflight diagnostic and adds
R3-to-R0 status, VMCB allocate, and VMCB free requests. It allocates/releases one
4 KB physically contiguous, 4 KB-aligned memory page.

It does **not** enable EFER.SVME, write VM_HSAVE_PA, execute VMRUN, or implement
a hypervisor. The VMCB page is currently opaque; architectural fields are not
yet used by the driver.

## Visual Studio integration

1. Add `SvmDriver/Source.cpp`, `SvmDriver/SvmVmcb.cpp`, and
   `SvmDriver/SvmVmcb.h` to the existing x64 WDK driver project.
2. Add the repository's `include` directory to the driver's Additional Include
   Directories so `#include "SvmShared.h"` resolves.
3. Add `SvmCommunicator/main.cpp` to the x64 Console Application.
4. Add the same repository `include` directory to the console project's
   Additional Include Directories.
5. Build both projects as x64.

The driver creates `\\.\SvmDriver`. The communicator retrieves the
per-processor diagnostic, allocates one VMCB page, verifies the allocation,
frees it, and retrieves the final status.

## Test-environment note

Use only an isolated test VM with an appropriately test-signed driver. Configure
a restrictive device ACL before using this sample outside a disposable lab.
The sample does not expose kernel virtual or physical addresses to user mode.

## Syncing the latest repository changes in Visual Studio

If Visual Studio does not show a newly committed change:

1. Open **Git > Fetch** to refresh the remote branch information.
2. Open **Git > Pull** to bring the latest commits into the checked-out local branch.
3. Confirm the current branch is `master` (the repository default branch).
4. In **Git Repository**, check that the latest commit message appears in the history.
5. If the project was cloned before the new source files were added, use **Git > Pull** first, then add any newly tracked source files to the appropriate Visual Studio project if they are not already included.

You can also verify from a terminal in the repository directory:

```powershell
git status
git fetch origin
git pull origin master
git log -1 --oneline
```

A successful pull updates the local Git working tree; it does not automatically rebuild the driver or console application. Rebuild the x64 configurations after syncing.

## Offline NPT translation lab

The `NptLab/NptLab.cpp` file is a standalone C++17 console program that
models a four-level, 4-KiB NPT walk using synthetic physical addresses.

It demonstrates:
- extracting the PML4, PDPT, PD, and PT indexes from a GPA;
- walking four page-table levels to obtain a synthetic HPA;
- changing a leaf entry so the same GPA resolves to a different synthetic HPA;
- rejecting a write when the leaf entry is not writable.

This is deliberately an offline teaching model. It does not allocate or access
physical pages, modify a live NPT, enable EFER.SVME, set VM_HSAVE_PA, execute
VMRUN, or act as a hypervisor.

### Build the NPT model

From a Visual Studio Developer Command Prompt:

```bat
cl /std:c++17 /EHsc /W4 NptLab\NptLab.cpp /Fe:NptLab.exe
NptLab.exe
```

Expected key output:

```text
Initial mapping: HPA=0xa000
Model remap: HPA=0xb000
Write-permission test: FAULT (write access denied by NPT entry)
SELF-TEST PASSED
```

The sample intentionally models only 4-KiB leaf mappings. Large-page entries,
hardware TLB invalidation, VMCB.NestedControl/NestedCr3 programming, and
processor lifecycle are not implemented here.
