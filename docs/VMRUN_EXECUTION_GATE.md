# VMRUN execution gate — current branch audit

Branch: `feature/npt-translation-lab`

## Current state

The driver prepares VMCB, HSAVE, IOPM/MSRPM, guest page tables, NPT, guest code/stack, GDT/TSS and IDT. The guest payload is staged as:

```asm
mov eax, 0x314D5653 ; "SVM1"
vmmcall
hlt
jmp $
```

This is preparation only. The current device-control dispatcher exposes GET_STATUS, ALLOCATE_VMCB and FREE_VMCB. There is no VMRUN IOCTL and no call site for `SvmVmrunRaw`.

## Why the raw instruction must not be wired directly

A valid execution path must be a per-processor transaction, not a generic IOCTL call:

1. Pin the calling thread to the exact target logical processor and verify the processor number after affinity is applied.
2. Verify SVM is actually available to this guest. CPUID.SVM and VM_CR.SVMDIS alone do not prove that VMware permits nested SVM execution.
3. Save the exact CPU's original EFER and VM_HSAVE_PA; establish EFER.SVME and VM_HSAVE_PA for the allocated HSAVE page on that same CPU.
4. Enter a dedicated assembly transition routine with a complete Windows x64 host-register/stack preservation contract.
5. Execute VMRUN only with the VMCB and all Guest/NPT mappings validated for the exact CPU.
6. On VMEXIT, restore the original MSRs on the same CPU before returning to ordinary Windows code.
7. Validate ExitCode, ExitInfo, guest RAX signature and the guest RIP/NextRIP transition; reject every exit other than the expected VMMCALL.
8. Restore affinity and release resources only after the CPU is no longer using them.

## Current blockers

- `SvmVmrunRaw` currently accepts only the VMCB physical address. It does not program or restore EFER.SVME or VM_HSAVE_PA.
- It is not connected to any dispatcher path.
- The current code records MSR values but deliberately does not write them.
- The current software validation is not a hardware VMRUN-validity proof.
- Nested SVM execution inside the active VMware guest has not been demonstrated.
- There is no tested, complete host/guest transition and VMEXIT recovery path.

## Required acceptance evidence

Do not report VMRUN as executed until a single-CPU run produces all of the following in one trace:

- target CPU affinity verified;
- original and temporary EFER / VM_HSAVE_PA recorded;
- VMRUN entered and returned;
- VMCB ExitCode equals VMMCALL (0x81);
- Guest RAX equals 0x314D5653;
- NextRip is valid and advances beyond the VMMCALL;
- original MSRs restored;
- host returns to the IOCTL caller without bugcheck.

A preflight failure must return before the VMRUN instruction. A hardware exception or invalid VMCB is not guaranteed to be recoverable by ordinary `__try/__except`; therefore, the execution path must remain disabled until nested-SVM support and the transition protocol are verified in a disposable VM snapshot.

## Status

**VMRUN NOT EXECUTED.** This document records the concrete boundary between the existing preparation code and the missing hardware-entry implementation. It does not claim a successful build or hardware test.
