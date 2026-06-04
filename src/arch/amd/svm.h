/**
 * @file svm.h
 * @brief AMD SVM definitions - VMCB layout, SVM exit codes, control bits,
 *        and per-CPU vcore structure.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - VMCB control area layout:  AMD APM Vol 2, Appendix B, Table B-1
 *                                (manual page 595, PDF page 647)
 *   - VMCB state save area:      AMD APM Vol 2, Appendix B, Table B-2
 *                                (manual page 597)
 *   - SVM intercept exit codes:  AMD APM Vol 2, Appendix C, Table C-1
 *                                (manual page 607, PDF page 659)
 *   - Nested paging (NPT):      AMD APM Vol 2, §15.25
 *   - Event injection:           AMD APM Vol 2, §15.20 (EVENTINJ at §15.20 / p.479)
 *   - VMRUN / VMSAVE / VMLOAD:   AMD APM Vol 3, VMRUN (p.437), VMLOAD (p.434), VMSAVE (p.442)
 *   - VMMCALL:                   AMD APM Vol 3, VMMCALL (p.436)
 *   - VM_CR MSR:                 AMD APM Vol 2, §15.30.1 (p.526)
 *   - Enabling SVM (EFER.SVME):  AMD APM Vol 2, §15.4  (p.449)
 *
 * The VMCB is exactly 1 page: 0x400 bytes for the control area and
 * 0xC00 bytes for the state save area.
 *
 * The SVM_VCORE structure follows the svm_hv_2 reference: the vcore IS
 * the VMM stack. Guest context, VMCB PAs, self pointer, and machine
 * frame are at fixed offsets within the 24KB host stack. The VMRUN asm
 * loop operates entirely within this struct.
 */
#pragma once

#include "../../cpu/ia32.h"

#pragma warning(push)
#pragma warning(disable : 4201)

/*
 * SVM exit codes - see AMD APM Vol 2, Appendix C, Table C-1 (p.607).
 * Codes 0x00-0x5F are bit positions in the intercept vectors (CR/DR/EXCP).
 * Codes 0x60+ come from VMCB's EXITCODE field written by the CPU on #VMEXIT.
 */
