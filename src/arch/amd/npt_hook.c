/**
 * @file npt_hook.c
 * @brief NPT hook manager implementation.
 *
 * Pre-allocates shadow pages at init, then installs hooks by splitting
 * the relevant 2MB PDE into 4KB PTEs and swapping PFN + permissions
 * in both npt_main and npt_hooks table sets.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - AMD has no execute-only pages, so a clean R/W vs X split in the
 *     same table is impossible. We use two NCR3 sets with opposite NX
 *     defaults: the dual-table scheme is forced by AMD's NPT semantics
 *     described in Vol 2 §15.25.5 p.496.
 *   - #VMEXIT(NPF) EXITINFO1:  Vol 2 §15.25.6 p.497. Present=1 + Execute=1
 *     means a nested-page execute fault (the only kind we act on to
 *     swap NCR3).
 *   - TLB control:    Vol 2 §15.16.1 p.475 - TLB_CONTROL=1h (FLUSH_ALL)
 *                     or per-page INVLPGA (Vol 3 p.404) when changing
 *                     a single entry.
 *   - ASID:           Vol 2 §15.16 p.475 - non-zero, identifies a
 *                     guest's translations. INVLPGA targets one ASID.
 */
#include "npt_hook.h"
#include "svm.h"
#include "../../core/hv.h"
#include "../../memory/host_pt.h"
#include "../../util/util.h"
#include "../../util/log.h"

#include <intrin.h>

/*
 * Hook and interception tables live in FWA memory (allocated at
 * NptHookInit). Pointer-based access replaces the old .data globals
 * so the structure layout and bitmap of Used flags don't appear in
 * the driver image.
 *
 * APM references: TLB control (Vol 2 §15.16.1 p.475), NPT enabling
 * (§15.25.3 p.495), #NPF EXITINFO1 (§15.25.6 p.497).
 */
PNPT_HOOK_ENTRY          g_NptHooks = NULL;
PNPT_INTERCEPTION_ENTRY  g_NptInterceptions = NULL;
volatile LONG *          g_NptHookLockPtr = NULL;

static BOOLEAN  g_ShadowFwaBacked = FALSE;
static BOOLEAN  g_DriverImageHidden = FALSE;

VOID
NptHookLock(
    VOID
    )
{
    /*
     * The lock variable is itself in FWA memory (one volatile LONG at the
     * head of the FWA allocation backing g_NptHooks), so it is reachable
     * via the g_NptHookLockPtr indirection.
     */
    while (_InterlockedCompareExchange((volatile LONG *)g_NptHookLockPtr, 1, 0) != 0)
    {
        _mm_pause();
    }
}

VOID
NptHookUnlock(
    VOID
    )
{
    _InterlockedExchange((volatile LONG *)g_NptHookLockPtr, 0);
}

