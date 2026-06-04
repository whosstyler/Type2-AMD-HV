/**
 * @file npt.h
 * @brief AMD Nested Page Table (NPT) - dual-table design with 2MB pages
 *        and on-demand 4KB splitting for hook support.
 *
 * Two identical RWX identity maps are built at init:
 *   - npt_main  (index 0): RWX everywhere. Hooked pages get Present=0.
 *   - npt_hooks (index 1): RWX everywhere. Hooked pages have the shadow PFN.
 *
 * AMD has no execute-only pages, so we can't do a clean read/execute split.
 * Instead, Present=0 on npt_main forces a #NPF which swaps NCR3 to
 * npt_hooks where the shadow page is RWX.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - Nested paging overview:         AMD APM Vol 2, §15.25 (p.493).
 *   - NPT entry format (long mode):   AMD APM Vol 2, §5.3 (p.130) - same as
 *                                     host page tables (PML4E, PDPTE, PDE, PTE).
 *   - NPT enabling:                   AMD APM Vol 2, §15.25.3 (p.495) - set
 *                                     NP_ENABLE in VMCB NpControl.
 *   - NPT fault ordering:             AMD APM Vol 2, §15.25.6 (p.496).
 *   - EXITINFO1 for #VMEXIT(NPF):     AMD APM Vol 2, §15.25.6 / p.497-498.
 *                                     bit 32 = FinalGpaFault, bit 33 = GuestPtWalkFault.
 */
#pragma once

#include "../../cpu/ia32.h"
#include "../../memory/mtrr.h"

#pragma warning(push)
#pragma warning(disable : 4201)

/*
 * NPT PML4 entry - AMD APM Vol 2, Figure 5-19 (p.133).
 */
typedef union _NPT_PML4E {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Ignored1             : 1;
        UINT64 Reserved1            : 1;
        UINT64 Ignored2             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved2            : 4;
        UINT64 Ignored3             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} NPT_PML4E, *PNPT_PML4E;

typedef union _NPT_PDPTE {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Ignored1             : 1;
        UINT64 Reserved1            : 1;
        UINT64 Ignored2             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved2            : 4;
        UINT64 Ignored3             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} NPT_PDPTE, *PNPT_PDPTE;

typedef union _NPT_PDE_2MB {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;
        UINT64 LargePage            : 1;    /* must be 1 for 2MB */
        UINT64 Global               : 1;
        UINT64 Ignored1             : 3;
        UINT64 Pat                  : 1;
        UINT64 Reserved1            : 8;
        UINT64 PageFrameNumber      : 27;   /* PA >> 21 for 2MB page */
        UINT64 Reserved2            : 4;
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} NPT_PDE_2MB, *PNPT_PDE_2MB;

typedef union _NPT_PDE_4KB {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Ignored1             : 1;
        UINT64 MustBeZero           : 1;    /* 0 = points to PT */
        UINT64 Ignored2             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved1            : 4;
        UINT64 Ignored3             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} NPT_PDE_4KB, *PNPT_PDE_4KB;

typedef union _NPT_PTE {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;
        UINT64 Pat                  : 1;
        UINT64 Global               : 1;
        UINT64 Ignored1             : 3;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved1            : 4;
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} NPT_PTE, *PNPT_PTE;

typedef union _NPT_ADDRESS {
    UINT64 Value;
    struct {
        UINT64 Offset       : 12;
        UINT64 PtIndex      : 9;
        UINT64 PdIndex      : 9;
        UINT64 PdptIndex    : 9;
        UINT64 Pml4Index    : 9;
        UINT64 Reserved     : 16;
    };
} NPT_ADDRESS;

#define NPT_PML4E_COUNT         512
#define NPT_PDPTE_COUNT         512
#define NPT_PDE_COUNT           512
#define NPT_PTE_COUNT           512

/*
 * Free page pool for 2MB -> 4KB splits.
 * Each split consumes one 4KB page (512 PTEs).
 * 4096 pages = supports 4096 simultaneous 2MB splits.
 */
#define NPT_FREE_PAGE_COUNT     4096

/*
 * Direct-mapped hash table size for PT-physical-page -> PT-VA lookups
 * in NptGetPte. Chosen 4x larger than NPT_FREE_PAGE_COUNT to keep
 * collision probability negligible for typical hook counts.
 */
#define NPT_PT_HASH_BUCKETS     (NPT_FREE_PAGE_COUNT * 4)
#define NPT_PT_HASH_MASK        (NPT_PT_HASH_BUCKETS - 1)
#define NPT_PT_HASH_SIZE        NPT_PT_HASH_BUCKETS

