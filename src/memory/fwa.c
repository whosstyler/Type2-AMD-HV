/**
 * @file fwa.c
 * @brief Firmware Wasted Allocator implementation.
 *
 * Credits: Steven Richter (Hime7864) - https://github.com/Hime7864
 *
 * Scans gaps between Windows physical memory ranges to find zeroed
 * pages that are real DRAM but invisible to the OS memory manager.
 * Provides a bump allocator over the discovered regions.
 */
#include "fwa.h"
#include "../util/log.h"

FWA_CONTEXT g_Fwa = { 0 };

static
BOOLEAN
FwaiIsZeroPage(
    _In_ PVOID Va
    )
{
    UINT64 *Ptr = (UINT64 *)Va;
    UINT32 i;

    for (i = 0; i < PAGE_SIZE / sizeof(UINT64); i++)
    {
        if (Ptr[i] != 0)
            return FALSE;
    }
    return TRUE;
}

NTSTATUS
FwaInitialize(
    VOID
    )
{
    PHYSICAL_MEMORY_RANGE *Pmr;
    PHYSICAL_MEMORY_RANGE *Entry;

    if (g_Fwa.Initialized)
        return STATUS_ALREADY_REGISTERED;

    RtlZeroMemory(&g_Fwa, sizeof(g_Fwa));

    Pmr = MmGetPhysicalMemoryRanges();
    if (Pmr == NULL)
    {
        HvLog("FwaInitialize: MmGetPhysicalMemoryRanges returned NULL\n");
        return STATUS_UNSUCCESSFUL;
    }

    /*
     * Skip the first two ranges - they typically cover low memory
     * (< 1 MB legacy area) and the main RAM block.  Gaps between
     * subsequent ranges are where firmware-wasted memory lives.
     */
    Entry = Pmr + 2;

    while (TRUE)
    {
        UINT64 Low, High, GapSize, Rva;
        UINT64 Current, StartRva;

        if (Entry[0].NumberOfBytes.QuadPart == 0)
            break;
        if (Entry[1].NumberOfBytes.QuadPart == 0)
            break;

        High = Entry[1].BaseAddress.QuadPart - PAGE_SIZE;
        Low  = Entry[0].BaseAddress.QuadPart +
               Entry[0].NumberOfBytes.QuadPart + PAGE_SIZE;

        if (High <= Low)
        {
            Entry++;
            continue;
        }

        /*
         * Reject gaps that overlap the conventional 32-bit PCI MMIO
         * aperture (3-4 GB). Reading device control registers via
         * MmMapIoSpace can have side effects (counters, FIFOs, ACKs)
         * and "reads zero" doesn't prove DRAM.  Belt-and-suspenders on
         * top of the Pmr+2 skip above.
         */
        if (Low < FWA_MMIO_APERTURE_HIGH && High > FWA_MMIO_APERTURE_LOW)
        {
            HvLog("FwaInitialize: skipping MMIO-overlapping gap "
                  "0x%llX..0x%llX\n", Low, High);
            Entry++;
            continue;
        }

        GapSize = High - Low;
        if (GapSize > FWA_MAX_GAP_SIZE)
            GapSize = FWA_MAX_GAP_SIZE;

        Rva = (UINT64)MmMapIoSpace(
            *(PHYSICAL_ADDRESS *)&Low, (SIZE_T)GapSize, MmNonCached);

        if (Rva == 0)
        {
            Entry++;
            continue;
        }

        HvLog("FwaInitialize: scanning gap PA=0x%llX size=0x%llX\n",
              Low, GapSize);

        StartRva = 0;

        for (Current = Rva; Current < Rva + GapSize; Current += PAGE_SIZE)
        {
            if (FwaiIsZeroPage((PVOID)Current))
            {
                if (StartRva == 0)
                    StartRva = Current;
            }
            else
            {
                if (g_Fwa.RangeCount < FWA_MAX_RANGES &&
                    StartRva != 0 &&
                    (Current - StartRva) >= FWA_MIN_RANGE_SIZE)
                {
                    g_Fwa.Ranges[g_Fwa.RangeCount].BaseAddress.QuadPart =
                        (StartRva - Rva) + Low;
                    g_Fwa.Ranges[g_Fwa.RangeCount].NumberOfBytes.QuadPart =
                        Current - StartRva;
                    HvLog("FwaInitialize:   range[%llu] PA=0x%llX "
                          "size=0x%llX\n",
                          g_Fwa.RangeCount,
                          (UINT64)g_Fwa.Ranges[g_Fwa.RangeCount].BaseAddress.QuadPart,
                          (UINT64)g_Fwa.Ranges[g_Fwa.RangeCount].NumberOfBytes.QuadPart);
                    g_Fwa.RangeCount++;
                }
                StartRva = 0;

                /*
                 * If we hit a PE image (MZ + AMD64), skip past it and
                 * keep scanning the rest of this gap.  Earlier code
                 * (a) read only the low byte of e_lfanew (LONG at +0x3C),
                 *     truncating any non-trivial DOS stub to garbage, and
                 * (b) aborted the entire FWA scan as soon as any PE was
                 *     found in any gap.  Both are wrong: EFI runtime
                 *     regions routinely contain multiple PE images with
                 *     usable zeroed slack between them.
                 */
                if (*(UINT16 *)Current == 0x5A4D)      /* 'MZ' */
                {
                    UINT32 HdrOffset = *(UINT32 *)(Current + 0x3C);

                    /*
                     * Bounds-check e_lfanew before dereferencing - must
                     * leave room for at least the COFF header (+24) and
                     * SizeOfImage (at OptionalHeader +0x38 for PE32+).
                     */
                    if (HdrOffset < PAGE_SIZE - 0x60 &&
                        *(UINT16 *)(Current + HdrOffset + 4) == 0x8664)
                    {
                        UINT32 SizeOfImage =
                            *(UINT32 *)(Current + HdrOffset + 0x50);
                        UINT64 ImagePages =
                            (SizeOfImage + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

                        /* Sanity: cap at remaining gap size so a bogus
                         * SizeOfImage can't make Current overflow. */
                        if (ImagePages == 0 || ImagePages > (Rva + GapSize - Current))
                            ImagePages = PAGE_SIZE;

                        /* -PAGE_SIZE because the for-loop adds one. */
                        Current += ImagePages - PAGE_SIZE;
                    }
                }
            }
        }

        /* Capture trailing zeroed region */
        if (g_Fwa.RangeCount < FWA_MAX_RANGES &&
            StartRva != 0 &&
            (Current - StartRva) >= FWA_MIN_RANGE_SIZE)
        {
            g_Fwa.Ranges[g_Fwa.RangeCount].BaseAddress.QuadPart =
                (StartRva - Rva) + Low;
            g_Fwa.Ranges[g_Fwa.RangeCount].NumberOfBytes.QuadPart =
                Current - StartRva;
            HvLog("FwaInitialize:   range[%llu] PA=0x%llX size=0x%llX (tail)\n",
                  g_Fwa.RangeCount,
                  (UINT64)g_Fwa.Ranges[g_Fwa.RangeCount].BaseAddress.QuadPart,
                  (UINT64)g_Fwa.Ranges[g_Fwa.RangeCount].NumberOfBytes.QuadPart);
            g_Fwa.RangeCount++;
        }

        MmUnmapIoSpace((PVOID)Rva, (SIZE_T)GapSize);

        Entry++;
    }

    ExFreePool(Pmr);

    g_Fwa.Initialized = TRUE;

    HvLog("FwaInitialize: found %llu ranges, %u total pages (%u MB)\n",
          g_Fwa.RangeCount, FwaPagesTotal(),
          (FwaPagesTotal() * PAGE_SIZE) >> 20);

    return STATUS_SUCCESS;
}

VOID
FwaCleanup(
    _In_ BOOLEAN ZeroMemory
    )
{
    UINT64 i, Idx;

    if (!g_Fwa.Initialized || g_Fwa.RangeCount == 0)
        return;

    Idx = 0;

    for (i = 0; i < g_Fwa.RangeCount; i++)
    {
        UINT64 RangeBase = g_Fwa.Ranges[i].BaseAddress.QuadPart;
        UINT64 RangeSize = g_Fwa.Ranges[i].NumberOfBytes.QuadPart;
        UINT64 RangePages = RangeSize >> 12;

        if (Idx + RangePages > g_Fwa.PageIndex)
        {
            UINT64 UsedInBlock = g_Fwa.PageIndex - Idx;
            SIZE_T MapSize = (SIZE_T)(UsedInBlock << 12);

            if (MapSize > 0)
            {
                PVOID Va = MmMapIoSpace(
                    *(PHYSICAL_ADDRESS *)&RangeBase, MapSize, MmNonCached);

                if (Va != NULL)
                {
                    if (ZeroMemory)
                        RtlZeroMemory(Va, MapSize);
                    MmUnmapIoSpace(Va, MapSize);
                }
            }
            break;
        }
        else
        {
            PVOID Va = MmMapIoSpace(
                *(PHYSICAL_ADDRESS *)&RangeBase, (SIZE_T)RangeSize, MmNonCached);

            if (Va != NULL)
            {
                if (ZeroMemory)
                    RtlZeroMemory(Va, (SIZE_T)RangeSize);
                MmUnmapIoSpace(Va, (SIZE_T)RangeSize);
            }
            Idx += RangePages;
        }
    }

    g_Fwa.PageIndex = 0;
    g_Fwa.RangeCount = 0;
    g_Fwa.Initialized = FALSE;
}

UINT32
FwaPagesFree(
    VOID
    )
{
    return FwaPagesTotal() - (UINT32)g_Fwa.PageIndex;
}

UINT32
FwaPagesTotal(
    VOID
    )
{
    UINT32 Total = 0;
    UINT64 i;

    if (!g_Fwa.Initialized)
        return 0;

    for (i = 0; i < g_Fwa.RangeCount; i++)
    {
        Total += (UINT32)(g_Fwa.Ranges[i].NumberOfBytes.QuadPart >> 12);
    }

    return Total;
}

PHYSICAL_ADDRESS
FwaReservePages(
    _In_ SIZE_T PageCount
    )
{
    PHYSICAL_ADDRESS Result;
    UINT64 Idx, i;

    Result.QuadPart = 0;

    if (!g_Fwa.Initialized || g_Fwa.RangeCount == 0 || PageCount == 0)
        return Result;

    Idx = 0;

    for (i = 0; i < g_Fwa.RangeCount; i++)
    {
        UINT64 RangeBase  = g_Fwa.Ranges[i].BaseAddress.QuadPart;
        UINT64 RangePages = g_Fwa.Ranges[i].NumberOfBytes.QuadPart >> 12;

        if (Idx + RangePages > g_Fwa.PageIndex)
        {
            UINT64 BlockOffset = g_Fwa.PageIndex - Idx;
            UINT64 PagesLeft   = RangePages - BlockOffset;

            if (PagesLeft >= PageCount)
            {
                g_Fwa.PageIndex += PageCount;
                Result.QuadPart = (LONGLONG)(RangeBase + (BlockOffset << 12));
                return Result;
            }

            g_Fwa.PageIndex += PagesLeft;
            Idx += RangePages;
        }
        else
        {
            Idx += RangePages;
        }
    }

    return Result;
}

PVOID
FwaReserveAndMap(
    _In_ SIZE_T PageCount
    )
{
    PHYSICAL_ADDRESS Pa;
    PVOID Va;

    Pa = FwaReservePages(PageCount);
    if (Pa.QuadPart == 0)
        return NULL;

    Va = MmMapIoSpace(Pa, PageCount * PAGE_SIZE, MmCached);
    if (Va == NULL)
    {
        HvLog("FwaReserveAndMap: MmMapIoSpace failed for PA 0x%llX (%llu pages)\n",
              Pa.QuadPart, (UINT64)PageCount);
        return NULL;
    }

    RtlZeroMemory(Va, PageCount * PAGE_SIZE);
    return Va;
}
