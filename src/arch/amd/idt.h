/**
 * @file idt.h
 * @brief Host IDT for AMD SVM - SEH exception walker.
 *
 * When a host exception occurs during VMEXIT handling:
 *   1. CPU calls our IDT handler (asm stub saves GPRs, calls C handler)
 *   2. C handler walks the PE exception directory (RUNTIME_FUNCTION / SCOPE_TABLE)
 *      to find a __try/__except block covering the faulting RIP
 *   3. If found: redirects RIP to the __except handler (SEH recovery)
 *   4. If not found: bugchecks with diagnostic info (unrecoverable VMM fault)
 *
 * Vector 2 (NMI) is left as the original Windows IDT entry so that
 * Windows' IST stack and KiNmiInterrupt handler take over if an NMI
 * ever reaches the host. Physical NMIs are normally latched while
 * GIF=0 during VMEXIT and delivered into the guest on the next VMRUN.
 */
#pragma once

#include "../../cpu/ia32.h"

#pragma warning(push)
#pragma warning(disable : 4201)

typedef struct _IDT_REGS {
    UINT64 R15;
    UINT64 R14;
    UINT64 R13;
    UINT64 R12;
    UINT64 R11;
    UINT64 R10;
    UINT64 R9;
    UINT64 R8;
    UINT64 Rbp;
    UINT64 Rdi;
    UINT64 Rsi;
    UINT64 Rdx;
    UINT64 Rcx;
    UINT64 Rbx;
    UINT64 Rax;
    /* Pushed by CPU */
    UINT64 Rip;
    UINT64 Cs;
    UINT64 Rflags;
    UINT64 Rsp;
    UINT64 Ss;
} IDT_REGS, *PIDT_REGS;

typedef struct _IDT_REGS_ECODE {
    UINT64 R15;
    UINT64 R14;
    UINT64 R13;
    UINT64 R12;
    UINT64 R11;
    UINT64 R10;
    UINT64 R9;
    UINT64 R8;
    UINT64 Rbp;
    UINT64 Rdi;
    UINT64 Rsi;
    UINT64 Rdx;
    UINT64 Rcx;
    UINT64 Rbx;
    UINT64 Rax;
    UINT64 ErrorCode;
    /* Pushed by CPU */
    UINT64 Rip;
    UINT64 Cs;
    UINT64 Rflags;
    UINT64 Rsp;
    UINT64 Ss;
} IDT_REGS_ECODE, *PIDT_REGS_ECODE;

typedef union _UNWIND_CODE {
    struct {
        UINT8 CodeOffset;
        UINT8 UnwindOp   : 4;
        UINT8 OpInfo     : 4;
    };
    UINT16 FrameOffset;
} UNWIND_CODE;

#define UNW_FLAG_EHANDLER   0x01
#define UNW_FLAG_UHANDLER   0x02
#define UNW_FLAG_CHAININFO  0x04

typedef struct _UNWIND_INFO {
    UINT8       Version       : 3;
    UINT8       Flags         : 5;
    UINT8       SizeOfProlog;
    UINT8       CountOfCodes;
    UINT8       FrameRegister : 4;
    UINT8       FrameOffset   : 4;
    UNWIND_CODE UnwindCode[1];      /* variable length */
} UNWIND_INFO, *PUNWIND_INFO;

typedef struct _SCOPE_TABLE_ENTRY {
    UINT32 BeginAddress;
    UINT32 EndAddress;
    UINT32 HandlerAddress;
    UINT32 JumpTarget;
} SCOPE_TABLE_ENTRY;

typedef struct _SCOPE_TABLE {
    UINT32            Count;
    SCOPE_TABLE_ENTRY ScopeRecords[1];  /* variable length */
} SCOPE_TABLE, *PSCOPE_TABLE;

#pragma warning(pop)

extern VOID AsmIdtGenericHandler(VOID);
extern VOID AsmIdtGenericErrorHandler(VOID);

NTSTATUS
SvmAllocateHostIdt(
    _Out_ PIDT_GATE_64 *IdtOut
    );

VOID
SvmFreeHostIdt(
    _In_ PIDT_GATE_64 Idt
    );

VOID
SvmLoadHostIdt(
    _In_ PIDT_GATE_64 Idt
    );
