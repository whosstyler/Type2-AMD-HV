/**
 * @file npt.c
 * @brief AMD NPT dual-table construction with 2MB pages and 4KB split support.
 *
 * Builds two identity-mapped page table sets covering 512 GB each:
 *   - Set 0 (npt_main):  all pages RWX (execute enabled)
 *   - Set 1 (npt_hooks): all pages RWX (execute enabled)
 *
 * On hook installation, individual 2MB PDEs are split into 512 x 4KB PTEs
 * so permissions can be controlled at page granularity.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - NPT entry formats:         Vol 2 §5.3 (long mode paging) - NPT walks
 *                                use the same PML4/PDPT/PDE/PTE formats as
 *                                host page tables (Vol 2 §15.25.5 p.496).
 *   - 2MB PDE format:            Vol 2 Figure 5-25 (p.135) - LargePage=PS bit 7,
 *                                PFN at bits 20:0 of the 2MB-aligned PA.
 *   - Nested Paging enable:      Vol 2 §15.25.3 p.495.
 *   - #VMEXIT(NPF) EXITINFO1:    Vol 2 §15.25.6 p.497 - bit 32 = final GPA
 *                                fault, bit 33 = guest PT walk fault.
 */
#include "npt.h"
#include "../../util/util.h"
#include "../../util/log.h"

#include <intrin.h>

/*
 * Build one NPT set: PML4[0] -> PDPT -> 512 PDEs of 2MB large pages.
 * Each 2MB PDE is the leaf (no PT) until a hook needs to split it
 * (see NptSplitPde).
 *
 * Per Vol 2 §5.3 p.130: long-mode page translation uses 4-level tables,
 * 2MB large pages use the PS=1 bit in the PDE. The 2MB PFN is bits
 * 51:21 of the entry (i.e. PA >> 21).
 */
static
VOID
NptiPrepareTableSet(
    _Inout_ PNPT_TABLE_SET Set,
    _In_    BOOLEAN ExecuteEnabled
    )
{
    INT32 PdptIdx;
    INT32 PdeIdx;
    UINT64 PdptPa;

    RtlZeroMemory(Set->Pml4, sizeof(Set->Pml4));
    RtlZeroMemory(Set->Pdpt, sizeof(Set->Pdpt));
    RtlZeroMemory(Set->Pde,  sizeof(Set->Pde));

    /* PML4[0] -> PDPT */
    PdptPa = UtilPaFromVa(Set->Pdpt);
    Set->Pml4[0].Value          = 0;
    Set->Pml4[0].Present        = 1;
    Set->Pml4[0].ReadWrite      = 1;
    Set->Pml4[0].UserSupervisor = 1;
    Set->Pml4[0].PageFrameNumber = PdptPa >> 12;

    for (PdptIdx = 0; PdptIdx < NPT_PDPTE_COUNT; PdptIdx++)
    {
        UINT64 PdePa = UtilPaFromVa(&Set->Pde[PdptIdx][0]);

        /* PDPT[i] -> PD[i] */
        Set->Pdpt[PdptIdx].Value          = 0;
        Set->Pdpt[PdptIdx].Present        = 1;
        Set->Pdpt[PdptIdx].ReadWrite      = 1;
        Set->Pdpt[PdptIdx].UserSupervisor = 1;
        Set->Pdpt[PdptIdx].PageFrameNumber = PdePa >> 12;

        /* 512 x 2MB identity-mapped large pages */
        for (PdeIdx = 0; PdeIdx < NPT_PDE_COUNT; PdeIdx++)
        {
            UINT64 Pfn2mb = (UINT64)PdptIdx * 512 + PdeIdx;

            Set->Pde[PdptIdx][PdeIdx].Value          = 0;
            Set->Pde[PdptIdx][PdeIdx].Present        = 1;
            Set->Pde[PdptIdx][PdeIdx].ReadWrite      = 1;
            Set->Pde[PdptIdx][PdeIdx].UserSupervisor = 1;
            Set->Pde[PdptIdx][PdeIdx].LargePage      = 1;
            Set->Pde[PdptIdx][PdeIdx].PageFrameNumber = Pfn2mb;
            Set->Pde[PdptIdx][PdeIdx].ExecuteDisable = ExecuteEnabled ? 0 : 1;
        }
    }

    Set->Ncr3 = UtilPaFromVa(Set->Pml4);
}

