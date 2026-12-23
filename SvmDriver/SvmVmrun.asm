; AMD64 raw SVM entry primitive.
; This routine is NOT wired into DriverEntry or any IOCTL.
; The caller must establish EFER.SVME and VM_HSAVE_PA on this exact CPU,
; provide a validated VMCB, and own a complete VMEXIT recovery path.
;
; Windows x64 ABI: RCX = physical address of a 4-KiB-aligned VMCB.
; Preserve all Windows x64 nonvolatile GPRs across the guest interval.
; Guest GPR state is intentionally minimal for the current VMMCALL smoke test.

.code
PUBLIC SvmVmrunRaw

SvmVmrunRaw PROC
    push    rbx
    push    rbp
    push    rsi
    push    rdi
    push    r12
    push    r13
    push    r14
    push    r15

    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbp
    pop     rbx
    ret
SvmVmrunRaw ENDP

END