#define SVM_EXIT_CR0_READ           0x0000
#define SVM_EXIT_CR3_READ           0x0003
#define SVM_EXIT_CR4_READ           0x0004
#define SVM_EXIT_CR8_READ           0x0008
#define SVM_EXIT_CR0_WRITE          0x0010
#define SVM_EXIT_CR3_WRITE          0x0013
#define SVM_EXIT_CR4_WRITE          0x0014
#define SVM_EXIT_CR8_WRITE          0x0018
#define SVM_EXIT_DR0_READ           0x0020
#define SVM_EXIT_DR7_READ           0x0027
#define SVM_EXIT_DR0_WRITE          0x0030
#define SVM_EXIT_DR7_WRITE          0x0037
#define SVM_EXIT_EXCEPTION_DE       0x0040
#define SVM_EXIT_EXCEPTION_DB       0x0041
#define SVM_EXIT_EXCEPTION_NMI      0x0042
#define SVM_EXIT_EXCEPTION_BP       0x0043
#define SVM_EXIT_EXCEPTION_UD       0x0046
#define SVM_EXIT_EXCEPTION_DF       0x0048
#define SVM_EXIT_EXCEPTION_GP       0x004D
#define SVM_EXIT_EXCEPTION_PF       0x004E
#define SVM_EXIT_EXCEPTION_MC       0x0052
#define SVM_EXIT_INTR               0x0060  /* physical maskable interrupt */
#define SVM_EXIT_NMI                0x0061  /* physical NMI                */
#define SVM_EXIT_SMI                0x0062
#define SVM_EXIT_INIT               0x0063
#define SVM_EXIT_VINTR              0x0064
#define SVM_EXIT_CR0_SEL_WRITE      0x0065
#define SVM_EXIT_IDTR_READ          0x0066
#define SVM_EXIT_GDTR_READ          0x0067
#define SVM_EXIT_LDTR_READ          0x0068
#define SVM_EXIT_TR_READ            0x0069
#define SVM_EXIT_IDTR_WRITE         0x006A
#define SVM_EXIT_GDTR_WRITE         0x006B
#define SVM_EXIT_LDTR_WRITE         0x006C
#define SVM_EXIT_TR_WRITE           0x006D
#define SVM_EXIT_RDTSC              0x006E
#define SVM_EXIT_RDPMC              0x006F
#define SVM_EXIT_PUSHF              0x0070
#define SVM_EXIT_POPF               0x0071
#define SVM_EXIT_CPUID              0x0072
#define SVM_EXIT_RSM                0x0073
#define SVM_EXIT_IRET               0x0074
#define SVM_EXIT_SWINT              0x0075
#define SVM_EXIT_INVD               0x0076
#define SVM_EXIT_PAUSE              0x0077
#define SVM_EXIT_HLT                0x0078
#define SVM_EXIT_INVLPG             0x0079
#define SVM_EXIT_INVLPGA            0x007A
#define SVM_EXIT_IOIO               0x007B
#define SVM_EXIT_MSR                0x007C
#define SVM_EXIT_TASK_SWITCH        0x007D
#define SVM_EXIT_FERR_FREEZE        0x007E
#define SVM_EXIT_SHUTDOWN           0x007F
#define SVM_EXIT_VMRUN              0x0080
#define SVM_EXIT_VMMCALL            0x0081
#define SVM_EXIT_VMLOAD             0x0082
#define SVM_EXIT_VMSAVE             0x0083
#define SVM_EXIT_STGI               0x0084
#define SVM_EXIT_CLGI               0x0085
#define SVM_EXIT_SKINIT             0x0086
#define SVM_EXIT_RDTSCP             0x0087
#define SVM_EXIT_ICEBP              0x0088
#define SVM_EXIT_WBINVD             0x0089
#define SVM_EXIT_MONITOR            0x008A
#define SVM_EXIT_MWAIT              0x008B
#define SVM_EXIT_MWAIT_COND         0x008C
#define SVM_EXIT_XSETBV             0x008D
#define SVM_EXIT_EFER_WRITE_TRAP    0x008F
#define SVM_EXIT_NPF                0x0400  /* Nested Page Fault */
#define SVM_EXIT_AVIC_INCOMPLETE    0x0401
#define SVM_EXIT_AVIC_NOACCEL       0x0402
#define SVM_EXIT_VMGEXIT            0x0403
#define SVM_EXIT_INVALID            (-1LL)  /* VMRUN failure: illegal guest state */

/*
 * TLB_CONTROL field (VMCB offset 0x05C bits 39:32).
 * See AMD APM Vol 2, §15.16.1 (p.475) and Table B-1 p.595.
 *   0h - Do nothing.
 *   1h - Flush entire TLB (all ASIDs).
 *   3h - Flush this guest's TLB entries.
 *   7h - Flush this guest's non-global TLB entries.
 */
#define SVM_TLB_CONTROL_DO_NOTHING      0
#define SVM_TLB_CONTROL_FLUSH_ALL       1
#define SVM_TLB_CONTROL_FLUSH_GUEST     3
#define SVM_TLB_CONTROL_FLUSH_NON_GLOBAL 7

typedef struct _VMCB_SEGMENT {
    UINT16 Selector;
    UINT16 Attributes;
    UINT32 Limit;
    UINT64 Base;
} VMCB_SEGMENT, *PVMCB_SEGMENT;
C_ASSERT(sizeof(VMCB_SEGMENT) == 16);

/*
 * VMCB EVENTINJ field (Vol 2 §15.20, p.478, Figure 15-5).
 *   Bits  7:0  VECTOR, 10:8 TYPE, 11 EV, 30:12 reserved,
 *   31 V (valid), 63:32 ERRORCODE.
 */
