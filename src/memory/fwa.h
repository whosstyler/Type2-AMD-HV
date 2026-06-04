/**
 * @file fwa.h
 * @brief Firmware Wasted Allocator - uses physical memory gaps between
 *        Windows-managed ranges as a hypervisor allocation pool.
 *
 * Credits: Steven Richter (Hime7864) - https://github.com/Hime7864
 *
 * Windows only manages physical ranges reported by firmware via
 * MmGetPhysicalMemoryRanges().  Between those ranges lie gaps - some
 * of which are real DRAM that the OS never touches (typically EFI
 * runtime/loader regions that survived ExitBootServices).  FWA scans
 * those gaps, finds zeroed regions that look like real DRAM, and
 * exposes a bump allocator over them.  Memory obtained from FWA is
 * invisible to every Windows memory-manager API.
 *
 * Caveat: gap memory is not always DRAM - it can also be MMIO,
 * unmapped address space, or device-reserved regions. The scanner
 * tries to filter those out but heuristically; do not assume FWA
 * pages are usable until they have been written and read back.
 */
#pragma once

#include <ntddk.h>

#define FWA_MAX_RANGES      31
#define FWA_MAX_GAP_SIZE    0x40000000ULL   /* 1 GB cap per gap scan */
#define FWA_MIN_RANGE_SIZE  0x200000ULL     /* only keep ranges >= 2 MB */

/*
 * Conventional 32-bit PCI MMIO aperture / firmware-fixed region -
 * any candidate gap overlapping this range is rejected, regardless of
 * whether it reads back as zero. MMIO reads can have side effects on
 * real device registers (counters, FIFOs, interrupt acks).
 */
#define FWA_MMIO_APERTURE_LOW   0xC0000000ULL
#define FWA_MMIO_APERTURE_HIGH  0x100000000ULL  /* 4 GB */

typedef struct _FWA_CONTEXT {
    PHYSICAL_MEMORY_RANGE   Ranges[FWA_MAX_RANGES];
    UINT64                  RangeCount;
    UINT64                  PageIndex;      /* bump-allocator cursor (pages) */
    BOOLEAN                 Initialized;
} FWA_CONTEXT, *PFWA_CONTEXT;

extern FWA_CONTEXT g_Fwa;

NTSTATUS            FwaInitialize(VOID);
VOID                FwaCleanup(_In_ BOOLEAN ZeroMemory);
UINT32              FwaPagesFree(VOID);
UINT32              FwaPagesTotal(VOID);
PHYSICAL_ADDRESS    FwaReservePages(_In_ SIZE_T PageCount);
PVOID               FwaReserveAndMap(_In_ SIZE_T PageCount);