NTSTATUS
NptAllocateAndBuild(
    _In_  PMTRR_STATE MtrrState,
    _Out_ PNPT_CONTEXT *Context,
    _Out_ UINT64 *Ncr3
    )
{
    PNPT_CONTEXT Npt;
    INT32 i;

    UNREFERENCED_PARAMETER(MtrrState);

    *Context = NULL;
    *Ncr3    = 0;

    /*
     * The NPT_CONTEXT is very large (two full sets of PML4+PDPT+PDE = ~1.5 GB
     * of VA mappings in the struct, plus free page pool). Allocate as a single
     * contiguous block for PA stability.
     */
    Npt = (PNPT_CONTEXT)FwaAlloc(
                (sizeof(NPT_CONTEXT) + PAGE_SIZE - 1) / PAGE_SIZE
                );

    if (Npt == NULL)
    {
        HvLog("NptAllocateAndBuild: allocation failed (need %llu bytes)\n",
              (UINT64)sizeof(NPT_CONTEXT));
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Npt->FreePagesUsed = 0;
    Npt->FwaBacked = g_Fwa.Initialized;

    /*
     * Zero the PT hash. The hash provides O(1) PFN->VA lookup for
     * NptGetPte, replacing the prior linear scan over the free page
     * pool. Vol 2 §15.25.5 p.496 - the CPU walks the NPT; software
     * bookkeeping for the page-table VA is purely an implementation
     * detail.
     */
    RtlZeroMemory(Npt->PtHash, sizeof(Npt->PtHash));

    /* Pre-allocate free pages for 2MB -> 4KB splits */
    for (i = 0; i < NPT_FREE_PAGE_COUNT; i++)
    {
        Npt->FreePageVa[i] = FwaAlloc(1);
        if (Npt->FreePageVa[i] == NULL)
        {
            HvLog("NptAllocateAndBuild: free page alloc failed at %d\n", i);
            /* Use what we have */
            break;
        }
        Npt->FreePagePa[i] = UtilPaFromVa(Npt->FreePageVa[i]);
    }

    HvLog("NptAllocateAndBuild: %d free pages allocated for splits\n", i);

    /* Allocate dummy page for hypervisor memory hiding */
    Npt->DummyPageVa = FwaAlloc(1);
    if (Npt->DummyPageVa != NULL)
    {
        RtlZeroMemory(Npt->DummyPageVa, PAGE_SIZE);
        Npt->DummyPagePa = UtilPaFromVa(Npt->DummyPageVa);

        /* Verify the dummy page is actually zeroed after write */
        if (*(volatile UINT64 *)Npt->DummyPageVa != 0)
        {
            HvLog("NptAllocateAndBuild: WARNING DummyPage not zeroed! val=0x%llX\n",
                  *(UINT64 *)Npt->DummyPageVa);
        }

        HvLog("NptAllocateAndBuild: DummyPage VA=%p PA=0x%llX\n",
              Npt->DummyPageVa, Npt->DummyPagePa);
    }

    /* Build both table sets:
     *   npt_main:  RWX - guest executes from here normally.
     *   npt_hooks: RW + NX on all 2MB pages - only specifically hooked/hidden
     *              PTEs have NX cleared after splitting.
     *
     * The dual-NCR3 scheme REQUIRES npt_hooks to be globally NX so that
     * execute faults on non-hooked pages bounce back to npt_main.
     * Without this, once you swap to npt_hooks you stay there forever
     * and the guest never returns to npt_main - breaking memory hiding
     * and causing triple faults on inconsistent page table state. */
    NptiPrepareTableSet(&Npt->Sets[NPT_TABLE_MAIN],  TRUE);   /* RWX */
    NptiPrepareTableSet(&Npt->Sets[NPT_TABLE_HOOKS], FALSE);  /* RW+NX */

    /*
     * Scatter NX=1 across NPT_MAIN at random PAs. A PTE walk that finds
     * an NX=1 page on what looks like executable code is suspicious;
     * adding 64 random decoys makes NX=1 uninformative - it might be a
     * real hook, or it might just be a decoy.
     *
     * Decoy faults are not in g_NptHooks[] (NptDispatchInterception
     * won't fire) and fall through to the standard NPF→swap path, so
     * they look identical to real hooks at the CPU level.
     *
     * The corresponding 2MB PDE in npt_hooks is also split and NX
     * cleared on all 512 PTEs - otherwise the post-swap instruction
     * would fault again (npt_hooks is globally NX) and we'd loop.
     * Vol 2 §5.3.2 p.132: NX is per-PTE; the CPU doesn't distinguish
     * intentional from incidental NX.
     */
    {
        UINT32 DecoyCount = 64;
        UINT32 Seed = (UINT32)(__rdtsc() ^ ((UINT64)Npt >> 32) ^ 0xA5A5A5A5);
        UINT32 d;

        for (d = 0; d < DecoyCount; d++)
        {
            UINT64 DecoyGpa = ((UINT64)Seed % NPT_PDE_COUNT) << 21;
            DecoyGpa |= ((UINT64)(Seed >> 9) % 512) << 12;
            Seed = Seed * 1103515245 + 12345;

            /*
             * npt_main: mark the PTE NX=1. NptAssignPte forces a split.
             */
            (VOID)NptAssignPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                                DecoyGpa, TRUE, TRUE, FALSE);

            /*
             * npt_hooks: split the same 2MB PDE, clear NX on all 512
             * PTEs so the post-swap instruction can execute.
             */
            {
                NPT_ADDRESS Addr;
                PNPT_PTE PteHooks;
                PNPT_PTE PtBase;
                INT32 k;

                Addr.Value = DecoyGpa;
                PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                                     DecoyGpa, TRUE, FALSE);
                if (PteHooks == NULL)
                    continue;

                PtBase = PteHooks - Addr.PtIndex;
                for (k = 0; k < 512; k++)
                    PtBase[k].ExecuteDisable = 0;
            }
        }
    }

    *Context = Npt;
    *Ncr3    = Npt->Sets[NPT_TABLE_MAIN].Ncr3;

    HvLog("NptAllocateAndBuild: main NCR3=0x%llX, hooks NCR3=0x%llX (512GB, 2MB pages)\n",
          Npt->Sets[NPT_TABLE_MAIN].Ncr3,
          Npt->Sets[NPT_TABLE_HOOKS].Ncr3);

    return STATUS_SUCCESS;
}

