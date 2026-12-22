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


## Driver-side NPT page-table preparation

The x64 WDM driver now contains `SvmDriver/SvmNpt.h` and
`SvmDriver/SvmNpt.cpp`. During the existing per-processor preparation path,
it allocates four physically contiguous, 4-KiB-aligned paging-structure pages
(PML4, PDPT, PD, PT) plus one 4-KiB backing page. It writes one 4-KiB leaf
mapping for the test GPA `0x12345000`, validates every table link and physical
address, and checks the leaf write-permission bit.

The NPT pages are owned by each processor context and released by the existing
context cleanup path. The driver project and filter files include the new
source/header so Visual Studio compiles them as part of `SvmDriver`.

**Safety/status boundary:** this is real kernel allocation and construction of
an NPT-shaped four-level table, but it is still a preparation/verification
stage. The root is not written to `VMCB.Control.NestedCr3`, nested paging is
not enabled in `NestedControl`, EFER.SVME and VM_HSAVE_PA are not changed,
and VMRUN is not executed. The test GPA is a lab value; this table is not an
active translation context for Windows or another running process. It is not
a complete host/guest memory map.


## Guest-state diagnostic capture

The driver now includes `SvmGuestState.h/.cpp`. During per-processor
preparation it pins the current thread to the target logical processor and
captures a diagnostic execution snapshot using `RtlCaptureContext` and the
CR0/CR2/CR3/CR4, EFER, and RFLAGS intrinsics. It reports RIP/RSP/RAX and the
current segment selectors, then checks protected mode, paging, PAE, EFER.LMA,
the mandatory RFLAGS bit, and 48-bit canonical RIP/RSP.

This is deliberately **not** a runnable guest-state initializer. The captured
RIP/RSP and CR3 belong to the currently running Windows kernel context. They
are not copied into `VMCB.StateSave`, because the current one-page test NPT
does not map the corresponding guest code, stack, page tables, or segment
descriptor state. No host state is repurposed as guest state, and VMRUN remains
disabled. The next stage must create a dedicated guest address space, map its
code and stack through NPT, build valid segment/table state, and only then
prepare a VMCB guest frame.


## Guest State VMCB template

The driver now populates a deliberately non-runnable long-mode Guest State
template in each allocated VMCB. It uses the dedicated synthetic Guest CR3,
Guest code GVA as RIP, Guest stack GVA as RSP, ring-0 flat CS/SS cache
templates, and candidate CR0/CR4/EFER/RFLAGS values. The template is checked
for basic consistency and logs the selected values.

This is **not** a runnable Guest State. At the point this template is populated,
GDT/TSS/IDT construction has not yet run. Later preparation stages build those
tables and minimal CPL0 exception stubs, but no host/guest transition or hardware
exception-delivery path has been tested. The
template does not enable EFER.SVME, write VM_HSAVE_PA, connect NestedCr3,
enable NestedPaging, or execute VMRUN. Do not interpret template PASS as
hardware guest-entry validation.

## Guest memory and Guest CR3 preparation

The driver now allocates per-processor backing pages for a dedicated guest page-table
model, plus separate code, stack, and IDT pages. It builds PML4/PDPT/PD/PT entries with
a read-only executable code mapping and a writable, non-executable stack mapping.
A software walk validates the two GVA-to-synthetic-GPA translations and records
the host physical addresses of the backing pages.

The driver now performs a software four-level NPT walk for each of the seven
installed Guest GPA mappings. Each resolved HPA page and effective permission
set is compared with the expected host backing page. This is table validation
only; nested paging is not activated in hardware.

The driver now builds the NPT branch around each processor's Guest GPA region
and installs seven leaf mappings: Guest PML4, PDPT, PD, PT, code, stack, and
IDT GPA pages to their corresponding host physical backing pages. `SvmNptMapPage`
validates that each mapping belongs to the one 2-MiB region represented by the
current NPT branch and verifies the installed leaf address and permission bits.

**Important boundary:** this is a validated GPA-to-HPA mapping preparation step,
not an active hardware NPT context. The NPT root is not written to
`VMCB.Control.NestedCr3`, nested paging is not enabled in `NestedControl`,
EFER.SVME and VM_HSAVE_PA are not changed, and VMRUN is not executed. Guest CR3
remains model data and is not copied to `VMCB.StateSave`; the code bytes are
placeholders and no runnable guest frame or complete guest transition exists.


## Guest GDT and TSS preparation (non-runnable stage)

- Added `SvmGuestTables.h/.cpp` to build a five-entry Guest GDT: null, ring-0
  long-mode code, ring-0 data, and a two-slot 64-bit busy TSS descriptor.
- The GDT is placed in the unused tail of the existing read-only Guest code page.
  The 64-bit TSS is placed in the unused tail of the existing writable/NX Guest
  stack page, so both remain covered by the existing Guest page-table and NPT
  mappings without allocating additional pages.
- VMCB GDTR and TR cache fields are populated and checked. TSS.RSP0 points to
  the top of the current Guest stack; no IST handlers or I/O bitmap are installed.
- IDTR remains unset. This stage does not provide interrupt/exception handlers,
  does not enable EFER.SVME, does not program VM_HSAVE_PA, and never executes VMRUN.


## Guest IDT and exception-stub preparation (non-runnable stage)

- Added `SvmGuestIdt.h/.cpp` and a dedicated, page-aligned 4-KiB Guest IDT
  backing page at Guest GVA `0x402000`. The IDT contains 256 16-byte
  interrupt-gate descriptors (selector `0x08`, IST 0, attributes `0x8E`).
- Added a corresponding Guest PTE and NPT GPA-to-HPA mapping. The IDT page is
  read-only and NX; the existing code page contains the small executable stubs.
- Each vector has a stub that normalizes the CPU error-code/no-error-code stack
  shape, then branches to a shared CPL0 epilogue that removes the two synthetic
  words and executes IRETQ. The VMCB IDTR base and limit are populated and
  checked.
- These are minimal structural demonstration stubs only: they do not save
  general-purpose registers, dispatch exception semantics, support privilege
  transitions, or implement a production interrupt controller. No exception or
  interrupt has been delivered to this code in hardware.
- EFER.SVME remains disabled, VM_HSAVE_PA is not programmed, NestedPaging is
  not activated, and VMRUN is not executed.

## Final Guest State consistency gate (software-only)

After Guest Memory/NPT mappings and the Guest GDT/TSS/IDT have been built,
the driver now runs a final consistency check against the assembled VMCB
State Save Area. It checks the selected CR0/CR4/EFER bits, page-aligned Guest
CR3, canonical Guest RIP/RSP, CPL and CS/SS selectors/cache attributes, plus
the populated GDTR/TR/IDTR bases and limits. It also requires the Guest Memory
and NPT preparation contexts to report verified.

A PASS means these in-memory structures agree with the lab's current constants.
It does **not** establish that AMD hardware will accept the VMCB on VMRUN,
that the exception stubs have executed, or that a complete host/guest
transition exists. In particular, EFER state semantics and all remaining
architectural VMRUN preconditions still require independent validation before
any VM entry experiment. EFER.SVME remains disabled, VM_HSAVE_PA is not
programmed, NestedPaging is not activated, and VMRUN remains prohibited.