NTSTATUS
NptHookInit(
    VOID
    )
{
    INT32 i;
    PVOID TblVa;
    PVOID InterceptionVa;

    g_ShadowFwaBacked = g_Fwa.Initialized;

    /*
     * Allocate the hook table from FWA memory. We pack the lock variable
     * in the first 8 bytes of the allocation and the entries follow it.
     * FwaAlloc gives us 4KB granularity; the table is one page.
     */
    TblVa = FwaAlloc(1);
    if (TblVa == NULL)
    {
        HvLog("NptHookInit: hook table alloc failed\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(TblVa, PAGE_SIZE);

    g_NptHookLockPtr = (volatile LONG *)TblVa;
    g_NptHooks = (PNPT_HOOK_ENTRY)((UINT8 *)TblVa + sizeof(volatile LONG));

    /*
     * Allocate the interception table the same way.
     */
    InterceptionVa = FwaAlloc(1);
    if (InterceptionVa == NULL)
    {
        HvLog("NptHookInit: interception table alloc failed\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(InterceptionVa, PAGE_SIZE);
    g_NptInterceptions = (PNPT_INTERCEPTION_ENTRY)InterceptionVa;

    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        g_NptHooks[i].ShadowPage.Va = FwaAlloc(1);

        if (g_NptHooks[i].ShadowPage.Va == NULL)
        {
            HvLog("NptHookInit: shadow page alloc failed at %d\n", i);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        g_NptHooks[i].ShadowPage.PhysicalAddress =
            UtilPaFromVa(g_NptHooks[i].ShadowPage.Va);
        g_NptHooks[i].ShadowPage.Pfn =
            g_NptHooks[i].ShadowPage.PhysicalAddress >> 12;
    }

    HvLog("NptHookInit: %d shadow pages allocated (FWA=%d)\n",
          NPT_HOOK_MAX_ENTRIES, g_ShadowFwaBacked);
    return STATUS_SUCCESS;
}

VOID
NptHookCleanup(
    VOID
    )
{
    INT32 i;

    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        if (g_NptHooks[i].ShadowPage.Va != NULL)
        {
            if (g_ShadowFwaBacked)
                MmUnmapIoSpace(g_NptHooks[i].ShadowPage.Va, PAGE_SIZE);
            else
                UtilFreeContiguousPages(g_NptHooks[i].ShadowPage.Va);

            g_NptHooks[i].ShadowPage.Va = NULL;
        }
    }

    if (g_NptHookLockPtr != NULL)
    {
        if (g_ShadowFwaBacked)
            MmUnmapIoSpace((PVOID)g_NptHookLockPtr, PAGE_SIZE);
        else
            UtilFreeContiguousPages((PVOID)g_NptHookLockPtr);
        g_NptHookLockPtr = NULL;
        g_NptHooks = NULL;
    }

    if (g_NptInterceptions != NULL)
    {
        if (g_ShadowFwaBacked)
            MmUnmapIoSpace(g_NptInterceptions, PAGE_SIZE);
        else
            UtilFreeContiguousPages(g_NptInterceptions);
        g_NptInterceptions = NULL;
    }
}

static
PNPT_HOOK_ENTRY
NptiGetEntry(
    _In_ UINT64 OriginalPa
    )
{
    INT32 i;
    UINT64 PagePa = OriginalPa & ~0xFFFULL;

    /* First pass: look for an existing entry on this PA */
    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        if (g_NptHooks[i].Used &&
            (g_NptHooks[i].OriginalPage.PhysicalAddress & ~0xFFFULL) == PagePa)
        {
            return &g_NptHooks[i];
        }
    }

    /* Second pass: find an unused slot */
    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        if (!g_NptHooks[i].Used)
            return &g_NptHooks[i];
    }

    return NULL;
}

BOOLEAN
NptHookInstall(
    _In_ UINT64 Cr3,
    _In_ UINT64 TargetVa,
    _In_reads_bytes_opt_(PatchLen) PVOID PatchBytes,
    _In_ UINT32 PatchLen,
    _In_ UINT32 PatchOffset,
    _In_ PNPT_CONTEXT Npt
    )
{
    UINT64 TargetPa;
    UINT64 PageAlignedVa;
    PNPT_HOOK_ENTRY Entry;
    PNPT_PTE PteMain;
    PNPT_PTE PteHooks;

    /* Translate guest VA to GPA */
    PageAlignedVa = TargetVa & ~0xFFFULL;
    TargetPa = HostPtGva2Gpa(Cr3, (PVOID)PageAlignedVa);

    if (TargetPa == 0)
    {
        HvLog("NptHookInstall: GVA 0x%llX translation failed\n", TargetVa);
        return FALSE;
    }

    NptHookLock();

    Entry = NptiGetEntry(TargetPa);
    if (Entry == NULL)
    {
        NptHookUnlock();
        HvLog("NptHookInstall: no free hook slots\n");
        return FALSE;
    }

    /* Split 2MB -> 4KB in both table sets for this GPA.
     * npt_main split inherits RWX, npt_hooks split inherits RW+NX.
     * Only the specific hooked PTE in npt_hooks gets NX cleared below. */
    PteMain = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                        TargetPa, TRUE, TRUE);
    PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                         TargetPa, TRUE, FALSE);

    if (PteMain == NULL || PteHooks == NULL)
    {
        NptHookUnlock();
        HvLog("NptHookInstall: PDE split failed for PA 0x%llX\n", TargetPa);
        return FALSE;
    }

    /*
     * Pre-clear NX in npt_hooks for the OTHER 511 PTEs in the 4KB page
     * table that was just freshly split. After this, once the guest is
     * on npt_hooks, code in the same 2MB region executes without further
     * #NPF faults. The bounce-back to npt_main only happens at 2MB
     * boundaries.
     *
     * Idempotent: the first hook in a 2MB region triggers the split
     * (surrounding PTEs have NX=1 from NptSplitPde). Subsequent hooks
     * in the same 2MB region see NX=0 on the surrounding PTEs and skip
     * this block.
     *
     * The 4KB PDE and 2MB PDE share the same table entry, distinguished
     * by the PS bit (bit 7). Vol 2 §5.3.4 p.134.
     */
    {
        NPT_ADDRESS Addr;
        PNPT_PTE PtBase;
        INT32 k;
        INT32 SampleIdx;
        BOOLEAN FreshSplit;

        Addr.Value = TargetPa;

        /*
         * Derive the base of the 4KB PT from the single PTE we just got.
         * PteHooks points at PtBase[Addr.PtIndex] for our 4KB page.
         */
        PtBase = PteHooks - Addr.PtIndex;

        /*
         * FreshSplit detection: sample a few PTEs that are guaranteed not
         * to be the target. If they all have NX=1, this is a fresh split
         * and we need to clear the 511 surrounding PTEs. If any have NX=0,
         * a prior install has already cleared them.
         */
        SampleIdx = (Addr.PtIndex + 1) & 0x1FF;
        FreshSplit = (PtBase[SampleIdx].ExecuteDisable == 1);
        SampleIdx = (Addr.PtIndex + 2) & 0x1FF;
        FreshSplit = FreshSplit && (PtBase[SampleIdx].ExecuteDisable == 1);
        SampleIdx = (Addr.PtIndex + 3) & 0x1FF;
        FreshSplit = FreshSplit && (PtBase[SampleIdx].ExecuteDisable == 1);

        if (FreshSplit)
        {
            for (k = 0; k < 512; k++)
            {
                if (k == (INT32)Addr.PtIndex)
                    continue;
                PtBase[k].ExecuteDisable = 0;
            }
        }
    }

    if (!Entry->Used)
    {
        /* Copy original page content to shadow */
        HostPtReadGuestVirtual(Cr3, (PVOID)PageAlignedVa,
                               Entry->ShadowPage.Va, PAGE_SIZE);

        /* Apply patch to shadow page */
        if (PatchBytes != NULL && PatchLen > 0 &&
            (PatchOffset + PatchLen) <= PAGE_SIZE)
        {
            RtlCopyMemory(
                (PUCHAR)Entry->ShadowPage.Va + PatchOffset,
                PatchBytes,
                PatchLen
                );
        }

        Entry->OriginalPage.Va = (PVOID)PageAlignedVa;
        Entry->OriginalPage.PhysicalAddress = TargetPa & ~0xFFFULL;
        Entry->OriginalPage.Pfn = (TargetPa & ~0xFFFULL) >> 12;
        Entry->ProcessCr3 = Cr3;
        Entry->Executed = FALSE;
    }

    /*
     * npt_main: mark page NX (not Present=0!).  Reads/writes still see
     * the ORIGINAL page - only execute faults to #NPF where we swap to
     * npt_hooks.  Using Present=0 would fault on data access too, which
     * deadlocks when the faulting instruction is on a DIFFERENT page
     * (code page needs execute on one set, data page needs read on the
     * other - neither set satisfies both at once).
     *
     * Per Vol 2 §15.25.6 p.497, a #VMEXIT(NPF) with EXITINFO1.P=1
     * Execute=1 is the "instruction fetch" case. We use it as our
     * signal to swap NCR3 to npt_hooks.
     */
    PteMain->ExecuteDisable = 1;

    /*
     * npt_hooks: PFN = shadow page, NX cleared.  Execute sees patched
     * code.  Within the same 2MB region, the surrounding 511 PTEs were
     * pre-cleared above, so subsequent fetches in this region execute
     * without faulting.  A fault only fires when crossing to a different
     * 2MB region, which is rare for normal code.
     */
    PteHooks->PageFrameNumber = Entry->ShadowPage.Pfn;
    PteHooks->ExecuteDisable  = 0;

    Entry->Used = TRUE;

    NptHookUnlock();

    HvLog("NptHookInstall: PA=0x%llX origPFN=0x%llX shadowPFN=0x%llX\n",
          TargetPa, PteMain->PageFrameNumber, Entry->ShadowPage.Pfn);
    HvLog("NptHookInstall: mainPTE=0x%llX hooksPTE=0x%llX\n",
          PteMain->Value, PteHooks->Value);
    HvLog("NptHookInstall: shadow byte0=0x%02X byte1=0x%02X byte2=0x%02X\n",
          ((PUCHAR)Entry->ShadowPage.Va)[PatchOffset],
          PatchLen > 1 ? ((PUCHAR)Entry->ShadowPage.Va)[PatchOffset+1] : 0,
          PatchLen > 2 ? ((PUCHAR)Entry->ShadowPage.Va)[PatchOffset+2] : 0);

    return TRUE;
}