typedef union _VMCB_EVENT_INJECTION {
    UINT64 Value;
    struct {
        UINT64 Vector           : 8;
        UINT64 Type             : 3;
        UINT64 ErrorCodeValid   : 1;
        UINT64 Reserved1        : 19;
        UINT64 Valid            : 1;
        UINT64 ErrorCode        : 32;
    };
} VMCB_EVENT_INJECTION;

/* EVENTINJ TYPE values - AMD APM Vol 2, Table 15-11 (p.479) */
#define SVM_EVENT_TYPE_EXTERNAL_INTERRUPT    0
#define SVM_EVENT_TYPE_NMI                   2
#define SVM_EVENT_TYPE_EXCEPTION             3
#define SVM_EVENT_TYPE_SOFTWARE_INTERRUPT    4

/*
 * VMCB control area - AMD APM Vol 2, Appendix B, Table B-1 (p.595).
 * Field sizes and offsets match the manual exactly.
 */
typedef struct _VMCB_CONTROL_AREA {

    /* 0x000: CR read [15:0] / write [31:16] intercepts */
    UINT16 InterceptCrRead;
    UINT16 InterceptCrWrite;

    /* 0x004: DR read [15:0] / write [31:16] intercepts */
    UINT16 InterceptDrRead;
    UINT16 InterceptDrWrite;

    /* 0x008: Exception intercept bitmap (vectors 0..31) */
    UINT32 InterceptExceptions;

    /* 0x00C: InterceptMisc1 - INTR/NMI/SMI/INIT/VINTR/CR0_SEL/IDTR/GDTR/LDTR/TR
     *                          /RDTSC/RDPMC/PUSHF/POPF/CPUID/RSM/IRET/INTn/INVD/
     *                          PAUSE/HLT/INVLPG/INVLPGA/IOIO_PROT/MSR_PROT/
     *                          TASK_SWITCH/FERR_FREEZE/SHUTDOWN
     *   See AMD APM Vol 2, Table B-1, p.595-597. */
    UINT32 InterceptMisc1;

    /* 0x010: InterceptMisc2 - VMRUN/VMMCALL/VMLOAD/VMSAVE/STGI/CLGI/SKINIT/
     *                          RDTSCP/ICEBP/WBINVD/MONITOR/MWAIT_UNCOND/
     *                          MWAIT_COND/XSETBV/EFER_WRITE_TRAP
     *   See AMD APM Vol 2, Table B-1, p.597. */
    UINT32 InterceptMisc2;

    /* 0x014-0x03B: Reserved, SBZ (per Table B-1, p.597). 40 bytes total. */
    UINT8  Reserved1[40];

    /* 0x03C: PAUSE filter threshold / count */
    UINT16 PauseFilterThreshold;
    UINT16 PauseFilterCount;

    /* 0x040: IOPM_BASE_PA */
    UINT64 IopmBasePa;
    /* 0x048: MSRPM_BASE_PA */
    UINT64 MsrpmBasePa;

    /* 0x050: TSC_OFFSET */
    UINT64 TscOffset;

    /* 0x058: Guest ASID (low 32) | TLB_CONTROL (high 8) */
    UINT32 GuestAsid;
    UINT32 TlbControl;

    /* 0x060: Virtual interrupt control */
    UINT64 VirtualInterruptControl;

    /* 0x068: Interrupt shadow */
    UINT64 InterruptShadow;

    /* 0x070: Exit code (written by CPU on #VMEXIT) */
    UINT64 ExitCode;
    /* 0x078: EXITINFO1 / 0x080: EXITINFO2 */
    UINT64 ExitInfo1;
    UINT64 ExitInfo2;
    /* 0x088: EXITINTINFO */
    VMCB_EVENT_INJECTION ExitIntInfo;

    /* 0x090: NP_ENABLE | SEV_ENABLE | SEV_ES_ENABLE */
    UINT64 NpControl;
    /* 0x098: AVIC APIC bar */
    UINT64 AvicApicBar;
    /* 0x0A0: GHCB PA (SEV-ES) */
    UINT64 GhcbGpa;
    /* 0x0A8: EVENTINJ - event to inject at next VMRUN */
    VMCB_EVENT_INJECTION EventInjection;
    /* 0x0B0: Nested CR3 (NCR3) for NPT */
    UINT64 NCr3;
    /* 0x0B8: LBR virt / vmsave-vmload virt */
    UINT64 LbrVirt;
    /* 0x0C0: VMCB clean bits */
    UINT64 VmcbCleanBits;
    /* 0x0C8: Next RIP (nRIP) */
    UINT64 NRip;
    /* 0x0D0: Decode-assist instruction bytes */
    UINT8  NumBytesFetched;
    UINT8  GuestInstructionBytes[15];

    /* 0x0E0-0x0FF: AVIC tables + reserved */
    UINT64 AvicBackingPage;
    UINT64 Reserved2;
    UINT64 AvicLogicalTable;
    UINT64 AvicPhysicalTable;

    /* 0x100: Reserved */
    UINT64 Reserved3;
    /* 0x108: VMSA pointer (SEV-ES) */
    UINT64 VmsaPointer;

    /* 0x110-0x3FF: Reserved, pad to 0x400 */
    UINT8  Reserved4[0x400 - 0x110];

} VMCB_CONTROL_AREA, *PVMCB_CONTROL_AREA;
C_ASSERT(sizeof(VMCB_CONTROL_AREA) == 0x400);

