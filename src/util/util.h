/**
 * @file util.h
 * @brief Utility functions - PA/VA conversion, segment helpers, allocation.
 */
#pragma once

#include "../cpu/ia32.h"
#include "../memory/fwa.h"

FORCEINLINE
UINT64
UtilPaFromVa(
    _In_ PVOID VirtualAddress
    )
{
    return (UINT64)MmGetPhysicalAddress(VirtualAddress).QuadPart;
}

FORCEINLINE
PVOID
UtilVaFromPa(
    _In_ UINT64 PhysicalAddress
    )
{
    PHYSICAL_ADDRESS Pa;
    Pa.QuadPart = (LONGLONG)PhysicalAddress;
    return MmGetVirtualForPhysical(Pa);
}

FORCEINLINE
PVOID
UtilAllocateContiguousPages(
    _In_ SIZE_T PageCount
    )
{
    PHYSICAL_ADDRESS Low, High, Skip;
    PVOID Buffer;

    Low.QuadPart  = 0;
    High.QuadPart = -1LL;
    Skip.QuadPart = 0;

    Buffer = MmAllocateContiguousMemorySpecifyCache(
                PageCount * PAGE_SIZE,
                Low,
                High,
                Skip,
                MmCached
                );

    if (Buffer != NULL)
    {
        RtlZeroMemory(Buffer, PageCount * PAGE_SIZE);
    }

    return Buffer;
}

FORCEINLINE
VOID
UtilFreeContiguousPages(
    _In_ PVOID Buffer
    )
{
    if (Buffer != NULL)
    {
        MmFreeContiguousMemory(Buffer);
    }
}

/*
 * FwaAlloc: tries the Firmware-Wasted-Allocator first (invisible to
 * Windows' memory manager), falls back to MmAllocateContiguousMemory*
 * if FWA is exhausted or wasn't initialized. Callers must NOT call
 * UtilFreeContiguousPages on the result when FWA backed it - FWA
 * memory is reclaimed in bulk via FwaCleanup. Check g_Fwa.Initialized
 * to know which path was taken.
 */
FORCEINLINE
PVOID
FwaAlloc(
    _In_ SIZE_T PageCount
    )
{
    PVOID Buffer;

    Buffer = FwaReserveAndMap(PageCount);
    if (Buffer != NULL)
        return Buffer;

    return UtilAllocateContiguousPages(PageCount);
}

FORCEINLINE
PVOID
UtilAllocatePool(
    _In_ SIZE_T Size
    )
{
    PVOID Buffer;

    Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, HV_POOL_TAG);

    return Buffer;
}

FORCEINLINE
VOID
UtilFreePool(
    _In_ PVOID Buffer
    )
{
    if (Buffer != NULL)
    {
        ExFreePoolWithTag(Buffer, HV_POOL_TAG);
    }
}

FORCEINLINE
UINT64
UtilSegmentDescriptorBase(
    _In_ PSEGMENT_DESCRIPTOR_32 Descriptor
    )
{
    UINT64 Base;

    Base = (UINT64)Descriptor->BaseLow |
           ((UINT64)Descriptor->BaseMid << 16) |
           ((UINT64)Descriptor->BaseHigh << 24);

    /*
     * If this is a system segment (TSS/LDT), it is a 16-byte descriptor
     * in long mode and the next 4 bytes contain the upper 32 bits of the base.
     */
    if (!Descriptor->System)
    {
        PSEGMENT_DESCRIPTOR_64 Desc64 = (PSEGMENT_DESCRIPTOR_64)Descriptor;
        Base |= ((UINT64)Desc64->BaseUpper << 32);
    }

    return Base;
}

FORCEINLINE
UINT32
UtilSegmentDescriptorLimit(
    _In_ PSEGMENT_DESCRIPTOR_32 Descriptor
    )
{
    UINT32 Limit;

    Limit = (UINT32)Descriptor->LimitLow | ((UINT32)Descriptor->LimitHigh << 16);

    if (Descriptor->Granularity)
    {
        Limit = (Limit << 12) | 0xFFF;
    }

    return Limit;
}

FORCEINLINE
UINT32
UtilSegmentDescriptorAccessRights(
    _In_ PSEGMENT_DESCRIPTOR_32 Descriptor
    )
{
    UINT32 Ar;

    Ar = (Descriptor->Flags >> 8) & 0xF0FF;

    if (Ar == 0)
    {
        Ar = 0x10000; /* unusable */
    }

    return Ar;
}