BOOLEAN
NptHookRemove(
    _In_ UINT64 OriginalPa,
    _In_ PNPT_CONTEXT Npt
    )
{
    INT32 i;
    UINT64 PagePa = OriginalPa & ~0xFFFULL;
    PNPT_PTE PteMain;
    PNPT_PTE PteHooks;

    NptHookLock();

    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        if (g_NptHooks[i].Used &&
            (g_NptHooks[i].OriginalPage.PhysicalAddress & ~0xFFFULL) == PagePa)
        {
            /* Restore npt_main: clear NX (page was never not-present) */
            PteMain = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                                PagePa, FALSE, TRUE);
            if (PteMain != NULL)
            {
                PteMain->ExecuteDisable = 0;
            }

            /* Restore npt_hooks: restore original PFN, re-set NX.
             * npt_hooks is globally NX - install cleared NX on this PTE
             * so the shadow page could execute; removal must restore it. */
            PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                                 PagePa, FALSE, TRUE);
            if (PteHooks != NULL)
            {
                PteHooks->PageFrameNumber = g_NptHooks[i].OriginalPage.Pfn;
                PteHooks->ExecuteDisable = 1;
            }

            g_NptHooks[i].Used = FALSE;

            NptHookUnlock();
            return TRUE;
        }
    }

    NptHookUnlock();
    return FALSE;
}

