; Split AMD64 SVM instruction wrappers.
; C++ tracks transition state and restores host VMLOAD state on exceptions.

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

SvmVmrunInstructionRaw PROC
    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    ret
SvmVmrunInstructionRaw ENDP

END