VOID
NptFree(
    _In_ PNPT_CONTEXT Context
    )
{
    INT32 i;

    if (Context == NULL)
        return;

    if (Context->FwaBacked)
    {
        /*
         * FWA-backed pages: unmap the VA mappings only.
         * The underlying physical memory is reclaimed by FwaCleanup.
         */
        for (i = 0; i < NPT_FREE_PAGE_COUNT; i++)
        {
            if (Context->FreePageVa[i] != NULL)
                MmUnmapIoSpace(Context->FreePageVa[i], PAGE_SIZE);
        }
        if (Context->DummyPageVa != NULL)
            MmUnmapIoSpace(Context->DummyPageVa, PAGE_SIZE);

        MmUnmapIoSpace(Context,
            ((sizeof(NPT_CONTEXT) + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE);
        return;
    }

    for (i = 0; i < NPT_FREE_PAGE_COUNT; i++)
    {
        if (Context->FreePageVa[i] != NULL)
            UtilFreeContiguousPages(Context->FreePageVa[i]);
    }

    if (Context->DummyPageVa != NULL)
        UtilFreeContiguousPages(Context->DummyPageVa);

    UtilFreeContiguousPages(Context);
}

/*
 *  NptSplitPde - split a 2MB PDE into 512 x 4KB PTEs.
 *
 * The split rewrites the PDE in place from large-page format to
 * pointer-to-PT format. Per Vol 2 §5.3.4 p.134 the 2MB PDE and the
 * 4KB PDE occupy the same table entry, with PS=0 indicating the
 * 4KB form (which holds a PFN pointing at a page table).
 *
 * The "build the new value in a local then 64-bit store" trick avoids
 * a transient Present=0 on the live PDE that other cores would see as
 * a spurious #NPF. (Vol 2 §15.25.5 p.496 - the CPU may speculatively
 * walk nested page tables.)
 */
PNPT_PTE
NptSplitPde(
    _In_ PNPT_CONTEXT Npt,
    _In_ PNPT_PDE_2MB Pde2mb,
    _In_ BOOLEAN ExecuteEnabled
    )
{
    LONG64 FreeIdx;
    PNPT_PTE Pt;
    PNPT_PDE_4KB Pde4kb;
    UINT64 BasePfn;
    INT32 i;

    if (!Pde2mb->LargePage)
        return NULL;    /* already split */

    FreeIdx = InterlockedIncrement64(&Npt->FreePagesUsed) - 1;

    if (FreeIdx >= NPT_FREE_PAGE_COUNT || Npt->FreePageVa[FreeIdx] == NULL)
    {
        InterlockedDecrement64(&Npt->FreePagesUsed);
        HvLog("NptSplitPde: out of free pages\n");
        return NULL;
    }

    Pt = (PNPT_PTE)Npt->FreePageVa[FreeIdx];
    BasePfn = Pde2mb->PageFrameNumber << 9;     /* 2MB PFN -> 4KB PFN base */

    /* Fill 512 x 4KB PTEs preserving the 2MB page's attributes */
    for (i = 0; i < 512; i++)
    {
        Pt[i].Value         = 0;
        Pt[i].Present       = 1;
        Pt[i].ReadWrite     = 1;
        Pt[i].UserSupervisor = 1;
        Pt[i].PageFrameNumber = BasePfn + i;
        Pt[i].ExecuteDisable = ExecuteEnabled ? 0 : 1;
        Pt[i].PageWriteThrough = Pde2mb->PageWriteThrough;
        Pt[i].PageCacheDisable = Pde2mb->PageCacheDisable;
    }

    /*
     * Rewrite the PDE to point to the PT (no longer a large page).
     *
     * CRITICAL: build the new PDE value in a local and write it with a
     * single 64-bit store.  The NPT is shared across all cores - if we
     * zero the live PDE first (Value=0) then write fields individually,
     * other cores see a transient Present=0 state and take a spurious
     * #NPF whose lazy-map finds PtPa=0 → NULL → infinite fault loop.
     * The reference avoids this by never zeroing the live PDE.
     */
    {
        NPT_PDE_4KB NewPde;
        NewPde.Value          = 0;
        NewPde.Present        = 1;
        NewPde.ReadWrite      = 1;
        NewPde.UserSupervisor = 1;
        NewPde.PageFrameNumber = Npt->FreePagePa[FreeIdx] >> 12;

        Pde4kb = (PNPT_PDE_4KB)Pde2mb;
        *(volatile UINT64 *)&Pde4kb->Value = NewPde.Value;
    }

    /*
     * Populate the PT hash. Subsequent NptGetPte calls find this PT
     * in O(1) instead of scanning the free page pool linearly.
     */
    {
        UINT64 PtPa = Npt->FreePagePa[FreeIdx];
        UINT32 Hash = (UINT32)((PtPa >> 12) & NPT_PT_HASH_MASK);

        /*
         * Linear-probe wrap: the hash bucket size is 4x the pool, so
         * collisions are rare, but we still need a deterministic
         * collision policy. We use linear probing up to 16 slots
         * before giving up. (Probability of a 17-deep cluster in a
         * 16K table with 4K entries is negligible; if you really do
         * reach 17 deep, something has gone wrong with the pool size.)
         */
        for (i = 0; i < 16; i++)
        {
            UINT32 Idx = (Hash + i) & NPT_PT_HASH_MASK;
            if (Npt->PtHash[Idx].Pa == 0)
            {
                Npt->PtHash[Idx].Pa = PtPa;
                Npt->PtHash[Idx].Va = (PVOID)Pt;
                break;
            }
            if (Npt->PtHash[Idx].Pa == PtPa)
            {
                /* Already inserted (idempotent re-split). */
                break;
            }
        }
    }

    return Pt;
}

/*
 *  NptGetPte - walk the nested page table to a 4KB PTE for a given GPA.
 *
 * Long-mode nested page walk (Vol 2 §15.25.5 p.496):
 *   PML4e[51:12] -> PDPT -> PDE -> PTE
 * In our 512 GB layout, only PML4[0] is populated; PDPT[i][j] gives
 * the 2MB PDE for GPA bytes [29:21] = i*512 + j.
 */
PNPT_PTE
NptGetPte(
    _In_ PNPT_TABLE_SET TableSet,
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 GuestPhysicalAddress,
    _In_ BOOLEAN ForceSplit,
    _In_ BOOLEAN ExecuteEnabled
    )
{
    NPT_ADDRESS Addr;
    PNPT_PDE_2MB Pde;
    PNPT_PTE Pt;
    UINT64 PtPa;

    Addr.Value = GuestPhysicalAddress;

    /* Only PML4[0] is populated (512 GB) */
    if (Addr.Pml4Index != 0)
        return NULL;

    Pde = &TableSet->Pde[Addr.PdptIndex][Addr.PdIndex];

    if (Pde->LargePage)
    {
        if (!ForceSplit)
            return NULL;

        Pt = NptSplitPde(Npt, Pde, ExecuteEnabled);
        if (Pt == NULL)
            return NULL;

        return &Pt[Addr.PtIndex];
    }

    /* PDE already points to a PT - resolve VA via the PT hash. */
    PtPa = ((PNPT_PDE_4KB)Pde)->PageFrameNumber << 12;
    Pt = NULL;

    {
        UINT32 Hash = (UINT32)((PtPa >> 12) & NPT_PT_HASH_MASK);
        INT32 j;

        /*
         * Linear probe: at most 16 slots. The hash table is 4x the
         * expected entry count, so this loop is short and the lookup
         * latency is bounded regardless of how many free pages are
         * in use.
         */
        for (j = 0; j < 16; j++)
        {
            UINT32 Idx = (Hash + j) & NPT_PT_HASH_MASK;
            if (Npt->PtHash[Idx].Pa == PtPa)
            {
                Pt = (PNPT_PTE)Npt->PtHash[Idx].Va;
                break;
            }
            if (Npt->PtHash[Idx].Pa == 0)
                break;
        }
    }

    if (Pt == NULL)
        return NULL;

    return &Pt[Addr.PtIndex];
}

/*
 *  NptAssignPte - on-demand page assignment for unmapped GPAs.
 *
 * Called by the #NPF handler when EXITINFO1.Present=0 (a not-present
 * nested-page fault). Vol 2 §15.25.6 p.497: a #VMEXIT(NPF) with
 * Present=0 indicates a not-present fault in the NPT; with
 * Present=1 it's a protection violation (e.g. NX).
 */
PNPT_PTE
NptAssignPte(
    _In_ PNPT_TABLE_SET TableSet,
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 GuestPhysicalAddress,
    _In_ BOOLEAN Present,
    _In_ BOOLEAN Writable,
    _In_ BOOLEAN ExecuteEnabled
    )
{
    PNPT_PTE Pte;

    Pte = NptGetPte(TableSet, Npt, GuestPhysicalAddress, TRUE, ExecuteEnabled);
    if (Pte == NULL)
        return NULL;

    Pte->PageFrameNumber = GuestPhysicalAddress >> 12;
    Pte->Present         = Present ? 1 : 0;
    Pte->ReadWrite       = Writable ? 1 : 0;
    Pte->UserSupervisor  = 1;
    Pte->ExecuteDisable  = ExecuteEnabled ? 0 : 1;

    return Pte;
}
