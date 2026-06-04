/**
 * @file idt.c
 * @brief Host IDT setup and exception handlers for AMD SVM.
 *
 * Copies the Windows kernel IDT, then overrides vectors 0-20 (except
 * vector 2 NMI and vector 15 reserved) with our SEH-aware handlers.
 * Hardware interrupt vectors (32+) keep their original entries so
 * KeBugCheckEx can still halt the system on a fatal host fault.
 *
 * Overrides preserve the original IST field of each gate so Windows'
 * dedicated stacks for #DF/#MC/etc. remain in effect - without this,
 * a critical fault on a corrupted VMM stack would triple-fault.
 *
 * Exception handlers walk the PE exception directory (RUNTIME_FUNCTION /
 * UNWIND_INFO / SCOPE_TABLE) to find __try/__except blocks. If found,
 * RIP is redirected to the handler (SEH recovery). If not found, the
 * system bugchecks with diagnostic info.
 *
 * NMI is handled by Windows' own IDT entry. Physical NMIs are latched
 * by AMD while GIF=0 (the entire VMEXIT path) and are delivered to the
 * guest naturally on the next VMRUN when the CPU sets GIF=1.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - Exception vectors 0-20:  Vol 2 §9.1 p.254 (interrupt vectors).
 *   - Vectors that push an error code (8, 10-14, 17):
 *     Vol 2 §9.3 p.256.
 *   - IST stack selection:     Vol 2 §8.9 / §9.11.
 *   - GIF / NMI latching:      Vol 2 §15.5.1, §15.17, §15.21.
 *   - IDT-gate format:    Vol 2 §3.7.4 p.79 (interrupt-gate32/64).
 *     The 64-bit gate is what we build (16 bytes per entry).
 */
#include "idt.h"
#include "svm.h"
#include "../../core/hv.h"
#include "../../memory/fwa.h"
#include "../../util/util.h"
#include "../../util/log.h"

#include <ntimage.h>
#include <intrin.h>

/* RUNTIME_FUNCTION is in ntdef/ntimage but may not resolve in all WDK configs */
typedef struct _RUNTIME_FUNCTION_ENTRY {
    UINT32 BeginAddress;
    UINT32 EndAddress;
    UINT32 UnwindInfoAddress;
} RUNTIME_FUNCTION_ENTRY, *PRUNTIME_FUNCTION_ENTRY;

#define HV_BUGCHECK_HOST_EXCEPTION  0x48560001  /* 'HV' + 0001 */

/* Vectors where the CPU pushes an error code. */
static const UINT8 SvmiErrorCodeVectors[] = { 8, 10, 11, 12, 13, 14, 17 };

