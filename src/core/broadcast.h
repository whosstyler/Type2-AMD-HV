/**
 * @file broadcast.h
 * @brief Multi-processor DPC broadcast for virtualize/terminate.
 */
#pragma once

#include "vcpu.h"

/**
 * Issue a DPC on every logical processor to virtualize it.
 * Each DPC calls SvmVirtualizeCpu for its CPU.
 */
NTSTATUS
BroadcastVirtualize(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    );

/**
 * Issue a DPC on every logical processor to devirtualize it.
 * Each DPC calls SvmTerminateCpu for its CPU.
 */
VOID
BroadcastTerminate(
    _In_ PVCPU_CONTEXT VcpuArray,
    _In_ UINT32 CpuCount
    );
