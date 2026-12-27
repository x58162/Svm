; Split AMD64 SVM instruction wrappers.
; The isolated smoke guest executes only MOV EAX,imm32 followed by VMMCALL.
; VMRUN does not switch the XMM register file, and this payload never uses
; SIMD state. Avoid touching XMM/FPU state in kernel mode: Windows requires
; explicit extended-processor-state management for kernel SIMD use.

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

; VOID SvmVmrunInstructionRaw(ULONG64 GuestVmcbPA, ULONG64 ReservedHostStateVmcbPA)
;
; This wrapper is intentionally limited to the audited leaf-only Guest payload:
; MOV/CMP/store/VMMCALL/HLT. That payload never reads or writes FS/GS/TR/LDTR,
; syscall MSRs, SIMD, or FPU state. Therefore do not execute VMLOAD/VMSAVE here:
; those instructions would replace Windows' live segment/syscall state and
; create an unsafe exception-dispatch window if Guest entry faults.
;
; VMRUN itself uses RAX for the VMCB PA. The processor saves/restores host
; RIP/RSP/RAX through VM_HSAVE_PA. All Windows nonvolatile GPRs are preserved
; by this wrapper. No volatile register is used to carry data across VMRUN.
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
    .endprolog

    mov     rax, rcx
    db      0Fh, 01h, 0DDh       ; CLGI - defer maskable interrupts during entry
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    db      0Fh, 01h, 0DCh       ; STGI - restore host interrupt delivery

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