static
BOOLEAN
SvmiIsErrorCodeVector(
    _In_ UINT8 Vector
    )
{
    UINT32 i;

    for (i = 0; i < sizeof(SvmiErrorCodeVectors); i++)
    {
        if (SvmiErrorCodeVectors[i] == Vector)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * Replace the offset/selector/type of an IDT entry while preserving the
 * IST field. Windows assigns IST stacks for critical vectors (e.g. #DF
 * vector 8 → IST1, #MC vector 18 → IST2). Zeroing the gate would force
 * those vectors onto the current RSP, which during a host VMEXIT handler
 * is our own VMM stack - exactly the stack that may already be corrupt
 * when #DF/#MC fires. Per AMD APM Vol 2 §8.9 / §9.11, IST != 0 directs
 * the CPU to load RSP from TSS.IST[n] before stacking the interrupt
 * frame, which is what we want for these vectors.
 */
static
VOID
SvmiSetIdtEntry(
    _Inout_ PIDT_GATE_64 Entry,
    _In_    UINT64 Handler,
    _In_    UINT16 Selector
    )
{
    UINT8 PreservedIst = Entry->Ist;

    RtlZeroMemory(Entry, sizeof(IDT_GATE_64));

    Entry->OffsetLow  = (UINT16)(Handler & 0xFFFF);
    Entry->OffsetMid  = (UINT16)((Handler >> 16) & 0xFFFF);
    Entry->OffsetHigh = (UINT32)(Handler >> 32);
    Entry->Selector   = Selector;
    Entry->Ist        = PreservedIst;
    Entry->Type       = IDT_TYPE_INTERRUPT_GATE;
    Entry->Dpl        = 0;
    Entry->Present    = 1;
}

/*
 *  SEH exception walker - walks PE exception tables to find handlers.
 *  Walks RUNTIME_FUNCTION → UNWIND_INFO → SCOPE_TABLE to find the
 *  __except block covering the faulting RIP. Returns TRUE if found.
 */
static
BOOLEAN
SvmiSehWalkException(
    _In_    UINT64  FaultRip,
    _Inout_ PUINT64 NewRip
    )
{
    UINT64 ImageBase;
    PIMAGE_DOS_HEADER DosHeader;
    PIMAGE_NT_HEADERS64 NtHeaders;
    PIMAGE_DATA_DIRECTORY ExceptionDir;
    PRUNTIME_FUNCTION_ENTRY Functions;
    UINT32 FunctionCount;
    UINT32 Rva;
    UINT32 i, j;

    ImageBase = (UINT64)g_HvContext.DriverBase;
    if (ImageBase == 0)
        return FALSE;

    Rva = (UINT32)(FaultRip - ImageBase);

    DosHeader = (PIMAGE_DOS_HEADER)ImageBase;
    NtHeaders = (PIMAGE_NT_HEADERS64)(ImageBase + DosHeader->e_lfanew);

    ExceptionDir = &NtHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ExceptionDir->Size == 0)
        return FALSE;

    Functions = (PRUNTIME_FUNCTION_ENTRY)(ImageBase + ExceptionDir->VirtualAddress);
    FunctionCount = ExceptionDir->Size / sizeof(RUNTIME_FUNCTION_ENTRY);

    for (i = 0; i < FunctionCount; i++)
    {
        PRUNTIME_FUNCTION_ENTRY Func;
        PUNWIND_INFO UnwindInfo;
        PSCOPE_TABLE ScopeTable;

        Func = &Functions[i];

        if (Rva < Func->BeginAddress || Rva >= Func->EndAddress)
            continue;

        UnwindInfo = (PUNWIND_INFO)(ImageBase + Func->UnwindInfoAddress);

        if (!(UnwindInfo->Flags & UNW_FLAG_EHANDLER))
            continue;

        /* Scope table follows the unwind codes (padded to even count) + handler RVA (DWORD) */
        ScopeTable = (PSCOPE_TABLE)(
            (UINT64)&UnwindInfo->UnwindCode[
                (UnwindInfo->CountOfCodes + 1) & ~1] + sizeof(UINT32));

        for (j = 0; j < ScopeTable->Count; j++)
        {
            if (Rva >= ScopeTable->ScopeRecords[j].BeginAddress &&
                Rva <  ScopeTable->ScopeRecords[j].EndAddress)
            {
                *NewRip = ImageBase + ScopeTable->ScopeRecords[j].JumpTarget;
                return TRUE;
            }
        }
    }

    return FALSE;
}

NTSTATUS
SvmAllocateHostIdt(
    _Out_ PIDT_GATE_64 *IdtOut
    )
{
    PIDT_GATE_64 Idt;
    DESCRIPTOR_TABLE_REG CurrentIdtr;
    UINT16 CsSel;
    UINT32 i;

    *IdtOut = NULL;

    Idt = (PIDT_GATE_64)FwaAlloc(
                (IDT_ENTRY_COUNT * sizeof(IDT_GATE_64) + PAGE_SIZE - 1) / PAGE_SIZE
                );

    if (Idt == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * Start with a copy of the Windows kernel IDT. This preserves
     * hardware interrupt handlers (vectors 32+) so KeBugCheckEx
     * can still IPI other CPUs on a fatal host fault.
     */
    __sidt(&CurrentIdtr);
    RtlCopyMemory(Idt, (PVOID)CurrentIdtr.Base,
                   IDT_ENTRY_COUNT * sizeof(IDT_GATE_64));

    CsSel = __readcs();

    /*
     * Override vectors 0-20 with our handlers.
     * Vector 15 is reserved - leave it not-present.
     * Vector 2 (NMI) is intentionally left as the original Windows entry:
     *   - We do not set SVM_INTERCEPT_NMI, so a physical NMI is latched
     *     while GIF=0 (the entire host VMEXIT path runs with GIF=0 per
     *     AMD APM Vol 2 §15.5.1 / §15.17) and is delivered into the
     *     guest naturally on the next VMRUN when GIF→1.
     *   - If an NMI ever does reach the host IDT (e.g. during init
     *     before SVM is armed, or after a future STGI in host code),
     *     Windows' own KiNmiInterrupt handler using its IST stack is
     *     the safest place for it to land. Injecting it back into the
     *     guest via EVENTINJ TYPE=2 from a custom handler is the wrong
     *     primitive for physical-NMI passthrough - EVENTINJ ignores the
     *     GIF-latch semantics that AMD uses for physical NMIs.
     */
    for (i = 0; i <= 20; i++)
    {
        UINT64 Handler;

        if (i == 15 || i == EXCEPTION_VECTOR_NMI)
        {
            continue;
        }

        if (SvmiIsErrorCodeVector((UINT8)i))
        {
            Handler = (UINT64)AsmIdtGenericErrorHandler;
        }
        else
        {
            Handler = (UINT64)AsmIdtGenericHandler;
        }

        SvmiSetIdtEntry(&Idt[i], Handler, CsSel);
    }

    *IdtOut = Idt;
    return STATUS_SUCCESS;
}

VOID
SvmFreeHostIdt(
    _In_ PIDT_GATE_64 Idt
    )
{
    if (Idt != NULL)
    {
        if (g_Fwa.Initialized)
            MmUnmapIoSpace(Idt,
                ((IDT_ENTRY_COUNT * sizeof(IDT_GATE_64) + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE);
        else
            UtilFreeContiguousPages(Idt);
    }
}

VOID
SvmLoadHostIdt(
    _In_ PIDT_GATE_64 Idt
    )
{
    DESCRIPTOR_TABLE_REG Idtr;

    Idtr.Limit = (UINT16)(IDT_ENTRY_COUNT * sizeof(IDT_GATE_64) - 1);
    Idtr.Base  = (UINT64)Idt;
    __lidt(&Idtr);
}

/*
 * Exception handler (no error code) - SEH walk, bugcheck if unhandled.
 */
VOID
SvmIdtHandleFault(
    _In_ PIDT_REGS Regs
    )
{
    UINT64 NewRip;

    /* Try SEH recovery - find __try/__except covering the faulting RIP */
    if (SvmiSehWalkException(Regs->Rip, &NewRip))
    {
        Regs->Rip = NewRip;
        return;
    }

    /* No SEH handler - unrecoverable VMM fault */
    HvLog("HOST FAULT: RIP=%016llX RSP=%016llX RFLAGS=%016llX\n",
          Regs->Rip, Regs->Rsp, Regs->Rflags);

    /*
     * Re-enable GIF so KeBugCheckEx's cross-core IPIs can be delivered.
     * STGI alone is sufficient - RFLAGS.IF state is irrelevant for the
     * bugcheck path (the system is going down regardless).
     */
    __svm_stgi();

    KeBugCheckEx(
        (ULONG)HV_BUGCHECK_HOST_EXCEPTION,
        (ULONG_PTR)Regs->Rip,
        (ULONG_PTR)0,
        (ULONG_PTR)Regs->Rflags,
        (ULONG_PTR)Regs
        );
}

/*
 * Exception handler (with error code) - SEH walk, bugcheck if unhandled.
 */
VOID
SvmIdtHandleFaultError(
    _In_ PIDT_REGS_ECODE Regs
    )
{
    UINT64 NewRip;

    /* Try SEH recovery - find __try/__except covering the faulting RIP */
    if (SvmiSehWalkException(Regs->Rip, &NewRip))
    {
        Regs->Rip = NewRip;
        return;
    }

    /* No SEH handler - unrecoverable VMM fault */
    HvLog("HOST FAULT: RIP=%016llX error=0x%llX RSP=%016llX\n",
          Regs->Rip, Regs->ErrorCode, Regs->Rsp);

    /*
     * Re-enable GIF so KeBugCheckEx's cross-core IPIs can be delivered.
     * STGI alone is sufficient - RFLAGS.IF state is irrelevant for the
     * bugcheck path (the system is going down regardless).
     */
    __svm_stgi();

    KeBugCheckEx(
        (ULONG)HV_BUGCHECK_HOST_EXCEPTION,
        (ULONG_PTR)Regs->Rip,
        (ULONG_PTR)Regs->ErrorCode,
        (ULONG_PTR)Regs->Rflags,
        (ULONG_PTR)Regs
        );
}
