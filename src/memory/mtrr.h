/**
 * @file mtrr.h
 * @brief MTRR range map builder - consumed by the NPT setup.
 */
#pragma once

#include "../cpu/ia32.h"

typedef struct _MTRR_STATE {
    MTRR_RANGE_DESCRIPTOR   Ranges[MAX_MTRR_RANGE_COUNT];
    UINT32                  RangeCount;
    UINT8                   DefaultType;
} MTRR_STATE, *PMTRR_STATE;

NTSTATUS
MtrrBuildRangeMap(
    _Out_ PMTRR_STATE State
    );

UINT8
MtrrGetMemoryType(
    _In_ PMTRR_STATE State,
    _In_ UINT64 PhysicalAddress,
    _In_ BOOLEAN LargePage
    );
