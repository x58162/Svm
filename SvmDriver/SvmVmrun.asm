; AMD64 raw SVM entry primitive.
; Windows x64 ABI: RCX = physical address of a 4-KiB-aligned VMCB.
;
; This routine preserves all Windows x64 nonvolatile GPRs and emits unwind
; metadata. The unwind metadata matters because the caller surrounds VMRUN
; with SEH: if the VMRUN instruction raises a host exception (for example,
; #GP due to invalid SVM state), the OS unwinder must be able to restore RSP
; and the nonvolatile registers while unwinding through this frame.
;
; Volatile GPRs may be clobbered, as permitted by the Windows x64 ABI.
; The caller owns EFER.SVME, VM_HSAVE_PA, CPU affinity, IRQL and VMCB setup.

.code
PUBLIC SvmVmrunRaw

SvmVmrunRaw PROC FRAME
    push    rbx
    .pushreg rbx
    push    rbp
    .pushreg rbp
    push    rsi
    .pushreg rsi
    push    rdi
    .pushreg rdi
    push    r12
    .pushreg r12
    push    r13
    .pushreg r13
    push    r14
    .pushreg r14
    push    r15
    .pushreg r15
    sub     rsp, 8
    .allocstack 8
    .endprolog

    ; VMRUN does not save/restore host CR2. Preserve it in the host stack
    ; because the guest VMCB supplies its own CR2 value.
    mov     r10, cr2
    mov     qword ptr [rsp], r10

    ; VMRUN takes the physical VMCB address in RAX.
    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    ; Restore host CR2 immediately after VMEXIT, before touching other state.
    mov     r10, qword ptr [rsp]
    mov     cr2, r10
    add     rsp, 8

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
