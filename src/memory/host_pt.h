/**
 * @file host_pt.h
 * @brief Host page tables - 512 GB identity-mapped physical memory.
 *
 * The host page tables are a copy of the system PML4 with one extra
 * entry that identity-maps 512 GB of physical memory using 2 MB pages.
 * After switching CR3 to g_HostCr3 before VMRUN, the VMM can access
 * any guest physical address via:
 *
 *     *(g_HostPhysicalBase + gpa)
 *
 * Built once during HvInitialize, shared by all CPUs.
 */
#pragma once

#include "paging.h"

#pragma warning(push)
#pragma warning(disable : 4201)

/*
 * 512 page directories x 512 entries x 2 MB = 512 GB coverage.
 * PML4 index 255 (VA 0x7F8000000000) by default, scanned if occupied.
 */
#define HOST_PT_PD_COUNT            512
#define HOST_PT_DEFAULT_PML4_INDEX  255

typedef struct DECLSPEC_ALIGN(PAGE_SIZE) _HOST_PAGE_TABLES {
    DECLSPEC_ALIGN(PAGE_SIZE) GUEST_PML4E   Pml4[PT_ENTRY_COUNT];
    DECLSPEC_ALIGN(PAGE_SIZE) GUEST_PDPTE   Pdpt[PT_ENTRY_COUNT];
    DECLSPEC_ALIGN(PAGE_SIZE) GUEST_PDE_2MB Pds[HOST_PT_PD_COUNT][PT_ENTRY_COUNT];
} HOST_PAGE_TABLES, *PHOST_PAGE_TABLES;

/* Virtual address decomposition for page table walks */
typedef union _PML4_VIRTUAL_ADDRESS {
    PVOID Address;
    struct {
        UINT64 Offset    : 12;
        UINT64 PtIndex   : 9;
        UINT64 PdIndex   : 9;
        UINT64 PdptIndex : 9;
        UINT64 Pml4Index : 9;
        UINT64 SignExtend : 16;
    };
} PML4_VIRTUAL_ADDRESS;

extern PHOST_PAGE_TABLES g_HostPageTables;
extern UINT64            g_HostCr3;
extern UINT64            g_HostPml4Index;
extern PUINT8            g_HostPhysicalBase;

/* Lifecycle */
NTSTATUS HostPtBuild(VOID);
VOID     HostPtFree(VOID);

/* GVA translation - switches to host CR3 internally, safe from any context */
UINT64 HostPtGva2Gpa(_In_ UINT64 GuestCr3, _In_ PVOID Gva);
PVOID  HostPtGva2Hva(_In_ UINT64 GuestCr3, _In_ PVOID Gva);

/* Guest memory access - switches to host CR3 once, returns bytes transferred */
SIZE_T HostPtReadGuestVirtual(_In_ UINT64 GuestCr3, _In_ PVOID Gva,
                              _Out_writes_bytes_(Size) PVOID Buffer, _In_ SIZE_T Size);
SIZE_T HostPtWriteGuestVirtual(_In_ UINT64 GuestCr3, _In_ PVOID Gva,
                               _In_reads_bytes_(Size) PVOID Buffer, _In_ SIZE_T Size);

/* Cross-process copy - src address space to dst address space, page-boundary safe */
SIZE_T HostPtCopyVirtual(_In_ UINT64 SrcCr3, _In_ PVOID SrcGva,
                         _In_ UINT64 DstCr3, _In_ PVOID DstGva,
                         _In_ SIZE_T Size);

#pragma warning(pop)
