/**
 * @file ia32.h
 * @brief Shared x86-64 architecture definitions.
 *
 * Control registers, EFER, RFLAGS, segment descriptors, IDT gates,
 * MSR indices, memory types, exception vectors. No SVM specifics -
 * those live in arch/amd/.
 *
 * Based on AMD APM Vol 2.
 */
#pragma once

#include <ntddk.h>
#include <intrin.h>

unsigned short __readcs(void);
unsigned short __readds(void);
unsigned short __reades(void);
unsigned short __readfs(void);
unsigned short __readgs(void);
unsigned short __readss(void);
unsigned short __readtr(void);
unsigned short __readldtr(void);
void __sgdt(void *DescriptorTable);

#pragma warning(push)
#pragma warning(disable : 4201) /* nameless struct/union */

#ifndef PAGE_SIZE
#define PAGE_SIZE               0x1000
#endif

#define SIZE_2MB                (512ULL * PAGE_SIZE)
#define SIZE_1GB                (512ULL * SIZE_2MB)
#define SIZE_512GB              (512ULL * SIZE_1GB)

#define HV_POOL_TAG             'vhcV'

#define MAX_PROCESSOR_COUNT     256
#define MAX_MTRR_RANGE_COUNT    256
#define VMM_STACK_SIZE          0x8000      /* 32 KB per VCPU */

#define MSR_APIC_BASE                   0x0000001B
#define MSR_IA32_MTRR_CAPABILITIES      0x000000FE
#define MSR_IA32_SYSENTER_CS            0x00000174
#define MSR_IA32_SYSENTER_ESP           0x00000175
#define MSR_IA32_SYSENTER_EIP           0x00000176
#define MSR_IA32_DEBUGCTL               0x000001D9
#define MSR_IA32_MTRR_PHYSBASE0         0x00000200
#define MSR_IA32_MTRR_PHYSMASK0         0x00000201
#define MSR_IA32_MTRR_FIX64K_00000     0x00000250
#define MSR_IA32_MTRR_FIX16K_80000     0x00000258
#define MSR_IA32_MTRR_FIX16K_A0000     0x00000259
#define MSR_IA32_MTRR_FIX4K_C0000      0x00000268
#define MSR_IA32_MTRR_FIX4K_C8000      0x00000269
#define MSR_IA32_MTRR_FIX4K_D0000      0x0000026A
#define MSR_IA32_MTRR_FIX4K_D8000      0x0000026B
#define MSR_IA32_MTRR_FIX4K_E0000      0x0000026C
#define MSR_IA32_MTRR_FIX4K_E8000      0x0000026D
#define MSR_IA32_MTRR_FIX4K_F0000      0x0000026E
#define MSR_IA32_MTRR_FIX4K_F8000      0x0000026F
#define MSR_IA32_PAT                    0x00000277
#define MSR_IA32_MTRR_DEF_TYPE          0x000002FF
#define MSR_IA32_DS_AREA                0x00000600

/* AMD SVM MSRs */
#define MSR_VM_CR                       0xC0010114
#define MSR_VM_HSAVE_PA                 0xC0010117

/* EFER and long-mode MSRs */
#define MSR_IA32_EFER                   0xC0000080
#define MSR_IA32_STAR                   0xC0000081
#define MSR_IA32_LSTAR                  0xC0000082
#define MSR_IA32_CSTAR                  0xC0000083
#define MSR_IA32_FMASK                  0xC0000084
#define MSR_IA32_FS_BASE                0xC0000100
#define MSR_IA32_GS_BASE                0xC0000101
#define MSR_IA32_KERNEL_GS_BASE         0xC0000102
#define MSR_IA32_TSC_AUX                0xC0000103

typedef union _IA32_EFER_MSR {
    UINT64 Value;
    struct {
        UINT64 SyscallEnable            : 1;
        UINT64 Reserved1                : 7;
        UINT64 LongModeEnable           : 1;
        UINT64 Reserved2                : 1;
        UINT64 LongModeActive           : 1;
        UINT64 ExecuteDisableBitEnable  : 1;
        UINT64 SvmEnable                : 1;    /* AMD-specific, bit 12 */
        UINT64 LongModeSegmentLimit     : 1;    /* AMD-specific, bit 13 */
        UINT64 FastFxsaveFxrstor        : 1;    /* AMD-specific, bit 14 */
        UINT64 TranslationCacheExt      : 1;    /* AMD-specific, bit 15 */
        UINT64 Reserved3                : 48;
    };
} IA32_EFER_MSR;

