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

; VOID SvmVmrunInstructionRaw(ULONG64 GuestVmcbPA, ULONG64 HostCr2)
;
; This minimal Guest payload uses integer MOV/CMP/store/VMMCALL/HLT only.
; It never accesses VMLOAD/VMSAVE-managed FS/GS/TR/LDTR or syscall state, nor
; SIMD/FPU state, so the host's additional state remains untouched.
;
; VMRUN does not save/restore CR2. Preserve it on the host stack and restore it
; immediately after VMRUN, before STGI can deliver a pending host interrupt.
; Do not carry volatile GPR values across VMRUN; preserve Windows nonvolatiles.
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
    sub     rsp, 8
    .allocstack 8
    .endprolog

    mov     qword ptr [rsp], rdx ; host CR2 snapshot
    mov     rax, rcx             ; Guest VMCB physical address
    db      0Fh, 01h, 0DDh       ; CLGI - defer maskable interrupts during entry
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    mov     rax, qword ptr [rsp]
    mov     cr2, rax             ; restore host CR2 before pending interrupts
    db      0Fh, 01h, 0DCh       ; STGI - restore host interrupt delivery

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
SvmVmrunInstructionRaw ENDP

END