/*
 * Intercept bits for InterceptMisc1 (VMCB offset 0x00C).
 * Bit positions per AMD APM Vol 2, Table B-1, p.595-596.
 */
#define SVM_INTERCEPT_INTR              (1U << 0)
#define SVM_INTERCEPT_NMI               (1U << 1)
#define SVM_INTERCEPT_SMI               (1U << 2)
#define SVM_INTERCEPT_INIT              (1U << 3)
#define SVM_INTERCEPT_VINTR             (1U << 4)
#define SVM_INTERCEPT_CR0_SEL           (1U << 5)
#define SVM_INTERCEPT_READ_IDTR         (1U << 6)
#define SVM_INTERCEPT_READ_GDTR         (1U << 7)
#define SVM_INTERCEPT_READ_LDTR         (1U << 8)
#define SVM_INTERCEPT_READ_TR           (1U << 9)
#define SVM_INTERCEPT_WRITE_IDTR        (1U << 10)
#define SVM_INTERCEPT_WRITE_GDTR        (1U << 11)
#define SVM_INTERCEPT_WRITE_LDTR        (1U << 12)
#define SVM_INTERCEPT_WRITE_TR          (1U << 13)
#define SVM_INTERCEPT_RDTSC             (1U << 14)
#define SVM_INTERCEPT_RDPMC             (1U << 15)
#define SVM_INTERCEPT_PUSHF             (1U << 16)
#define SVM_INTERCEPT_POPF              (1U << 17)
#define SVM_INTERCEPT_CPUID             (1U << 18)
#define SVM_INTERCEPT_RSM               (1U << 19)
#define SVM_INTERCEPT_IRET              (1U << 20)
#define SVM_INTERCEPT_INTN              (1U << 21)
#define SVM_INTERCEPT_INVD              (1U << 22)
#define SVM_INTERCEPT_PAUSE             (1U << 23)
#define SVM_INTERCEPT_HLT               (1U << 24)
#define SVM_INTERCEPT_INVLPG            (1U << 25)
#define SVM_INTERCEPT_INVLPGA           (1U << 26)
#define SVM_INTERCEPT_IOIO_PROT         (1U << 27)
#define SVM_INTERCEPT_MSR_PROT          (1U << 28)
#define SVM_INTERCEPT_TASK_SWITCH       (1U << 29)
#define SVM_INTERCEPT_FERR_FREEZE       (1U << 30)
#define SVM_INTERCEPT_SHUTDOWN          (1U << 31)

