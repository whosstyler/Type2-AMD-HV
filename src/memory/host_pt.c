/**
 * @file host_pt.c
 * @brief Host page table build.
 *
 * Copies the current system PML4, then adds a 512 GB identity-mapped
 * physical memory region at a free PML4 slot (default index 255).
 * Each of the 512 PDPTEs points to a PD with 512 x 2 MB large pages.
 *
 * Called once at PASSIVE_LEVEL during HvInitialize.
 */
#include "host_pt.h"
#include "fwa.h"
#include "../util/util.h"
#include "../util/log.h"

#include <intrin.h>

PHOST_PAGE_TABLES g_HostPageTables  = NULL;
UINT64            g_HostCr3         = 0;
UINT64            g_HostPml4Index   = HOST_PT_DEFAULT_PML4_INDEX;
PUINT8            g_HostPhysicalBase = NULL;

static
VOID
HostPtiMapPhysicalMemory(
    _Inout_ PHOST_PAGE_TABLES Pt,
    _In_    PGUEST_PML4E      SystemPml4
    )
{
    UINT64 i, j;

    /*
     * If the default PML4 slot (255) is already in use by the OS,
     * scan the upper user-mode range (0x80 .. 254) for a free entry.
     */
    if (SystemPml4[HOST_PT_DEFAULT_PML4_INDEX].Value != 0)
    {
        for (i = 0x80; i < HOST_PT_DEFAULT_PML4_INDEX; i++)
        {
            if (SystemPml4[i].Value == 0)
            {
                g_HostPml4Index = i;
                break;
            }
        }

        HvLog("HostPt: PML4[255] occupied, using PML4[%llu]\n", g_HostPml4Index);
    }

    /* VA base for the physical memory region: pml4_index << 39 */
    g_HostPhysicalBase = (PUINT8)((UINT64)g_HostPml4Index << 39);

    /* PML4E -> PDPT */
    Pt->Pml4[g_HostPml4Index].Value     = 0;
    Pt->Pml4[g_HostPml4Index].Present   = 1;
    Pt->Pml4[g_HostPml4Index].ReadWrite = 1;
    Pt->Pml4[g_HostPml4Index].PageFrameNumber =
        UtilPaFromVa(&Pt->Pdpt) >> 12;

    /* 512 PDPTEs, each pointing to a PD of 512 x 2 MB pages */
    for (i = 0; i < HOST_PT_PD_COUNT; i++)
    {
        Pt->Pdpt[i].Value     = 0;
        Pt->Pdpt[i].Present   = 1;
        Pt->Pdpt[i].ReadWrite = 1;
        Pt->Pdpt[i].PageFrameNumber =
            UtilPaFromVa(&Pt->Pds[i]) >> 12;

        for (j = 0; j < PT_ENTRY_COUNT; j++)
        {
            Pt->Pds[i][j].Value           = 0;
            Pt->Pds[i][j].Present         = 1;
            Pt->Pds[i][j].ReadWrite       = 1;
            Pt->Pds[i][j].PageSize        = 1;
            Pt->Pds[i][j].Global          = 1;
            Pt->Pds[i][j].PageFrameNumber = (UINT32)((i << 9) + j);
        }
    }
}

/*
 *  HostPtBuild - allocate and populate the host page tables
 */
