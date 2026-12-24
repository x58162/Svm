; Split AMD64 SVM instruction wrappers.
; VMLOAD/VMSAVE manage the additional segment/syscall state; VMRUN itself
; restores only the architectural host state in HSAVE. Guest GPR/XMM values
; are not a Windows x64 call-frame save, so preserve every nonvolatile
; register required by the kernel ABI around the VMRUN instruction.

.code
PUBLIC SvmWriteCr2Raw
PUBLIC SvmVmsaveRaw
PUBLIC SvmVmloadRaw
PUBLIC SvmVmrunInstructionRaw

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
; Windows x64 nonvolatile GPRs: RBX, RBP, RSI, RDI, R12-R15.
; Windows x64 nonvolatile SIMD registers: XMM6-XMM15.
; VMRUN may leave guest register contents in the live register file on
; VMEXIT, so a plain leaf wrapper would violate the caller's ABI.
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

    ; Entry RSP is 8 mod 16. Eight pushes preserve that alignment;
    ; subtracting 0A8h makes RSP 16-byte aligned for MOVDQA.
    sub     rsp, 0A8h
    .allocstack 0A8h
    movdqa  xmmword ptr [rsp+000h], xmm6
    .savexmm128 xmm6, 000h
    movdqa  xmmword ptr [rsp+010h], xmm7
    .savexmm128 xmm7, 010h
    movdqa  xmmword ptr [rsp+020h], xmm8
    .savexmm128 xmm8, 020h
    movdqa  xmmword ptr [rsp+030h], xmm9
    .savexmm128 xmm9, 030h
    movdqa  xmmword ptr [rsp+040h], xmm10
    .savexmm128 xmm10, 040h
    movdqa  xmmword ptr [rsp+050h], xmm11
    .savexmm128 xmm11, 050h
    movdqa  xmmword ptr [rsp+060h], xmm12
    .savexmm128 xmm12, 060h
    movdqa  xmmword ptr [rsp+070h], xmm13
    .savexmm128 xmm13, 070h
    movdqa  xmmword ptr [rsp+080h], xmm14
    .savexmm128 xmm14, 080h
    movdqa  xmmword ptr [rsp+090h], xmm15
    .savexmm128 xmm15, 090h
    .endprolog

    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX

    movdqa  xmm6,  xmmword ptr [rsp+000h]
    movdqa  xmm7,  xmmword ptr [rsp+010h]
    movdqa  xmm8,  xmmword ptr [rsp+020h]
    movdqa  xmm9,  xmmword ptr [rsp+030h]
    movdqa  xmm10, xmmword ptr [rsp+040h]
    movdqa  xmm11, xmmword ptr [rsp+050h]
    movdqa  xmm12, xmmword ptr [rsp+060h]
    movdqa  xmm13, xmmword ptr [rsp+070h]
    movdqa  xmm14, xmmword ptr [rsp+080h]
    movdqa  xmm15, xmmword ptr [rsp+090h]
    add     rsp, 0A8h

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
