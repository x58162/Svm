; AMD64 raw SVM entry primitive.
; Deliberately not called by DriverEntry or any IOCTL in this stage.
; Caller must first establish EFER.SVME and VM_HSAVE_PA on the current CPU,
; and must provide a fully validated VMCB physical address.
;
; Windows x64 ABI: RCX = physical address of a 4-KiB-aligned VMCB.
; VMRUN encoding is emitted as bytes for ML64 compatibility.

.code
PUBLIC SvmVmrunRaw

SvmVmrunRaw PROC
    mov     rax, rcx
    db      0Fh, 01h, 0D8h       ; VMRUN RAX
    ret
SvmVmrunRaw ENDP

END