/*
 * Intercept bits for InterceptMisc2 (VMCB offset 0x010).
 * Bit positions per AMD APM Vol 2, Table B-1, p.597.
 */
#define SVM_INTERCEPT_VMRUN             (1U << 0)
#define SVM_INTERCEPT_VMMCALL           (1U << 1)
#define SVM_INTERCEPT_VMLOAD            (1U << 2)
#define SVM_INTERCEPT_VMSAVE            (1U << 3)
#define SVM_INTERCEPT_STGI              (1U << 4)
#define SVM_INTERCEPT_CLGI              (1U << 5)
#define SVM_INTERCEPT_SKINIT            (1U << 6)
#define SVM_INTERCEPT_RDTSCP            (1U << 7)
#define SVM_INTERCEPT_ICEBP             (1U << 8)
#define SVM_INTERCEPT_WBINVD            (1U << 9)
#define SVM_INTERCEPT_MONITOR           (1U << 10)
#define SVM_INTERCEPT_MWAIT_UNCOND      (1U << 11)
#define SVM_INTERCEPT_MWAIT_COND        (1U << 12)
#define SVM_INTERCEPT_XSETBV            (1U << 13)
#define SVM_INTERCEPT_EFER_WRITE_TRAP   (1U << 15)

/* NP_ENABLE - bit 0 of NpControl. Vol 2 §15.25.3, p.495. */
#define SVM_NP_ENABLE                   (1ULL << 0)

/*
 * VMCB state save area - AMD APM Vol 2, Appendix B, Table B-2 (p.597).
 * Offsets below are relative to the start of the VMCB.
 */
typedef struct _VMCB_STATE_SAVE_AREA {

    /* 0x400-0x49F: 10 segment save areas (16 bytes each).
     * ES/CS/SS/DS swap type A, FS/GS/LDTR/TR swap type B (Table B-3, p.603). */
    VMCB_SEGMENT Es;
    VMCB_SEGMENT Cs;
    VMCB_SEGMENT Ss;
    VMCB_SEGMENT Ds;
    VMCB_SEGMENT Fs;
    VMCB_SEGMENT Gs;
    VMCB_SEGMENT Gdtr;
    VMCB_SEGMENT Ldtr;
    VMCB_SEGMENT Idtr;
    VMCB_SEGMENT Tr;

    /* 0x4A0-0x4CA: 43 bytes Reserved */
    UINT8  Reserved1[43];

    /* 0x4CB: CPL */
    UINT8  Cpl;

    /* 0x4CC-0x4CF: 4 bytes Reserved */
    UINT32 Reserved2;

    /* 0x4D0: EFER */
    UINT64 Efer;

    /* 0x4D8-0x547: 112 bytes Reserved */
    UINT8  Reserved3[112];

    /* 0x548: CR4, 0x550: CR3, 0x558: CR0 */
    UINT64 Cr4;
    UINT64 Cr3;
    UINT64 Cr0;

    /* 0x560: DR7, 0x568: DR6 */
    UINT64 Dr7;
    UINT64 Dr6;

    /* 0x570: RFLAGS, 0x578: RIP */
    UINT64 Rflags;
    UINT64 Rip;

    /* 0x580-0x5D7: 88 bytes Reserved */
    UINT8  Reserved4[88];

    /* 0x5D8: RSP */
    UINT64 Rsp;

    /* 0x5E0: S_CET, 0x5E8: SSP, 0x5F0: ISST_ADDR */
    UINT64 SCet;
    UINT64 Ssp;
    UINT64 IsstAddr;

    /* 0x5F8: RAX */
    UINT64 Rax;

    /* 0x600: STAR, 0x608: LSTAR, 0x610: CSTAR, 0x618: SFMASK */
    UINT64 Star;
    UINT64 LStar;
    UINT64 CStar;
    UINT64 SfMask;

    /* 0x620: KernelGsBase */
    UINT64 KernelGsBase;

    /* 0x628: SYSENTER_CS, 0x630: SYSENTER_ESP, 0x638: SYSENTER_EIP */
    UINT64 SysenterCs;
    UINT64 SysenterEsp;
    UINT64 SysenterEip;

    /* 0x640: CR2 */
    UINT64 Cr2;

    /* 0x648-0x667: 32 bytes Reserved */
    UINT8  Reserved5[32];

    /* 0x668: G_PAT */
    UINT64 GPat;

    /* 0x670: DBGCTL, 0x678: BR_FROM, 0x680: BR_TO, 0x688: LASTEXCPFROM, 0x690: LASTEXCPTO */
    UINT64 DbgCtl;
    UINT64 BrFrom;
    UINT64 BrTo;
    UINT64 LastExcpFrom;
    UINT64 LastExcpTo;

    /* 0x698: DebugExtensionControl */
    UINT64 DebugExtCtl;

    /* 0x6A0-0xFFF: Remaining reserved (state save area is 0xC00 bytes total) */
    UINT8  Reserved6[0xC00 - 0x2A0];

} VMCB_STATE_SAVE_AREA, *PVMCB_STATE_SAVE_AREA;
C_ASSERT(sizeof(VMCB_STATE_SAVE_AREA) == 0xC00);

