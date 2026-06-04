/**
 * @file mtrr.c
 * @brief MTRR range map construction from fixed and variable range MSRs.
 *
 * Builds a flat array of MTRR_RANGE_DESCRIPTORs that NPT setup
 * can query to determine the correct memory type for each physical page.
 */
#include "mtrr.h"
#include <intrin.h>

typedef struct _FIXED_MTRR_ENTRY {
    UINT32 Msr;
    UINT64 BaseAddress;
    UINT64 RangeSize;
} FIXED_MTRR_ENTRY;

static const FIXED_MTRR_ENTRY FixedMtrrTable[] = {
    { 0x250, 0x00000, 0x10000 },   /* 64K ranges  0x00000 - 0x7FFFF  */
    { 0x258, 0x80000, 0x04000 },   /* 16K ranges  0x80000 - 0x9FFFF  */
    { 0x259, 0xA0000, 0x04000 },   /* 16K ranges  0xA0000 - 0xBFFFF  */
    { 0x268, 0xC0000, 0x01000 },   /* 4K  ranges  0xC0000 - 0xC7FFF  */
    { 0x269, 0xC8000, 0x01000 },
    { 0x26A, 0xD0000, 0x01000 },
    { 0x26B, 0xD8000, 0x01000 },
    { 0x26C, 0xE0000, 0x01000 },
    { 0x26D, 0xE8000, 0x01000 },
    { 0x26E, 0xF0000, 0x01000 },
    { 0x26F, 0xF8000, 0x01000 },
};

static
VOID
MtrriAddFixedRanges(
    _Inout_ PMTRR_STATE State,
    _In_    UINT32 Msr,
    _In_    UINT64 BaseAddress,
    _In_    UINT64 RangeSize
    )
{
    IA32_MTRR_FIXED_RANGE_MSR MsrValue;
    UINT32 i;

    MsrValue.Value = __readmsr(Msr);

    for (i = 0; i < 8; i++)
    {
        if (State->RangeCount >= MAX_MTRR_RANGE_COUNT)
        {
            break;
        }

        State->Ranges[State->RangeCount].PhysicalBase = BaseAddress + (i * RangeSize);
        State->Ranges[State->RangeCount].PhysicalEnd  = BaseAddress + ((i + 1) * RangeSize) - 1;
        State->Ranges[State->RangeCount].MemoryType   = MsrValue.Types[i];
        State->Ranges[State->RangeCount].IsFixed      = TRUE;
        State->RangeCount++;
    }
}

NTSTATUS
MtrrBuildRangeMap(
    _Out_ PMTRR_STATE State
    )
{
    IA32_MTRR_CAPABILITIES_MSR MtrrCap;
    IA32_MTRR_DEF_TYPE_MSR     DefType;
    UINT32 i;
    UINT32 VariableCount;

    RtlZeroMemory(State, sizeof(*State));

    MtrrCap.Value = __readmsr(MSR_IA32_MTRR_CAPABILITIES);
    DefType.Value = __readmsr(MSR_IA32_MTRR_DEF_TYPE);

    State->DefaultType = (UINT8)DefType.DefaultMemoryType;

    /*
     * Fixed-range MTRRs (if supported and enabled).
     */
    if (MtrrCap.FixedRangeSupported && DefType.FixedRangeMtrrEnable)
    {
        for (i = 0; i < RTL_NUMBER_OF(FixedMtrrTable); i++)
        {
            MtrriAddFixedRanges(
                State,
                FixedMtrrTable[i].Msr,
                FixedMtrrTable[i].BaseAddress,
                FixedMtrrTable[i].RangeSize
                );
        }
    }

    /*
     * Variable-range MTRRs.
     */
    VariableCount = (UINT32)MtrrCap.VariableRangeCount;

    for (i = 0; i < VariableCount; i++)
    {
        IA32_MTRR_PHYSBASE_MSR PhysBase;
        IA32_MTRR_PHYSMASK_MSR PhysMask;
        UINT64 RangeBase;
        UINT64 RangeSize;

        if (State->RangeCount >= MAX_MTRR_RANGE_COUNT)
        {
            break;
        }

        PhysBase.Value = __readmsr(MSR_IA32_MTRR_PHYSBASE0 + (i * 2));
        PhysMask.Value = __readmsr(MSR_IA32_MTRR_PHYSMASK0 + (i * 2));

        if (!PhysMask.Valid)
        {
            continue;
        }

        RangeBase = PhysBase.PageFrameNumber * PAGE_SIZE;
        /*
         * The mask field gives the range size. Physical addresses matching
         * (Addr & Mask) == (Base & Mask) fall in this range.
         * RangeSize = 1 << (number of zero bits in mask from bit 12 up).
         */
        RangeSize = (~(PhysMask.PageFrameNumber * PAGE_SIZE) & 0x000FFFFFFFFFF000ULL) + 1;

        State->Ranges[State->RangeCount].PhysicalBase = RangeBase;
        State->Ranges[State->RangeCount].PhysicalEnd  = RangeBase + RangeSize - 1;
        State->Ranges[State->RangeCount].MemoryType   = (UINT8)PhysBase.Type;
        State->Ranges[State->RangeCount].IsFixed      = FALSE;
        State->RangeCount++;
    }

    return STATUS_SUCCESS;
}

UINT8
MtrrGetMemoryType(
    _In_ PMTRR_STATE State,
    _In_ UINT64 PhysicalAddress,
    _In_ BOOLEAN LargePage
    )
{
    UINT32 i;
    UINT8 Result = State->DefaultType;

    UNREFERENCED_PARAMETER(LargePage);

    for (i = 0; i < State->RangeCount; i++)
    {
        if (PhysicalAddress >= State->Ranges[i].PhysicalBase &&
            PhysicalAddress <= State->Ranges[i].PhysicalEnd)
        {
            /*
             * UC takes precedence over everything except fixed ranges
             * which already won by being first in the array.
             */
            if (State->Ranges[i].MemoryType == MEMORY_TYPE_UNCACHEABLE)
            {
                return MEMORY_TYPE_UNCACHEABLE;
            }

            Result = State->Ranges[i].MemoryType;
        }
    }

    return Result;
}