/*
 *  NptHideMemory - hide hypervisor pages from guest reads
 */
INT32
NptHideMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ PVOID BaseAddress,
    _In_ SIZE_T SizeInBytes
    )
{
    UINT64 CurrentVa;
    UINT64 EndVa;
    INT32 PagesHidden;
    UINT64 SystemCr3;

    if (Npt == NULL || Npt->DummyPageVa == NULL)
        return 0;

    SystemCr3 = g_HvContext.SystemCr3;
    if (SystemCr3 == 0)
        return 0;

    /* Re-zero the dummy page - it's shared by all hides, and guest
     * writes to any hidden VA land here, contaminating it over time. */
    RtlZeroMemory(Npt->DummyPageVa, PAGE_SIZE);

    PagesHidden = 0;
    CurrentVa = (UINT64)BaseAddress & ~0xFFFULL;
    EndVa = (UINT64)BaseAddress + SizeInBytes;

    for (; CurrentVa < EndVa; CurrentVa += PAGE_SIZE)
    {
        UINT64 Pa;
        PNPT_PTE PteMain;
        PNPT_PTE PteHooks;

        Pa = HostPtGva2Gpa(SystemCr3, (PVOID)CurrentVa);
        if (Pa == 0)
            continue;

        PteMain = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                            Pa, TRUE, TRUE);
        PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                             Pa, TRUE, FALSE);

        if (PteMain == NULL || PteHooks == NULL)
            continue;

        if (PteMain->PageFrameNumber == (Npt->DummyPagePa >> 12))
            continue;

        PteHooks->PageFrameNumber = PteMain->PageFrameNumber;
        PteHooks->ExecuteDisable = 0;

        PteMain->PageFrameNumber = Npt->DummyPagePa >> 12;
        PteMain->ExecuteDisable = 1;

        PagesHidden++;
    }

    return PagesHidden;
}

/*
 *  NptUnhideMemory - restore hidden pages to normal
 */
