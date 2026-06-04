/**
 * @file broadcast.c
 * @brief DPC-based multi-processor broadcast for virtualize/terminate.
 */
#include "broadcast.h"
#include "../arch/amd/svm.h"
#include "../util/log.h"

typedef struct _BROADCAST_CONTEXT {
    PVCPU_CONTEXT   VcpuArray;
    volatile LONG   CompletedCount;
    volatile LONG   SuccessCount;
    BOOLEAN         IsVirtualize;
} BROADCAST_CONTEXT, *PBROADCAST_CONTEXT;

static
VOID
BroadcastiDpcRoutine(
    _In_     PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
    )
{
    PBROADCAST_CONTEXT Ctx;
    UINT32 CpuIndex;
    PVCPU_CONTEXT Vcpu;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    Ctx = (PBROADCAST_CONTEXT)DeferredContext;
    CpuIndex = KeGetCurrentProcessorNumberEx(NULL);
    Vcpu = &Ctx->VcpuArray[CpuIndex];

    if (Ctx->IsVirtualize)
    {
        /*
         * VirtualizeCpu sets Vcpu->Virtualized internally (after
         * RtlCaptureContext). On AMD, VMRUN makes the guest resume
         * inside VirtualizeCpu which returns here - so the DPC
         * completes normally once the guest is running.
         *
         * Increment AFTER VirtualizeCpu returns so the caller doesn't
         * see completion while CPUs are still setting up.
         */
        NTSTATUS VirtStatus = SvmVirtualizeCpu(Vcpu);

        if (NT_SUCCESS(VirtStatus))
        {
            InterlockedIncrement(&Ctx->SuccessCount);
        }
        InterlockedIncrement(&Ctx->CompletedCount);
    }
    else
    {
        if (Vcpu->Virtualized)
        {
            SvmTerminateCpu(Vcpu);
            Vcpu->Virtualized = FALSE;
            InterlockedIncrement(&Ctx->SuccessCount);
        }
    }

    if (!Ctx->IsVirtualize)
    {
        InterlockedIncrement(&Ctx->CompletedCount);
    }
}

NTSTATUS
BroadcastVirtualize(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    )
{
    BROADCAST_CONTEXT Ctx;
    PKDPC DpcArray;
    UINT32 i;

    Ctx.VcpuArray      = VcpuArray;
    Ctx.CompletedCount  = 0;
    Ctx.SuccessCount    = 0;
    Ctx.IsVirtualize    = TRUE;

    DpcArray = (PKDPC)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED,
                    CpuCount * sizeof(KDPC),
                    HV_POOL_TAG
                    );

    if (DpcArray == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (i = 0; i < CpuCount; i++)
    {
        PROCESSOR_NUMBER ProcNum;

        KeInitializeDpc(&DpcArray[i], BroadcastiDpcRoutine, &Ctx);
        KeSetImportanceDpc(&DpcArray[i], HighImportance);
        KeGetProcessorNumberFromIndex(i, &ProcNum);
        KeSetTargetProcessorDpcEx(&DpcArray[i], &ProcNum);
        KeInsertQueueDpc(&DpcArray[i], NULL, NULL);
    }

    while (InterlockedCompareExchange(&Ctx.CompletedCount, 0, 0) < (LONG)CpuCount)
        _mm_pause();

    ExFreePoolWithTag(DpcArray, HV_POOL_TAG);

    HvLog("BroadcastVirtualize: %ld / %u CPUs entered backend\n",
          Ctx.SuccessCount, CpuCount);

    return STATUS_SUCCESS;
}

VOID
BroadcastTerminate(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    )
{
    BROADCAST_CONTEXT Ctx;
    PKDPC DpcArray;
    UINT32 i;

    Ctx.VcpuArray      = VcpuArray;
    Ctx.CompletedCount  = 0;
    Ctx.SuccessCount    = 0;
    Ctx.IsVirtualize    = FALSE;

    DpcArray = (PKDPC)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED,
                    CpuCount * sizeof(KDPC),
                    HV_POOL_TAG
                    );

    if (DpcArray == NULL)
    {
        HvLog("BroadcastTerminate: failed to allocate DPC array\n");
        return;
    }

    for (i = 0; i < CpuCount; i++)
    {
        PROCESSOR_NUMBER ProcNum;

        KeInitializeDpc(&DpcArray[i], BroadcastiDpcRoutine, &Ctx);
        KeSetImportanceDpc(&DpcArray[i], HighImportance);
        KeGetProcessorNumberFromIndex(i, &ProcNum);
        KeSetTargetProcessorDpcEx(&DpcArray[i], &ProcNum);
        KeInsertQueueDpc(&DpcArray[i], NULL, NULL);
    }

    while (InterlockedCompareExchange(&Ctx.CompletedCount, 0, 0) < (LONG)CpuCount)
        _mm_pause();

    ExFreePoolWithTag(DpcArray, HV_POOL_TAG);

    HvLog("BroadcastTerminate: %ld / %u CPUs devirtualized\n",
          Ctx.SuccessCount, CpuCount);
}
