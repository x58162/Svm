; AMD64 raw SVM entry primitive.
; Invoked only by the explicit IOCTL_SVM_RUN_VMRUN smoke-test path. The
; caller establishes EFER.SVME and VM_HSAVE_PA on this exact processor and
; supplies the validated VMCB plus the Host/Guest recovery protocol.
;
; Windows x64 ABI: RCX = physical address of a 4-KiB-aligned VMCB.
;
; Preserve every general-purpose register across the Guest interval. SVM
; saves the architectural Host control state in the HSAVE page, but software
; must not assume that arbitrary Guest code leaves Host GPRs untouched.
; This routine deliberately does not enable SVME, write HSAVE, change IRQL,
; mask interrupts, or interpret the VMEXIT reason.

.code
PUBLIC SvmVmrunRaw

SvmVmrunRaw PROC
    ; Save caller GPR state before using RAX for the VMCB physical address.
    push    rax
    push    rcx
    push    rdx
    push    rbx
    push    rbp
    push    rsi
    push    rdi
    push    r8
    push    r9
    push    r10
    push    r11
    push    r12
    push    r13
    push    r14
    push    r15

    ; RCX remains the first-argument VMCB physical address.
    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    ; Restore in strict reverse order. No calls are made while the stack
    ; contains this save frame, so the Windows x64 shadow-space ABI is intact.
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     r11
    pop     r10
    pop     r9
    pop     r8
    pop     rdi
    pop     rsi
    pop     rbp
    pop     rbx
    pop     rdx
    pop     rcx
    pop     rax
    ret
SvmVmrunRaw ENDP

END
