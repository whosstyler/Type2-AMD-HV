/**
 * @file hv.h
 * @brief Master hypervisor header - global context and lifecycle API.
 */
#pragma once

#include "vcpu.h"
#include "../memory/mtrr.h"

typedef struct _HV_CONTEXT {
    PVCPU_CONTEXT   VcpuArray;
    UINT32          CpuCount;
    MTRR_STATE      Mtrr;
    PIDT_GATE_64    HostIdt;
    PVOID           DriverBase;     /* Image base for SEH exception walker */
    UINT64          SystemCr3;      /* Kernel CR3 captured at init */
    UINT64          SystemEprocess; /* PsInitialSystemProcess kernel VA */
    BOOLEAN         Initialized;

    /* Shared NPT context (dual tables, used by all cores) */
    PVOID           SharedNptContext;
    UINT64          NptMainNcr3;
    UINT64          NptHooksNcr3;
} HV_CONTEXT, *PHV_CONTEXT;

extern HV_CONTEXT g_HvContext;

NTSTATUS
HvInitialize(
    _In_opt_ PVOID DriverBase
    );

VOID
HvTerminate(
    VOID
    );