typedef union _VM_CR_MSR {
    UINT64 Value;
    struct {
        UINT64 DPD                      : 1;
        UINT64 R_INIT                   : 1;
        UINT64 DisableA20Masking        : 1;
        UINT64 Lock                     : 1;
        UINT64 SvmDisable               : 1;
        UINT64 Reserved                 : 59;
    };
} VM_CR_MSR;

typedef union _MSR_VALUE {
    UINT64 Value;
    struct {
        UINT32 Low;
        UINT32 High;
    };
} MSR_VALUE;

#define MEMORY_TYPE_UNCACHEABLE         0x00
#define MEMORY_TYPE_WRITE_COMBINING     0x01
#define MEMORY_TYPE_WRITE_THROUGH       0x04
#define MEMORY_TYPE_WRITE_PROTECTED     0x05
#define MEMORY_TYPE_WRITE_BACK          0x06
#define MEMORY_TYPE_INVALID             0xFF

typedef union _IA32_MTRR_CAPABILITIES_MSR {
    UINT64 Value;
    struct {
        UINT64 VariableRangeCount       : 8;
        UINT64 FixedRangeSupported      : 1;
        UINT64 Reserved1                : 1;
        UINT64 WcSupported              : 1;
        UINT64 SmrrSupported            : 1;
        UINT64 Reserved2                : 52;
    };
} IA32_MTRR_CAPABILITIES_MSR;

typedef union _IA32_MTRR_DEF_TYPE_MSR {
    UINT64 Value;
    struct {
        UINT64 DefaultMemoryType        : 3;
        UINT64 Reserved1                : 7;
        UINT64 FixedRangeMtrrEnable     : 1;
        UINT64 MtrrEnable               : 1;
        UINT64 Reserved2                : 52;
    };
} IA32_MTRR_DEF_TYPE_MSR;

typedef union _IA32_MTRR_PHYSBASE_MSR {
    UINT64 Value;
    struct {
        UINT64 Type                     : 8;
        UINT64 Reserved1                : 4;
        UINT64 PageFrameNumber          : 36;
        UINT64 Reserved2                : 16;
    };
} IA32_MTRR_PHYSBASE_MSR;

typedef union _IA32_MTRR_PHYSMASK_MSR {
    UINT64 Value;
    struct {
        UINT64 Reserved1                : 11;
        UINT64 Valid                    : 1;
        UINT64 PageFrameNumber          : 36;
        UINT64 Reserved2                : 16;
    };
} IA32_MTRR_PHYSMASK_MSR;

typedef union _IA32_MTRR_FIXED_RANGE_MSR {
    UINT64 Value;
    UINT8  Types[8];
} IA32_MTRR_FIXED_RANGE_MSR;

typedef struct _MTRR_RANGE_DESCRIPTOR {
    UINT64  PhysicalBase;
    UINT64  PhysicalEnd;
    UINT8   MemoryType;
    BOOLEAN IsFixed;
} MTRR_RANGE_DESCRIPTOR, *PMTRR_RANGE_DESCRIPTOR;

typedef union _CR0_REG {
    UINT64 Value;
    struct {
        UINT64 ProtectionEnable         : 1;
        UINT64 MonitorCoprocessor       : 1;
        UINT64 EmulateFpu               : 1;
        UINT64 TaskSwitched             : 1;
        UINT64 ExtensionType            : 1;
        UINT64 NumericError             : 1;
        UINT64 Reserved1                : 10;
        UINT64 WriteProtect             : 1;
        UINT64 Reserved2                : 1;
        UINT64 AlignmentMask            : 1;
        UINT64 Reserved3                : 10;
        UINT64 NotWriteThrough          : 1;
        UINT64 CacheDisable             : 1;
        UINT64 Paging                   : 1;
        UINT64 Reserved4                : 32;
    };
} CR0_REG;

