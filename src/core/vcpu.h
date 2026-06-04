/**
 * @file vcpu.h
 * @brief Per-logical-processor virtualization state (AMD SVM).
 */
#pragma once

#include "../cpu/ia32.h"
#include "../arch/amd/svm.h"

#pragma warning(push)
#pragma warning(disable : 4201)

typedef struct _VCPU_CONTEXT {

    UINT32                  CpuIndex;
    BOOLEAN                 Virtualized;

    /*
     * Pointer to the per-CPU SVM vcore.  The vcore IS the VMM
     * stack and contains the guest VMCB, host VMCB, MSR
     * permission map, guest context, machine frame, and storage.
     * Everything the VMRUN loop needs is inside this struct.
     */
    PSVM_VCORE              Vcore;

    /* VMM stack - used as host stack by the VMRUN loop and hidden via NPT. */
    PVOID                   VmmStackBase;
    UINT64                  SystemCr3;

    /* Second-level page tables (NPT_CONTEXT*) */
    PVOID                   PageTableContext;
    UINT64                  PageTableRoot;      /* NCR3 PA (npt_main) */
    UINT64                  PageTableRootHooks; /* NCR3 PA (npt_hooks) */

    /* Cross-core NPT TLB flush flag */
    volatile LONG           NptTlbFlushPending;

} VCPU_CONTEXT, *PVCPU_CONTEXT;

NTSTATUS
VcpuAllocateAll(
    _In_  UINT32 CpuCount,
    _Out_ PVCPU_CONTEXT *VcpuArray
    );

VOID
VcpuFreeAll(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    );

#pragma warning(pop)