INT32
NptUnhideMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ PVOID BaseAddress,
    _In_ SIZE_T SizeInBytes
    )
{
    UINT64 CurrentVa;
    UINT64 EndVa;
    INT32 PagesUnhidden;
    UINT64 SystemCr3;

    if (Npt == NULL || Npt->DummyPageVa == NULL)
        return 0;

    SystemCr3 = g_HvContext.SystemCr3;
    if (SystemCr3 == 0)
        return 0;

    PagesUnhidden = 0;
    CurrentVa = (UINT64)BaseAddress & ~0xFFFULL;
    EndVa = (UINT64)BaseAddress + SizeInBytes;

    for (; CurrentVa < EndVa; CurrentVa += PAGE_SIZE)
    {
        UINT64 Pa;
        PNPT_PTE PteMain;
        PNPT_PTE PteHooks;

        Pa = HostPtGva2Gpa(SystemCr3, (PVOID)CurrentVa);
        if (Pa == 0)
            continue;

        PteMain = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                            Pa, FALSE, TRUE);
        PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                             Pa, FALSE, FALSE);

        if (PteMain == NULL || PteHooks == NULL)
            continue;

        /* Only unhide pages that are currently pointing to the dummy */
        if (PteMain->PageFrameNumber != (Npt->DummyPagePa >> 12))
            continue;

        /* Restore real PFN from hooks set back into main */
        PteMain->PageFrameNumber = PteHooks->PageFrameNumber;
        PteMain->ExecuteDisable = 0;

        PagesUnhidden++;
    }

    return PagesUnhidden;
}

/*
 *  NptHideGuestMemory - hide process memory via guest page table walk
 */
INT32
NptHideGuestMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 Cr3,
    _In_ UINT64 VirtualBase,
    _In_ SIZE_T Size
    )
{
    UINT64 CurrentVa;
    UINT64 EndVa;
    INT32 PagesHidden;

    if (Npt == NULL || Npt->DummyPageVa == NULL || Cr3 == 0 || Size == 0)
        return 0;

    RtlZeroMemory(Npt->DummyPageVa, PAGE_SIZE);

    PagesHidden = 0;
    CurrentVa = VirtualBase & ~0xFFFULL;
    EndVa = VirtualBase + Size;

    for (; CurrentVa < EndVa; CurrentVa += PAGE_SIZE)
    {
        UINT64 Pa;
        PNPT_PTE PteMain;
        PNPT_PTE PteHooks;

        Pa = HostPtGva2Gpa(Cr3, (PVOID)CurrentVa);
        if (Pa == 0)
            continue;

        PteMain = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN], Npt,
                            Pa, TRUE, TRUE);
        PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt,
                             Pa, TRUE, FALSE);

        if (PteMain == NULL || PteHooks == NULL)
            continue;

        if (PteMain->PageFrameNumber == (Npt->DummyPagePa >> 12))
            continue;

        HvLog("NptHideGuest: VA=0x%llX PA=0x%llX origPFN=0x%llX dummyPFN=0x%llX\n",
              CurrentVa, Pa, PteMain->PageFrameNumber, Npt->DummyPagePa >> 12);

        PteHooks->PageFrameNumber = PteMain->PageFrameNumber;
        PteHooks->ExecuteDisable = 0;

        PteMain->PageFrameNumber = Npt->DummyPagePa >> 12;
        PteMain->ExecuteDisable = 1;

        PagesHidden++;
    }

    return PagesHidden;
}

/*
 *  NptHideHypervisorPages - hide all HV allocations from the guest
 */
