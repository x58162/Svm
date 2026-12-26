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

; VOID SvmVmrunInstructionRaw(ULONG64 VmcbPhysicalAddress)
; Preserve the Windows x64 nonvolatile GPRs. The current smoke guest only
; changes EAX before VMMCALL; no SIMD instructions are present in its payload.
; VMRUN's implicit operand is RAX and the host RAX is restored on VMEXIT.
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
    db      0Fh, 01h, 0DDh       ; CLGI - block interrupts across host/guest transition
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    db      0Fh, 01h, 0DCh       ; STGI - VMEXIT clears GIF; restore host interrupt delivery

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
