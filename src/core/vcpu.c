/**
 * @file vcpu.c
 * @brief VCPU allocation and teardown.
 */
#include "vcpu.h"
#include "../util/util.h"
#include "../util/log.h"

NTSTATUS
VcpuAllocateAll(
    _In_  UINT32 CpuCount,
    _Out_ PVCPU_CONTEXT *VcpuArray
    )
{
    PVCPU_CONTEXT Array;
    UINT32 i;

    *VcpuArray = NULL;

    Array = (PVCPU_CONTEXT)UtilAllocatePool(
                CpuCount * sizeof(VCPU_CONTEXT)
                );

    if (Array == NULL)
    {
        HvLog("VcpuAllocateAll: failed to allocate VCPU array\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; i < CpuCount; i++)
    {
        Array[i].CpuIndex = i;

        /*
         * VMM stack - 32 KB per CPU, used as HOST_RSP (Intel)
         * or the host stack for the VMRUN loop (AMD).
         */
        Array[i].VmmStackBase = UtilAllocatePool(VMM_STACK_SIZE);

        if (Array[i].VmmStackBase == NULL)
        {
            HvLog("VcpuAllocateAll: failed to allocate VMM stack for CPU %u\n", i);
            VcpuFreeAll(Array, CpuCount);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    *VcpuArray = Array;

    HvLog("VcpuAllocateAll: allocated %u VCPUs\n", CpuCount);
    return STATUS_SUCCESS;
}

VOID
VcpuFreeAll(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    )
{
    UINT32 i;

    if (VcpuArray == NULL)
    {
        return;
    }

    for (i = 0; i < CpuCount; i++)
    {
        UtilFreePool(VcpuArray[i].VmmStackBase);
        VcpuArray[i].VmmStackBase = NULL;
    }

    UtilFreePool(VcpuArray);
}