/* Dual page table indices */
#define NPT_TABLE_MAIN          0
#define NPT_TABLE_HOOKS         1
#define NPT_TABLE_COUNT         2

/*
 * Each set covers 512 GB (1 PML4 entry) using 2MB pages:
 *   PML4[0] -> PDPT[512] -> PDE[512][512] (2MB large pages)
 *
 * For hooking, individual PDEs are split into 512 x 4KB PTEs using
 * pages from the free pool.
 */

typedef struct _NPT_TABLE_SET {
    DECLSPEC_ALIGN(PAGE_SIZE) NPT_PML4E   Pml4[NPT_PML4E_COUNT];
    DECLSPEC_ALIGN(PAGE_SIZE) NPT_PDPTE   Pdpt[NPT_PDPTE_COUNT];
    DECLSPEC_ALIGN(PAGE_SIZE) NPT_PDE_2MB Pde[NPT_PDPTE_COUNT][NPT_PDE_COUNT];
    UINT64 Ncr3;
} NPT_TABLE_SET, *PNPT_TABLE_SET;

typedef struct _NPT_CONTEXT {
    NPT_TABLE_SET  Sets[NPT_TABLE_COUNT];

    /* Pre-allocated 4KB pages for PDE splits */
    PVOID   FreePageVa[NPT_FREE_PAGE_COUNT];
    UINT64  FreePagePa[NPT_FREE_PAGE_COUNT];
    volatile LONG64 FreePagesUsed;

    /*
     * Direct-mapped hash from PT-physical-page to PT-virtual-address.
     * Lookup key:  hash(PA) = (PA >> 12) & NPT_PT_HASH_MASK.
     * Slot stores the VA the CPU can use, and the PA for collision
     * verification. Empty slots have Pa=0.
     *
     * Replaces the linear scan in NptGetPte, which was an observable
     * timing leak (loop count varied with FreePagesUsed).
     */
    struct {
        UINT64  Pa;
        PVOID   Va;
    } PtHash[NPT_PT_HASH_SIZE];

    /* Dummy page: zeroed, used for hiding hypervisor memory */
    PVOID   DummyPageVa;
    UINT64  DummyPagePa;

    /* TRUE if allocated via FWA - skip MmFreeContiguousMemory on teardown */
    BOOLEAN FwaBacked;
} NPT_CONTEXT, *PNPT_CONTEXT;

typedef union _NPT_EXITINFO1 {
    UINT64 Value;
    struct {
        UINT64 Present          : 1;    /* 0 = not present, 1 = protection fault */
        UINT64 ReadWrite        : 1;    /* 1 = write fault */
        UINT64 User             : 1;    /* 1 = user-mode access (always 1 for NPT) */
        UINT64 ReservedBits     : 1;    /* 1 = reserved bit set in PTE */
        UINT64 Execute          : 1;    /* 1 = instruction fetch fault (ID) */
        UINT64 Reserved1        : 27;
        UINT64 FinalGpaFault    : 1;    /* bit 32: fault translating final guest PA */
        UINT64 GuestPtWalkFault : 1;    /* bit 33: fault translating guest page table */
        UINT64 Reserved2        : 30;
    };
} NPT_EXITINFO1;

NTSTATUS
NptAllocateAndBuild(
    _In_  PMTRR_STATE MtrrState,
    _Out_ PNPT_CONTEXT *Context,
    _Out_ UINT64 *Ncr3
    );

VOID
NptFree(
    _In_ PNPT_CONTEXT Context
    );

/**
 * Split a 2MB PDE into 512 x 4KB PTEs.
 * Returns the PTE for the faulting 4KB page, or NULL on failure.
 */
PNPT_PTE
NptSplitPde(
    _In_ PNPT_CONTEXT Npt,
    _In_ PNPT_PDE_2MB Pde2mb,
    _In_ BOOLEAN ExecuteEnabled
    );

/**
 * Walk NPT and return the 4KB PTE for a given GPA.
 * If force_split is TRUE and the PDE is still 2MB, splits it first.
 * Returns NULL if the GPA is outside the mapped range or split fails.
 */
PNPT_PTE
NptGetPte(
    _In_ PNPT_TABLE_SET TableSet,
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 GuestPhysicalAddress,
    _In_ BOOLEAN ForceSplit,
    _In_ BOOLEAN ExecuteEnabled
    );

/**
 * On-demand page assignment for unmapped GPAs.
 * Used by the #NPF handler when valid == 0.
 */
PNPT_PTE
NptAssignPte(
    _In_ PNPT_TABLE_SET TableSet,
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 GuestPhysicalAddress,
    _In_ BOOLEAN Present,
    _In_ BOOLEAN Writable,
    _In_ BOOLEAN ExecuteEnabled
    );

#pragma warning(pop)
