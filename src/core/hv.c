/**
 * @file hv.c
 * @brief Hypervisor initialization and teardown.
 */
#include "hv.h"
#include "broadcast.h"
#include "process_cache.h"
#include "../arch/amd/svm.h"
#include "../arch/amd/idt.h"
#include "../arch/amd/npt_hook.h"
#include "../memory/host_pt.h"
#include "../memory/fwa.h"
#include "../util/log.h"

HV_CONTEXT g_HvContext = { 0 };

NTSTATUS
HvInitialize(
    _In_opt_ PVOID DriverBase
    )
{
    NTSTATUS Status;
    UINT32 CpuCount;
    UINT32 i;

    if (g_HvContext.Initialized)
    {
        return STATUS_ALREADY_REGISTERED;
    }

    g_HvContext.DriverBase = DriverBase;

    HvLog("HvInitialize: starting hypervisor initialization\n");

    /*
     * Verify AMD SVM is supported on this CPU.
     */
    Status = SvmCheckSupport();

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: SvmCheckSupport failed 0x%08X\n", Status);
        return Status;
    }

    /*
     * Initialize Firmware Wasted Allocator.
     * Scans physical memory gaps for FWA page allocation.
     * Non-fatal - if no gaps are found, allocations fall back to Mm*.
     */
    Status = FwaInitialize();
    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: FwaInitialize failed 0x%08X (non-fatal)\n", Status);
    }

    /*
     * Build MTRR range map (consumed by the NPT builder).
     */
    Status = MtrrBuildRangeMap(&g_HvContext.Mtrr);

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: MTRR map build failed 0x%08X\n", Status);
        return Status;
    }

    HvLog("HvInitialize: MTRR map built, %u ranges\n",
          g_HvContext.Mtrr.RangeCount);

    /*
     * Build host page tables (512 GB identity-mapped physical memory).
     * Must happen at PASSIVE_LEVEL before the broadcast.
     */
    Status = HostPtBuild();

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: host page table build failed 0x%08X\n", Status);
        return Status;
    }

    /*
     * Allocate per-CPU state.
     */
    CpuCount = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    g_HvContext.CpuCount = CpuCount;

    Status = VcpuAllocateAll(CpuCount, &g_HvContext.VcpuArray);

    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    /*
     * Build second-level page tables (dual NPT, shared across all cores).
     */
    Status = SvmSetupPageTables(
                &g_HvContext.Mtrr,
                &g_HvContext.SharedNptContext,
                &g_HvContext.NptMainNcr3
                );

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: page table setup failed\n");
        HvTerminate();
        return Status;
    }

    /* Distribute shared NPT to all VCPUs */
    for (i = 0; i < CpuCount; i++)
    {
        g_HvContext.VcpuArray[i].PageTableContext    = g_HvContext.SharedNptContext;
        g_HvContext.VcpuArray[i].PageTableRoot       = g_HvContext.NptMainNcr3;
        g_HvContext.VcpuArray[i].PageTableRootHooks  = g_HvContext.NptHooksNcr3;
    }

    /*
     * Allocate host IDT (shared across all CPUs).
     * Copies the Windows IDT and overrides vectors 0-20 with our handlers.
     */
    Status = SvmAllocateHostIdt(&g_HvContext.HostIdt);

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: host IDT allocation failed\n");
        HvTerminate();
        return Status;
    }

    /*
     * Pre-allocate per-CPU SVM resources (VMCBs, MSR permission
     * map, etc.) at PASSIVE_LEVEL. This MUST happen before the DPC
     * broadcast - MmAllocateContiguousMemorySpecifyCache deadlocks when
     * all CPUs call it simultaneously at DISPATCH_LEVEL.
     */
    for (i = 0; i < CpuCount; i++)
    {
        Status = SvmAllocateCpu(&g_HvContext.VcpuArray[i]);

        if (!NT_SUCCESS(Status))
        {
            HvLog("HvInitialize: CPU %u resource allocation failed\n", i);
            HvTerminate();
            return Status;
        }
    }

    /*
     * Extract dynamic offsets from KDDEBUGGER_DATA64.
     * Must happen at PASSIVE_LEVEL before virtualization.
     */
    Status = DynOffsetsInit();
    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: DynOffsetsInit failed 0x%08X (non-fatal, using defaults)\n", Status);
    }

    Status = DynOffsetsInitEprocess();
    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: DynOffsetsInitEprocess failed 0x%08X\n", Status);
        HvTerminate();
        return Status;
    }

    /*
     * Initialize process cache.
     */
    ProcessCacheInit();

    /*
     * Initialize NPT hook manager (pre-allocate shadow pages).
     */
    Status = NptHookInit();
    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: NptHookInit failed 0x%08X\n", Status);
        HvTerminate();
        return Status;
    }

    /*
     * Capture system CR3 and EPROCESS before going into VMM context.
     *
     * __readcr3() is wrong here - kdmapper runs DriverEntry in an arbitrary
     * process context, so the CR3 captured may not map all kernel pool VAs.
     * Read DirectoryTableBase from PsInitialSystemProcess (the System process,
     * PID 4) instead - this is the canonical kernel CR3 that maps everything.
     */
    g_HvContext.SystemEprocess = (UINT64)PsInitialSystemProcess;
    g_HvContext.SystemCr3 = *(UINT64 *)((UINT8 *)PsInitialSystemProcess +
                              g_DynOffsets.EprocessDirectoryTableBase);

    /*
     * Broadcast virtualize to all CPUs.
     */
    g_HvContext.VcpuArray[0].SystemCr3 = g_HvContext.SystemCr3;

    for (i = 1; i < CpuCount; i++)
    {
        g_HvContext.VcpuArray[i].SystemCr3 = g_HvContext.VcpuArray[0].SystemCr3;
    }

    Status = BroadcastVirtualize(g_HvContext.VcpuArray, CpuCount);

    if (!NT_SUCCESS(Status))
    {
        HvLog("HvInitialize: broadcast virtualize failed\n");
        HvTerminate();
        return Status;
    }

    g_HvContext.Initialized = TRUE;

    HvLog("HvInitialize: hypervisor active on %u CPUs\n", CpuCount);
    return STATUS_SUCCESS;
}

VOID
HvTerminate(
    VOID
    )
{
    UINT32 i;

    if (g_HvContext.VcpuArray != NULL)
    {
        BroadcastTerminate(g_HvContext.VcpuArray, g_HvContext.CpuCount);

        for (i = 0; i < g_HvContext.CpuCount; i++)
        {
            SvmFreeCpu(&g_HvContext.VcpuArray[i]);
            g_HvContext.VcpuArray[i].PageTableContext = NULL;
        }

        VcpuFreeAll(g_HvContext.VcpuArray, g_HvContext.CpuCount);
        g_HvContext.VcpuArray = NULL;
    }

    /* Free NPT hook shadow pages */
    NptHookCleanup();

    /* Free shared NPT (once, not per-CPU) */
    if (g_HvContext.SharedNptContext != NULL)
    {
        SvmFreePageTables(g_HvContext.SharedNptContext);
        g_HvContext.SharedNptContext = NULL;
    }

    if (g_HvContext.HostIdt != NULL)
    {
        SvmFreeHostIdt(g_HvContext.HostIdt);
        g_HvContext.HostIdt = NULL;
    }

    HostPtFree();

    FwaCleanup(TRUE);

    g_HvContext.Initialized = FALSE;

    HvLog("HvTerminate: hypervisor shut down\n");
}
