; AMD64 SVM instruction wrappers.
; The isolated Guest payload uses integer MOV/CMP/store/VMMCALL/HLT only.
; It does not use SIMD/FPU or VMLOAD-managed segment/syscall state. Avoid
; touching XMM/FPU state in kernel mode without Windows extended-state APIs.

.code
PUBLIC SvmWriteCr2Raw
PUBLIC SvmVmsaveRaw
PUBLIC SvmVmloadRaw
PUBLIC SvmVmrunInstructionRaw
PUBLIC SvmStgiRaw

SvmStgiRaw PROC
    db      0Fh, 01h, 0DCh       ; STGI - restore Global Interrupt Flag
    ret
SvmStgiRaw ENDP

SvmWriteCr2Raw PROC
    mov     cr2, rcx
    ret
SvmWriteCr2Raw ENDP

SvmVmsaveRaw PROC
    mov     rax, rcx
    db      0Fh, 01h, 0DBh       ; VMSAVE RAX
    ret
SvmVmsaveRaw ENDP

SvmVmloadRaw PROC
    mov     rax, rcx
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX
    ret
SvmVmloadRaw ENDP

; VOID SvmVmrunInstructionRaw(ULONG64 GuestVmcbPA, ULONG64 HostCr2,
;                                  ULONG64 HostStateVmcbPA)
;
; Save the Windows host's VMLOAD-managed state before VMRUN and restore it
; immediately after VMEXIT. The Guest payload uses integer MOV/CMP/store/
; VMMCALL/HLT only and never touches SIMD/FPU state.
;
; VMRUN does not save/restore host CR2. Restore CR2 and VMLOAD-managed host
; state before STGI can deliver a pending host interrupt. Preserve Windows
; nonvolatile GPRs and keep all transition arguments on the host stack.
SvmVmrunInstructionRaw PROC FRAME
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
    sub     rsp, 16
    .allocstack 16
    .endprolog

    mov     qword ptr [rsp], rdx ; host CR2 snapshot
    mov     qword ptr [rsp+8], r8 ; host VMLOAD state VMCB PA
    db      0Fh, 01h, 0DDh       ; CLGI - close interrupt window before host save
    mov     rax, qword ptr [rsp+8]
    db      0Fh, 01h, 0DBh       ; VMSAVE RAX - preserve host FS/GS/TR/MSRs
    mov     rax, rcx             ; Guest VMCB physical address
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    mov     rax, qword ptr [rsp+8]
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX - restore host FS/GS/TR/MSRs
    mov     rax, qword ptr [rsp]
    mov     cr2, rax             ; restore host CR2 before pending interrupts
    db      0Fh, 01h, 0DCh       ; STGI - restore host interrupt delivery

    add     rsp, 16
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbp
    pop     rbx
    ret
SvmVmrunInstructionRaw ENDP

END