typedef struct _VMCB {
    VMCB_CONTROL_AREA   Control;
    VMCB_STATE_SAVE_AREA StateSave;
} VMCB, *PVMCB;
C_ASSERT(sizeof(VMCB) == PAGE_SIZE);

/*
 * SVM_GUEST_CONTEXT - saved/restored by the VMRUN asm loop.
 *
 * Layout: 16 GPRs (0x80) + 16 XMMs (0x100) = 0x180 bytes.
 * Must match the push/pop + movups order in svm.asm exactly.
 */

/*
 * SVM_GUEST_CONTEXT - saved/restored by the VMRUN asm loop.
 * Layout: 16 GPRs (0x80) + 16 XMMs (0x100) = 0x180 bytes.
 * Must match the push/pop + movups order in svm.asm exactly.
 */
typedef struct DECLSPEC_ALIGN(16) _SVM_GUEST_CONTEXT {
    /* GPRs - push order: rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8-r15 */
    UINT64 Rax;
    UINT64 Rcx;
    UINT64 Rdx;
    UINT64 Rbx;
    UINT64 Rsp;        /* Host stack pointer (for pop rsp trick, NOT guest RSP) */
    UINT64 Rbp;
    UINT64 Rsi;
    UINT64 Rdi;
    UINT64 R8;
    UINT64 R9;
    UINT64 R10;
    UINT64 R11;
    UINT64 R12;
    UINT64 R13;
    UINT64 R14;
    UINT64 R15;
    /* XMM registers (16 x 128-bit) */
    M128A  Xmm[16];
} SVM_GUEST_CONTEXT, *PSVM_GUEST_CONTEXT;

C_ASSERT(sizeof(SVM_GUEST_CONTEXT) == 0x180);

/*
 * SVM_MACHINE_FRAME - used by IRETQ for clean devirtualization.
 */

typedef struct _SVM_MACHINE_FRAME {
    UINT64 Rip;
    UINT16 Cs;
    UINT16 Fill1[3];
    UINT32 Eflags;
    UINT32 Fill2;
    UINT64 Rsp;
    UINT16 Ss;
    UINT16 Fill3[3];
} SVM_MACHINE_FRAME, *PSVM_MACHINE_FRAME;

C_ASSERT(sizeof(SVM_MACHINE_FRAME) == 0x28);

/*
 * SVM_STORAGE - per-CPU flags and shadow MSR values.
 */

typedef struct DECLSPEC_ALIGN(16) _SVM_STORAGE {
    union {
        UINT64 Flags;
        struct {
            UINT64 StopHv   : 1;
            UINT64 StopNrip : 1;
        };
    };
    UINT64 ShadowEfer;
    UINT64 ShadowHsavePa;
} SVM_STORAGE, *PSVM_STORAGE;

