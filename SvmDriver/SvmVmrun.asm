; AMD64 raw SVM entry primitive.
; Windows x64 ABI: RCX = Guest VMCB PA, RDX = Host State VMCB PA.
;
; This routine preserves all Windows x64 nonvolatile GPRs and emits unwind
; metadata. The unwind metadata matters because the caller surrounds VMRUN
; with SEH: if the VMRUN instruction raises a host exception (for example,
; #GP due to invalid SVM state), the OS unwinder must be able to restore RSP
; and the nonvolatile registers while unwinding through this frame.
;
; Volatile GPRs may be clobbered, as permitted by the Windows x64 ABI.
; The caller owns EFER.SVME, VM_HSAVE_PA, CPU affinity, IRQL and VMCB setup.
; Host/Guest VMLOAD state is exchanged here; VMRUN still performs the core switch.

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
    sub     rsp, 24
    .allocstack 24
    .endprolog

    ; Keep both physical addresses and host CR2 in nonvolatile stack locals.
    mov     qword ptr [rsp+8], rcx
    mov     qword ptr [rsp+16], rdx
    mov     r10, cr2
    mov     qword ptr [rsp], r10

    ; Save the host's additional state (FS/GS/TR/LDTR and selected MSRs),
    ; then load the corresponding guest state before VMRUN.
    mov     rax, qword ptr [rsp+16]
    db      0Fh, 01h, 0DBh       ; VMSAVE RAX (Host State VMCB)
    mov     rax, qword ptr [rsp+8]
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX (Guest VMCB)

    ; VMRUN takes the guest VMCB physical address in RAX.
    mov     rax, qword ptr [rsp+8]
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    ; On VMEXIT, capture the guest's additional state, then restore the host's.
    mov     rax, qword ptr [rsp+8]
    db      0Fh, 01h, 0DBh       ; VMSAVE RAX (Guest VMCB)
    mov     rax, qword ptr [rsp+16]
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX (Host State VMCB)

    ; Restore host CR2 before returning to C++.
    mov     r10, qword ptr [rsp]
    mov     cr2, r10
    add     rsp, 24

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