typedef union _CR4_REG {
    UINT64 Value;
    struct {
        UINT64 VirtualModeExtensions    : 1;
        UINT64 ProtectedVirtualInts     : 1;
        UINT64 TimestampDisable         : 1;
        UINT64 DebuggingExtensions      : 1;
        UINT64 PageSizeExtensions       : 1;
        UINT64 PhysicalAddressExtension : 1;
        UINT64 MachineCheckEnable       : 1;
        UINT64 PageGlobalEnable         : 1;
        UINT64 PerformanceCounterEnable : 1;
        UINT64 OsFxsaveFxrstor          : 1;
        UINT64 OsXmmExcept              : 1;
        UINT64 UserModeInstructionPrev  : 1;
        UINT64 Reserved1                : 3;
        UINT64 FsGsBaseEnable           : 1;
        UINT64 PcidEnable               : 1;
        UINT64 OsXsave                  : 1;
        UINT64 Reserved3                : 1;
        UINT64 SupervisorExecPrevention : 1;
        UINT64 SupervisorAccessPrevention : 1;
        UINT64 ProtectionKeyEnable      : 1;
        UINT64 ControlFlowEnforcement   : 1;
        UINT64 ProtectionKeySupervisor  : 1;
        UINT64 Reserved4                : 40;
    };
} CR4_REG;

typedef union _RFLAGS_REG {
    UINT64 Value;
    struct {
        UINT64 CarryFlag                : 1;
        UINT64 Reserved1                : 1;    /* always 1 */
        UINT64 ParityFlag               : 1;
        UINT64 Reserved2                : 1;
        UINT64 AuxCarryFlag             : 1;
        UINT64 Reserved3                : 1;
        UINT64 ZeroFlag                 : 1;
        UINT64 SignFlag                 : 1;
        UINT64 TrapFlag                 : 1;
        UINT64 InterruptEnable          : 1;
        UINT64 DirectionFlag            : 1;
        UINT64 OverflowFlag             : 1;
        UINT64 IoPrivilegeLevel         : 2;
        UINT64 NestedTask               : 1;
        UINT64 Reserved4                : 1;
        UINT64 ResumeFlag               : 1;
        UINT64 Virtual8086              : 1;
        UINT64 AlignmentCheck           : 1;
        UINT64 VirtualInterrupt         : 1;
        UINT64 VirtualInterruptPending  : 1;
        UINT64 CpuidAllowed             : 1;
        UINT64 Reserved5                : 42;
    };
} RFLAGS_REG;

#define RFLAGS_TRAP_FLAG                (1ULL << 8)
#define RFLAGS_INTERRUPT_ENABLE         (1ULL << 9)

#pragma pack(push, 1)
typedef struct _SEGMENT_DESCRIPTOR_32 {
    UINT16 LimitLow;
    UINT16 BaseLow;
    union {
        struct {
            UINT32 BaseMid          : 8;
            UINT32 Type             : 4;
            UINT32 System           : 1;
            UINT32 Dpl              : 2;
            UINT32 Present          : 1;
            UINT32 LimitHigh        : 4;
            UINT32 Avl              : 1;
            UINT32 LongMode         : 1;
            UINT32 DefaultBig       : 1;
            UINT32 Granularity      : 1;
            UINT32 BaseHigh         : 8;
        };
        UINT32 Flags;
    };
} SEGMENT_DESCRIPTOR_32, *PSEGMENT_DESCRIPTOR_32;

typedef struct _SEGMENT_DESCRIPTOR_64 {
    UINT16 LimitLow;
    UINT16 BaseLow;
    union {
        struct {
            UINT32 BaseMid          : 8;
            UINT32 Type             : 4;
            UINT32 System           : 1;
            UINT32 Dpl              : 2;
            UINT32 Present          : 1;
            UINT32 LimitHigh        : 4;
            UINT32 Avl              : 1;
            UINT32 Reserved0        : 2;
            UINT32 Granularity      : 1;
            UINT32 BaseHigh         : 8;
        };
        UINT32 Flags;
    };
    UINT32 BaseUpper;
    UINT32 Reserved1;
} SEGMENT_DESCRIPTOR_64, *PSEGMENT_DESCRIPTOR_64;
#pragma pack(pop)

