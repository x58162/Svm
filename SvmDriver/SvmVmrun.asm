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

; VOID SvmVmrunInstructionRaw(ULONG64 GuestVmcbPA, ULONG64 HostStateVmcbPA)
; Save host VMLOAD/VMSAVE-managed state, load Guest state, enter the Guest,
; then restore the host's additional state before returning to Windows.
; The current smoke payload does not use SIMD/FPU state.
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

    mov     r10, rcx            ; Guest VMCB physical address
    mov     r11, rdx            ; Host additional-state save VMCB physical address
    db      0Fh, 01h, 0DDh       ; CLGI - block maskable interrupts across transition

    mov     rax, r11
    db      0Fh, 01h, 0DBh       ; VMSAVE RAX - save host FS/GS/TR/LDTR + syscall state

    mov     rax, r10
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX - load Guest FS/GS/TR/LDTR + syscall state

    mov     rax, r10
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    mov     rax, r11
    db      0Fh, 01h, 0DAh       ; VMLOAD RAX - restore host additional state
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