INT32
NptHideHypervisorPages(
    _In_ PNPT_CONTEXT Npt
    )
{
    INT32 Total = 0;
    INT32 Hidden;
    UINT32 i;

    if (Npt == NULL || Npt->DummyPageVa == NULL)
        return 0;

    /*
     * 1. VCPU array (VCPU_CONTEXT * CpuCount).
     */
    if (g_HvContext.VcpuArray != NULL)
    {
        Hidden = NptHideMemory(
            Npt,
            g_HvContext.VcpuArray,
            (SIZE_T)g_HvContext.CpuCount * sizeof(VCPU_CONTEXT));

        HvLog("HideHV: VcpuArray %p (%u bytes) -> %d pages\n",
              g_HvContext.VcpuArray,
              g_HvContext.CpuCount * (UINT32)sizeof(VCPU_CONTEXT),
              Hidden);
        Total += Hidden;
    }

    /*
     * 2. Per-CPU allocations: VMM stack + SVM vcore (VMCBs + MSR PM).
     */
    for (i = 0; i < g_HvContext.CpuCount; i++)
    {
        PVCPU_CONTEXT Vcpu = &g_HvContext.VcpuArray[i];

        if (Vcpu->VmmStackBase != NULL)
        {
            Hidden = NptHideMemory(Npt, Vcpu->VmmStackBase, VMM_STACK_SIZE);
            Total += Hidden;
        }

        if (Vcpu->Vcore != NULL)
        {
            Hidden = NptHideMemory(
                Npt,
                Vcpu->Vcore,
                sizeof(SVM_VCORE));
            Total += Hidden;
        }
    }

    HvLog("HideHV: per-CPU stacks+vcores -> %d cumulative pages\n", Total);

    /*
     * 3. Host IDT.
     */
    if (g_HvContext.HostIdt != NULL)
    {
        Hidden = NptHideMemory(
            Npt,
            g_HvContext.HostIdt,
            IDT_ENTRY_COUNT * sizeof(IDT_GATE_64));
        HvLog("HideHV: HostIDT -> %d pages\n", Hidden);
        Total += Hidden;
    }

    /*
     * 4. Host page tables (PML4 + PDPT + 512 PDs).
     */
    if (g_HostPageTables != NULL)
    {
        Hidden = NptHideMemory(
            Npt,
            g_HostPageTables,
            sizeof(HOST_PAGE_TABLES));
        HvLog("HideHV: HostPT -> %d pages\n", Hidden);
        Total += Hidden;
    }

    /*
     * 5. Driver image.
     *
     * Deferred - NOT hidden here.  The driver image contains the code
     * that DriverEntry returns into after this VMMCALL.  Hiding it now
     * would make every instruction fetch #NPF (NX in npt_main) until
     * execution leaves the driver image.  While the NPF handler can
     * resolve each fault individually, the per-instruction bouncing
     * between npt_main and npt_hooks causes cascading faults.
     *
     * Instead, the driver image is hidden on the first client VMMCALL
     * (HvCallPing), after DriverEntry has returned and guest RIP is
     * safely in usermode code.  Globals inside the image (g_HvContext,
     * g_Fwa, g_ProcessCache, etc.) are small and don't contain secrets
     * that a scanner would recognize - the real targets (VMCBs, MSR PMs,
     * host IDT, host PT, stacks) are already hidden above.
     */

    HvLog("HideHV: total %d pages hidden\n", Total);
    return Total;
}

/*
 *  NptHideDriverImage - deferred driver image hiding (called on first
 *  client VMMCALL, after DriverEntry has returned)
 */