C_ASSERT(sizeof(SVM_STORAGE) == 0x20);

/*
 * SVM_VCORE - the per-CPU virtualization core.
 *
 * The host_stack union IS the VMM stack. The asm VMRUN loop sets RSP
 * into this struct and operates entirely within it. The guest context,
 * VMCB physical addresses, self pointer, machine frame, and storage
 * are at the TOP of the stack (highest addresses). The stack grows
 * down from GuestContext into StackData.
 *
 * After the struct: GuestVmcb, HostVmcb, MsrPm (all page-aligned).
 */

#define SVM_HOST_STACK_SIZE     0x6000      /* 24 KB */
#define SVM_MSRPM_SIZE          0x2000      /* 8 KB (2 pages) */

/*
 * Size of data at top of stack:
 *   GuestContext (0x180) + GuestVmcbPa (8) + HostVmcbPa (8) +
 *   Self (8) + MachineFrame (0x28) + Storage (0x20) = 0x1E0
 */
#define SVM_STACK_TOP_SIZE  (sizeof(SVM_GUEST_CONTEXT) + \
                             sizeof(UINT64) * 3 + \
                             sizeof(SVM_MACHINE_FRAME) + \
                             sizeof(SVM_STORAGE))

struct _SVM_VCORE;  /* forward decl */

typedef struct DECLSPEC_ALIGN(PAGE_SIZE) _SVM_VCORE {

    union {
        UINT8 HostStack[SVM_HOST_STACK_SIZE];

        struct {
            /* Free stack space - grows down from GuestContext */
            UINT8               StackData[SVM_HOST_STACK_SIZE - SVM_STACK_TOP_SIZE];

            SVM_GUEST_CONTEXT   GuestContext;       /* +0x5E20 (approx) */
            UINT64              GuestVmcbPa;        /* asm: [rsp]   after add */
            UINT64              HostVmcbPa;         /* asm: [rsp+8] after add */
            struct _SVM_VCORE  *Self;               /* asm: [rsp+0x190] from GPR base */
            SVM_MACHINE_FRAME   MachineFrame;       /* IRETQ target */
            SVM_STORAGE         Storage;            /* flags + shadow MSRs */
        };
    };

    VMCB GuestVmcb;
    VMCB HostVmcb;

    DECLSPEC_ALIGN(PAGE_SIZE) UINT8 MsrPm[SVM_MSRPM_SIZE];

} SVM_VCORE, *PSVM_VCORE;

/* Verify the union: HostStack must cover all named members */
C_ASSERT(SVM_HOST_STACK_SIZE >= SVM_STACK_TOP_SIZE);

struct _VCPU_CONTEXT;
struct _MTRR_STATE;

NTSTATUS SvmCheckSupport(VOID);
NTSTATUS SvmAllocateCpu(_Inout_ struct _VCPU_CONTEXT *Vcpu);
VOID     SvmFreeCpu(_Inout_ struct _VCPU_CONTEXT *Vcpu);
NTSTATUS SvmVirtualizeCpu(_Inout_ struct _VCPU_CONTEXT *Vcpu);
VOID     SvmTerminateCpu(_Inout_ struct _VCPU_CONTEXT *Vcpu);
NTSTATUS SvmSetupPageTables(_In_ struct _MTRR_STATE *Ms, _Out_ PVOID *Ctx, _Out_ UINT64 *Root);
VOID     SvmFreePageTables(_In_ PVOID Ctx);
VOID     SvmInvalidateTlb(_In_ PVOID Ctx);

extern VOID AsmSvmLaunchVm(_In_ UINT64 *pGuestVmcbPa);
extern VOID AsmSvmVmmcall(_In_ UINT64 Rcx, _In_ UINT64 Rdx);
extern VOID AsmSvmInvlpga(_In_ UINT64 VirtualAddress, _In_ UINT32 Asid);

#pragma warning(pop)