NTSTATUS
HostPtBuild(
    VOID
    )
{
    PGUEST_PML4E SystemPml4;
    UINT64 Cr3Pa;

    /*
     * Allocate the full structure (~2 MB) via FWA (falls back to
     * MmAllocateContiguous). No pool tag - invisible to
     * BigPoolInformation scans when FWA-backed.
     */
    g_HostPageTables = (PHOST_PAGE_TABLES)FwaAlloc(
                            (sizeof(HOST_PAGE_TABLES) + PAGE_SIZE - 1) / PAGE_SIZE
                            );

    if (g_HostPageTables == NULL)
    {
        HvLog("HostPtBuild: allocation failed (%u bytes)\n",
              (UINT32)sizeof(HOST_PAGE_TABLES));
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(g_HostPageTables, sizeof(HOST_PAGE_TABLES));

    /* Get the system PML4 virtual address from the current CR3 */
    Cr3Pa = __readcr3() & ~0xFFFULL;
    SystemPml4 = (PGUEST_PML4E)UtilVaFromPa(Cr3Pa);

    if (SystemPml4 == NULL)
    {
        HvLog("HostPtBuild: MmGetVirtualForPhysical failed for CR3 PA 0x%llX\n",
              Cr3Pa);
        if (g_Fwa.Initialized)
            MmUnmapIoSpace(g_HostPageTables,
                ((sizeof(HOST_PAGE_TABLES) + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE);
        else
            UtilFreeContiguousPages(g_HostPageTables);
        g_HostPageTables = NULL;
        return STATUS_UNSUCCESSFUL;
    }

    /* Copy the entire system PML4 - preserves all kernel/user mappings */
    RtlCopyMemory(g_HostPageTables->Pml4, SystemPml4,
                  sizeof(GUEST_PML4E) * PT_ENTRY_COUNT);

    /* Add the 512 GB physical memory identity mapping */
    HostPtiMapPhysicalMemory(g_HostPageTables, SystemPml4);

    /* Build the host CR3 value (PA of PML4, PWT=0, PCD=0) */
    g_HostCr3 = UtilPaFromVa(&g_HostPageTables->Pml4);

    HvLog("HostPtBuild: CR3=0x%llX, phys base=%p (PML4[%llu]), %u MB mapped\n",
          g_HostCr3, g_HostPhysicalBase, g_HostPml4Index,
          (UINT32)((HOST_PT_PD_COUNT * PT_ENTRY_COUNT * SIZE_2MB) >> 20));

    return STATUS_SUCCESS;
}

static
UINT64
HostPtiGva2GpaEx(
    _In_ UINT64 GuestCr3,
    _In_ PVOID  Gva
    )
{
    PML4_VIRTUAL_ADDRESS Vaddr;
    UINT64 DirectoryBase;

    __try
    {
        Vaddr.Address = Gva;
        DirectoryBase = GuestCr3 & ~0xFFFULL;

        /* PML4 */
        PGUEST_PML4E Pml4 = (PGUEST_PML4E)(g_HostPhysicalBase + DirectoryBase);
        GUEST_PML4E Pml4e = Pml4[Vaddr.Pml4Index];

        if (!Pml4e.Present)
            return 0;

        /* PDPT */
        PGUEST_PDPTE Pdpt = (PGUEST_PDPTE)(g_HostPhysicalBase + (Pml4e.PageFrameNumber << 12));
        GUEST_PDPTE Pdpte = Pdpt[Vaddr.PdptIndex];

        if (!Pdpte.Present)
            return 0;

        if (Pdpte.PageSize)
        {
            GUEST_PDPTE_1GB Pdpte1g;
            UINT64 Offset;
            Pdpte1g.Value = Pdpte.Value;
            Offset = ((UINT64)Vaddr.PdIndex << 21) |
                     ((UINT64)Vaddr.PtIndex << 12) |
                     Vaddr.Offset;
            return ((UINT64)Pdpte1g.PageFrameNumber << 30) + Offset;
        }

        /* PD */
        PGUEST_PDE Pd = (PGUEST_PDE)(g_HostPhysicalBase + (Pdpte.PageFrameNumber << 12));
        GUEST_PDE Pde = Pd[Vaddr.PdIndex];

        if (!Pde.Present)
            return 0;

        if (Pde.PageSize)
        {
            GUEST_PDE_2MB Pde2m;
            UINT64 Offset;
            Pde2m.Value = Pde.Value;
            Offset = ((UINT64)Vaddr.PtIndex << 12) | Vaddr.Offset;
            return ((UINT64)Pde2m.PageFrameNumber << 21) + Offset;
        }

        /* PT */
        PGUEST_PTE Pt = (PGUEST_PTE)(g_HostPhysicalBase + (Pde.PageFrameNumber << 12));
        GUEST_PTE Pte = Pt[Vaddr.PtIndex];

        if (!Pte.Present)
            return 0;

        return ((UINT64)Pte.PageFrameNumber << 12) + Vaddr.Offset;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

/* Internal: GPA -> host VA.  Requires host CR3 loaded. */
static
FORCEINLINE
PVOID
HostPtiGpa2Hva(
    _In_ UINT64 Gpa
    )
{
    if (Gpa == 0)
        return NULL;
    return g_HostPhysicalBase + Gpa;
}

UINT64
HostPtGva2Gpa(
    _In_ UINT64 GuestCr3,
    _In_ PVOID  Gva
    )
{
    UINT64 PrevCr3, Pa;

    PrevCr3 = __readcr3();
    __writecr3(g_HostCr3);

    Pa = HostPtiGva2GpaEx(GuestCr3, Gva);

    __writecr3(PrevCr3);
    return Pa;
}

PVOID
HostPtGva2Hva(
    _In_ UINT64 GuestCr3,
    _In_ PVOID  Gva
    )
{
    UINT64 Gpa = HostPtGva2Gpa(GuestCr3, Gva);
    return HostPtiGpa2Hva(Gpa);
}

SIZE_T
HostPtReadGuestVirtual(
    _In_  UINT64 GuestCr3,
    _In_  PVOID  Gva,
    _Out_writes_bytes_(Size) PVOID Buffer,
    _In_  SIZE_T Size
    )
{
    PUINT8 Src = (PUINT8)Gva;
    PUINT8 Dst = (PUINT8)Buffer;
    SIZE_T BytesRead = 0;
    SIZE_T BytesRet  = 0;
    UINT64 PrevCr3;

    PrevCr3 = __readcr3();
    __writecr3(g_HostCr3);

    while (BytesRead < Size)
    {
        PVOID  MappedSrc;
        SIZE_T ChunkSize;

        MappedSrc = HostPtiGpa2Hva(
                        HostPtiGva2GpaEx(GuestCr3, Src + BytesRead));
        ChunkSize = min(Size - BytesRead,
                        PAGE_SIZE - (((UINT64)(Src + BytesRead)) & 0xFFF));

        if (MappedSrc == NULL)
        {
            BytesRead += ChunkSize;
            continue;
        }

        __try
        {
            RtlCopyMemory(Dst + BytesRead, MappedSrc, ChunkSize);
            BytesRet += ChunkSize;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            /* Skip this page on fault */
        }

        BytesRead += ChunkSize;
    }

    __writecr3(PrevCr3);
    return BytesRet;
}

SIZE_T
HostPtWriteGuestVirtual(
    _In_  UINT64 GuestCr3,
    _In_  PVOID  Gva,
    _In_reads_bytes_(Size) PVOID Buffer,
    _In_  SIZE_T Size
    )
{
    PUINT8 Dst = (PUINT8)Gva;
    PUINT8 Src = (PUINT8)Buffer;
    SIZE_T BytesWritten = 0;
    SIZE_T BytesRet     = 0;
    UINT64 PrevCr3;

    PrevCr3 = __readcr3();
    __writecr3(g_HostCr3);

    while (BytesWritten < Size)
    {
        PVOID  MappedDst;
        SIZE_T ChunkSize;

        MappedDst = HostPtiGpa2Hva(
                        HostPtiGva2GpaEx(GuestCr3, Dst + BytesWritten));
        ChunkSize = min(Size - BytesWritten,
                        PAGE_SIZE - (((UINT64)(Dst + BytesWritten)) & 0xFFF));

        if (MappedDst == NULL)
        {
            BytesWritten += ChunkSize;
            continue;
        }

        __try
        {
            RtlCopyMemory(MappedDst, Src + BytesWritten, ChunkSize);
            BytesRet += ChunkSize;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            /* Skip this page on fault */
        }

        BytesWritten += ChunkSize;
    }

    __writecr3(PrevCr3);
    return BytesRet;
}

SIZE_T
HostPtCopyVirtual(
    _In_ UINT64 SrcCr3,
    _In_ PVOID  SrcGva,
    _In_ UINT64 DstCr3,
    _In_ PVOID  DstGva,
    _In_ SIZE_T Size
    )
{
    PUINT8 Src = (PUINT8)SrcGva;
    PUINT8 Dst = (PUINT8)DstGva;
    SIZE_T Done = 0;
    UINT64 PrevCr3;

    PrevCr3 = __readcr3();
    __writecr3(g_HostCr3);

    while (Done < Size)
    {
        PVOID  SrcHva, DstHva;
        SIZE_T SrcRem, DstRem, Chunk;

        SrcHva = HostPtiGpa2Hva(HostPtiGva2GpaEx(SrcCr3, Src + Done));
        DstHva = HostPtiGpa2Hva(HostPtiGva2GpaEx(DstCr3, Dst + Done));

        if (SrcHva == NULL || DstHva == NULL)
            break;

        /* Chunk = min(remaining, src page remainder, dst page remainder) */
        Chunk  = Size - Done;
        SrcRem = PAGE_SIZE - (((UINT64)(Src + Done)) & 0xFFF);
        DstRem = PAGE_SIZE - (((UINT64)(Dst + Done)) & 0xFFF);
        if (SrcRem < Chunk) Chunk = SrcRem;
        if (DstRem < Chunk) Chunk = DstRem;

        __try
        {
            RtlCopyMemory(DstHva, SrcHva, Chunk);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            break;
        }

        Done += Chunk;
    }

    __writecr3(PrevCr3);
    return Done;
}

VOID
HostPtFree(
    VOID
    )
{
    if (g_HostPageTables != NULL)
    {
        if (g_Fwa.Initialized)
            MmUnmapIoSpace(g_HostPageTables,
                ((sizeof(HOST_PAGE_TABLES) + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE);
        else
            UtilFreeContiguousPages(g_HostPageTables);
        g_HostPageTables = NULL;
    }

    g_HostCr3 = 0;
    g_HostPhysicalBase = NULL;
}