INT32
NptHideDriverImage(
    _In_ PNPT_CONTEXT Npt
    )
{
    PUCHAR Base;
    UINT32 SizeOfImage;
    INT32 Hidden;

    if (g_DriverImageHidden)
        return 0;

    if (Npt == NULL || Npt->DummyPageVa == NULL)
        return 0;

    if (g_HvContext.DriverBase == NULL)
        return 0;

    Base = (PUCHAR)g_HvContext.DriverBase;
    SizeOfImage = 0;

    __try
    {
        if (*(UINT16 *)Base == 0x5A4D)
        {
            UINT32 PeOff = *(UINT32 *)(Base + 0x3C);
            SizeOfImage = *(UINT32 *)(Base + PeOff + 0x50);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SizeOfImage = 0;
    }

    if (SizeOfImage == 0)
        return 0;

    Hidden = NptHideMemory(Npt, Base, (SIZE_T)SizeOfImage);

    HvLog("HideHV: DriverImage %p (%u KB) -> %d pages\n",
          Base, SizeOfImage >> 10, Hidden);

    g_DriverImageHidden = TRUE;
    return Hidden;
}

/*
 *  NptBroadcastTlbFlush - signal other VCPUs to flush NPT TLB
 */
VOID
NptBroadcastTlbFlush(
    _In_ UINT32 CurrentCpuIndex
    )
{
    UINT32 i;

    for (i = 0; i < g_HvContext.CpuCount; i++)
    {
        if (i != CurrentCpuIndex)
        {
            InterlockedExchange(
                &g_HvContext.VcpuArray[i].NptTlbFlushPending, 1);
        }
    }
}

PNPT_HOOK_ENTRY
NptHookFindByPa(
    _In_ UINT64 PhysicalAddress
    )
{
    INT32 i;
    UINT64 PagePa = PhysicalAddress & ~0xFFFULL;

    for (i = 0; i < NPT_HOOK_MAX_ENTRIES; i++)
    {
        if (!g_NptHooks[i].Used)
            continue;

        if ((g_NptHooks[i].OriginalPage.PhysicalAddress & ~0xFFFULL) == PagePa)
            return &g_NptHooks[i];

        if ((g_NptHooks[i].ShadowPage.PhysicalAddress & ~0xFFFULL) == PagePa)
            return &g_NptHooks[i];
    }

    return NULL;
}

/*
 *  NPT Interception - VMEXIT-dispatched function hooks
 *  The dispatch table is now in FWA memory (g_NptInterceptions pointer
 *  is set in NptHookInit). Static array removed.
 */

BOOLEAN
NptInstallInterception(
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 TargetVa,
    _In_ PNPT_INTERCEPTION_HANDLER Handler
    )
{
    UINT64 Pa;
    PNPT_PTE PteMain;
    PNPT_PTE PteHooks;
    UINT32 i;
    UINT32 Slot = (UINT32)-1;

    if (Npt == NULL || TargetVa == 0 || Handler == NULL)
        return FALSE;

    /* Find free slot */
    for (i = 0; i < NPT_INTERCEPTION_MAX; i++)
    {
        if (!g_NptInterceptions[i].Active)
        {
            Slot = i;
            break;
        }
    }
    if (Slot == (UINT32)-1)
        return FALSE;

    /* Resolve GVA → GPA via system CR3 */
    Pa = HostPtGva2Gpa(g_HvContext.SystemCr3, (PVOID)TargetVa);
    if (Pa == 0)
    {
        HvLog("NptInstallInterception: VA 0x%llX resolve failed\n", TargetVa);
        return FALSE;
    }

    /*
     * Split the 2MB page and get 4KB PTEs.
     *
     * npt_main:  ExecuteEnabled = TRUE  → other 4KB pages stay executable.
     *            Target PTE gets NX=1 (execute → #NPF).
     *
     * npt_hooks: ExecuteEnabled = FALSE → other 4KB pages get NX=1.
     *            Target PTE gets NX=0 (execute works).
     *            This creates the ping-pong: after the function executes
     *            in npt_hooks and branches off-page, the NX=1 pages cause
     *            #NPF → swap back to npt_main.
     */
    PteMain  = NptGetPte(&Npt->Sets[NPT_TABLE_MAIN],  Npt, Pa, TRUE, TRUE);
    PteHooks = NptGetPte(&Npt->Sets[NPT_TABLE_HOOKS], Npt, Pa, TRUE, FALSE);

    if (PteMain == NULL || PteHooks == NULL)
    {
        HvLog("NptInstallInterception: PDE split failed PA 0x%llX\n", Pa);
        return FALSE;
    }

    /* Same PFN in both - no shadow page, just NX control */
    PteMain->ExecuteDisable  = 1;   /* execute faults to VMEXIT */
    PteHooks->ExecuteDisable = 0;   /* execute works after dispatch */

    /* Register in dispatch table */
    g_NptInterceptions[Slot].TargetVa = TargetVa;
    g_NptInterceptions[Slot].Handler  = Handler;
    _mm_sfence();
    g_NptInterceptions[Slot].Active   = TRUE;

    HvLog("NptInstallInterception: VA 0x%llX PA 0x%llX slot %u\n",
          TargetVa, Pa, Slot);
    return TRUE;
}

BOOLEAN
NptDispatchInterception(
    _Inout_ PSVM_VCORE Vcore
    )
{
    UINT64 Rip = Vcore->GuestVmcb.StateSave.Rip;
    UINT32 i;

    for (i = 0; i < NPT_INTERCEPTION_MAX; i++)
    {
        if (g_NptInterceptions[i].Active &&
            g_NptInterceptions[i].TargetVa == Rip)
        {
            return g_NptInterceptions[i].Handler(Vcore);
        }
    }

    return FALSE;
}
