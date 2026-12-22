#include "SvmGuestIdt.h"

static BOOLEAN
SvmGuestVectorHasErrorCode(_In_ ULONG Vector)
{
    // Architectural exceptions that push an error code in 64-bit mode.
    switch (Vector)
    {
    case 8:  // #DF
    case 10: // #TS
    case 11: // #NP
    case 12: // #SS
    case 13: // #GP
    case 14: // #PF
    case 17: // #AC
    case 21: // #CP
    case 29: // #VC
    case 30: // #SX
        return TRUE;
    default:
        return FALSE;
    }
}

static VOID
SvmGuestWriteGate(
    _Out_ PSVM_GUEST_IDT_GATE64 Gate,
    _In_ ULONG64 HandlerGva
    )
{
    Gate->OffsetLow = (USHORT)(HandlerGva & 0xFFFF);
    Gate->Selector = 0x08;
    Gate->Ist = 0;
    Gate->Attributes = 0x8E; // Present, DPL0, 64-bit interrupt gate
    Gate->OffsetMiddle = (USHORT)((HandlerGva >> 16) & 0xFFFF);
    Gate->OffsetHigh = (ULONG)(HandlerGva >> 32);
    Gate->Reserved = 0;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
SvmGuestIdtBuildAndVerify(
    _Inout_ PSVM_GUEST_MEMORY_CONTEXT GuestMemory,
    _Inout_ PSVM_VMCB Vmcb
    )
{
    if (GuestMemory == nullptr || Vmcb == nullptr ||
        !GuestMemory->Verified || GuestMemory->CodePage == nullptr ||
        GuestMemory->IdtPage == nullptr)
        return STATUS_INVALID_PARAMETER;

    PAGED_CODE();

    PSVM_GUEST_IDT_GATE64 idt =
        static_cast<PSVM_GUEST_IDT_GATE64>(GuestMemory->IdtPage);
    PUCHAR code = static_cast<PUCHAR>(GuestMemory->CodePage);
    RtlZeroMemory(idt, SVM_GUEST_PAGE_SIZE);

    // Each vector gets a tiny entry stub. For vectors without a CPU-pushed
    // error code, push a synthetic zero first. Every stub then pushes its
    // vector number and branches to a shared epilogue.
    ULONG cursor = (ULONG)SVM_GUEST_EXCEPTION_STUB_BASE;
    ULONG stubBytes = 0;
    ULONG64 firstHandler = 0;
    ULONG64 lastHandler = 0;

    for (ULONG vector = 0; vector < SVM_GUEST_IDT_ENTRY_COUNT; ++vector)
    {
        const ULONG stubOffset = cursor;
        const ULONG64 handlerGva = GuestMemory->GuestCodeGva + stubOffset;
        if (vector == 0)
            firstHandler = handlerGva;
        lastHandler = handlerGva;

        SvmGuestWriteGate(&idt[vector], handlerGva);

        if (!SvmGuestVectorHasErrorCode(vector))
        {
            code[cursor++] = 0x6A; // push imm8 0
            code[cursor++] = 0x00;
        }

        if (vector < 0x80)
        {
            code[cursor++] = 0x6A; // push imm8 vector
            code[cursor++] = (UCHAR)vector;
        }
        else
        {
            code[cursor++] = 0x68; // push imm32 vector
            *reinterpret_cast<ULONG32*>(code + cursor) = vector;
            cursor += sizeof(ULONG32);
        }

        code[cursor++] = 0xE9; // jmp rel32 to shared epilogue
        const ULONG displacementOffset = cursor;
        cursor += sizeof(LONG32);
        stubBytes += cursor - stubOffset;
        UNREFERENCED_PARAMETER(displacementOffset);
    }

    const ULONG commonHandlerOffset = cursor;
    for (ULONG vector = 0; vector < SVM_GUEST_IDT_ENTRY_COUNT; ++vector)
    {
        // Rewalk each stub to patch its rel32 branch. Stub sizes are derived
        // from the vector's error-code shape and push-immediate encoding.
        UNREFERENCED_PARAMETER(vector);
    }

    // Reconstruct and patch branches in a second deterministic pass.
    cursor = (ULONG)SVM_GUEST_EXCEPTION_STUB_BASE;
    for (ULONG vector = 0; vector < SVM_GUEST_IDT_ENTRY_COUNT; ++vector)
    {
        if (!SvmGuestVectorHasErrorCode(vector))
            cursor += 2;
        cursor += (vector < 0x80) ? 2 : 5;
        const ULONG displacementOffset = cursor + 1;
        const LONG32 displacement =
            (LONG32)commonHandlerOffset - (LONG32)(displacementOffset + sizeof(LONG32));
        *reinterpret_cast<LONG32*>(code + displacementOffset) = displacement;
        cursor = displacementOffset + sizeof(LONG32);
    }

    // Normalize the two pushed words and return from the interrupt/exception.
    // This is a minimal CPL0-only demonstration stub, not a production handler:
    // it does not save registers, dispatch vectors, or support privilege changes.
    const UCHAR epilogue[] = { 0x48, 0x83, 0xC4, 0x10, 0x48, 0xCF }; // add rsp,16; iretq
    RtlCopyMemory(code + commonHandlerOffset, epilogue, sizeof(epilogue));
    cursor = commonHandlerOffset + sizeof(epilogue);

    if (cursor > SVM_GUEST_PAGE_SIZE)
        return STATUS_BUFFER_OVERFLOW;

    ULONG validCount = 0;
    for (ULONG vector = 0; vector < SVM_GUEST_IDT_ENTRY_COUNT; ++vector)
    {
        const SVM_GUEST_IDT_GATE64* gate = &idt[vector];
        const ULONG64 target =
            (ULONG64)gate->OffsetLow |
            ((ULONG64)gate->OffsetMiddle << 16) |
            ((ULONG64)gate->OffsetHigh << 32);
        const BOOLEAN valid =
            gate->Selector == 0x08 &&
            gate->Ist == 0 &&
            gate->Attributes == 0x8E &&
            gate->Reserved == 0 &&
            target >= GuestMemory->GuestCodeGva + SVM_GUEST_EXCEPTION_STUB_BASE &&
            target < GuestMemory->GuestCodeGva + commonHandlerOffset;
        if (valid)
            ++validCount;
    }

    Vmcb->StateSave.Idtr.Selector = 0;
    Vmcb->StateSave.Idtr.Attributes = 0;
    Vmcb->StateSave.Idtr.Limit = SVM_GUEST_IDT_LIMIT;
    Vmcb->StateSave.Idtr.Base = GuestMemory->GuestIdtGva;

    if (validCount != SVM_GUEST_IDT_ENTRY_COUNT ||
        Vmcb->StateSave.Idtr.Base != SVM_GUEST_IDT_GVA ||
        Vmcb->StateSave.Idtr.Limit != SVM_GUEST_IDT_LIMIT ||
        commonHandlerOffset + sizeof(epilogue) > SVM_GUEST_PAGE_SIZE)
    {
        RtlZeroMemory(idt, SVM_GUEST_PAGE_SIZE);
        Vmcb->StateSave.Idtr = {};
        return STATUS_DATA_ERROR;
    }

    DbgPrint("[SVM][IDT] 256 x 16-byte interrupt gates built: GVA=0x%llX limit=0x%X selector=0x08 attr=0x8E PASS\n",
        (unsigned long long)GuestMemory->GuestIdtGva,
        Vmcb->StateSave.Idtr.Limit);
    DbgPrint("[SVM][IDT] Exception stubs: first=0x%llX last=0x%llX common=0x%llX bytes=0x%X PASS\n",
        (unsigned long long)firstHandler,
        (unsigned long long)lastHandler,
        (unsigned long long)(GuestMemory->GuestCodeGva + commonHandlerOffset),
        cursor - SVM_GUEST_EXCEPTION_STUB_BASE);
    DbgPrint("[SVM][IDT] CPL0-only minimal IRETQ stub; no hardware delivery test; VMRUN prohibited\n");
    return STATUS_SUCCESS;
}