#define SEGMENT_SELECTOR_INDEX_MASK     0xFFF8
#define SEGMENT_SELECTOR_TABLE_BIT      0x0004
#define SEGMENT_SELECTOR_RPL_MASK       0x0003

#define TSS_TYPE_AVAILABLE_64           0x9
#define TSS_TYPE_BUSY_64                0xB

/* Segment register indices */
#define SEGMENT_ES                      0
#define SEGMENT_CS                      1
#define SEGMENT_SS                      2
#define SEGMENT_DS                      3
#define SEGMENT_FS                      4
#define SEGMENT_GS                      5
#define SEGMENT_LDTR                    6
#define SEGMENT_TR                      7

#pragma pack(push, 1)
typedef struct _IDT_GATE_64 {
    UINT16 OffsetLow;
    UINT16 Selector;
    UINT8  Ist             : 3;
    UINT8  Reserved0       : 5;
    UINT8  Type            : 4;
    UINT8  Zero            : 1;
    UINT8  Dpl             : 2;
    UINT8  Present         : 1;
    UINT16 OffsetMid;
    UINT32 OffsetHigh;
    UINT32 Reserved1;
} IDT_GATE_64, *PIDT_GATE_64;
#pragma pack(pop)

#define IDT_TYPE_INTERRUPT_GATE         0xE
#define IDT_TYPE_TRAP_GATE              0xF
#define IDT_ENTRY_COUNT                 256

#pragma pack(push, 1)
typedef struct _DESCRIPTOR_TABLE_REG {
    UINT16 Limit;
    UINT64 Base;
} DESCRIPTOR_TABLE_REG, *PDESCRIPTOR_TABLE_REG;
#pragma pack(pop)

typedef struct _GUEST_REGISTERS {
    UINT64 Rax;
    UINT64 Rcx;
    UINT64 Rdx;
    UINT64 Rbx;
    UINT64 Rsp;    /* placeholder - real RSP from VMCB */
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
} GUEST_REGISTERS, *PGUEST_REGISTERS;

#define EXCEPTION_VECTOR_DE             0
#define EXCEPTION_VECTOR_DB             1
#define EXCEPTION_VECTOR_NMI            2
#define EXCEPTION_VECTOR_BP             3
#define EXCEPTION_VECTOR_OF             4
#define EXCEPTION_VECTOR_BR             5
#define EXCEPTION_VECTOR_UD             6
#define EXCEPTION_VECTOR_NM             7
#define EXCEPTION_VECTOR_DF             8
#define EXCEPTION_VECTOR_TS             10
#define EXCEPTION_VECTOR_NP             11
#define EXCEPTION_VECTOR_SS             12
#define EXCEPTION_VECTOR_GP             13
#define EXCEPTION_VECTOR_PF             14
#define EXCEPTION_VECTOR_MC             18
#define EXCEPTION_VECTOR_XF             19

#define DR7_L0                          (1ULL << 0)
#define DR7_G0                          (1ULL << 1)
#define DR7_L1                          (1ULL << 2)
#define DR7_G1                          (1ULL << 3)
#define DR7_L2                          (1ULL << 4)
#define DR7_G2                          (1ULL << 5)
#define DR7_L3                          (1ULL << 6)
#define DR7_G3                          (1ULL << 7)
#define DR7_RW_SHIFT(n)                 (16 + (n) * 4)
#define DR7_LEN_SHIFT(n)                (18 + (n) * 4)
#define DR7_RW_EXEC                     0

#define PML4_INDEX(va)      (((UINT64)(va) >> 39) & 0x1FF)
#define PDPT_INDEX(va)      (((UINT64)(va) >> 30) & 0x1FF)
#define PD_INDEX(va)        (((UINT64)(va) >> 21) & 0x1FF)
#define PT_INDEX(va)        (((UINT64)(va) >> 12) & 0x1FF)

#pragma warning(pop)
