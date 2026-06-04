/**
 * @file paging.h
 * @brief Guest paging structures (PML4E, PDPTE, PDE, PTE).
 *
 * These are the standard x86-64 page table entries used for walking
 * guest CR3.
 *
 * NPT entries are NOT defined here; those live in arch/amd/npt.h
 * since the NPT bitfield layout differs from standard paging.
 */
#pragma once

#include <ntddk.h>

#pragma warning(push)
#pragma warning(disable : 4201)

typedef union _GUEST_PML4E {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Ignored1             : 1;
        UINT64 PageSize             : 1;    /* must be 0 */
        UINT64 Ignored2             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved             : 4;
        UINT64 Ignored3             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PML4E, *PGUEST_PML4E;
C_ASSERT(sizeof(GUEST_PML4E) == sizeof(UINT64));

typedef union _GUEST_PDPTE {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;    /* valid only if PageSize=1 (1GB page) */
        UINT64 PageSize             : 1;    /* 1 = maps a 1GB page */
        UINT64 Ignored1             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved             : 4;
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PDPTE, *PGUEST_PDPTE;
C_ASSERT(sizeof(GUEST_PDPTE) == sizeof(UINT64));

typedef union _GUEST_PDE {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;    /* valid only if PageSize=1 (2MB page) */
        UINT64 PageSize             : 1;    /* 1 = maps a 2MB page */
        UINT64 Ignored1             : 4;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved             : 4;
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PDE, *PGUEST_PDE;
C_ASSERT(sizeof(GUEST_PDE) == sizeof(UINT64));

typedef union _GUEST_PTE {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;
        UINT64 PageAccessType       : 1;
        UINT64 Global               : 1;
        UINT64 Ignored1             : 3;
        UINT64 PageFrameNumber      : 36;
        UINT64 Reserved             : 4;
        UINT64 Ignored2             : 7;
        UINT64 ProtectionKey        : 4;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PTE, *PGUEST_PTE;
C_ASSERT(sizeof(GUEST_PTE) == sizeof(UINT64));

typedef union _GUEST_PDE_2MB {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;
        UINT64 PageSize             : 1;    /* must be 1 */
        UINT64 Global               : 1;
        UINT64 Ignored1             : 3;
        UINT64 Pat                  : 1;
        UINT64 Reserved             : 8;    /* bits 20:13, must be 0 */
        UINT64 PageFrameNumber      : 31;   /* bits 51:21 - PA >> 21 */
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PDE_2MB, *PGUEST_PDE_2MB;
C_ASSERT(sizeof(GUEST_PDE_2MB) == sizeof(UINT64));

typedef union _GUEST_PDPTE_1GB {
    UINT64 Value;
    struct {
        UINT64 Present              : 1;
        UINT64 ReadWrite            : 1;
        UINT64 UserSupervisor       : 1;
        UINT64 PageWriteThrough     : 1;
        UINT64 PageCacheDisable     : 1;
        UINT64 Accessed             : 1;
        UINT64 Dirty                : 1;
        UINT64 PageSize             : 1;    /* must be 1 */
        UINT64 Global               : 1;
        UINT64 Ignored1             : 3;
        UINT64 Pat                  : 1;
        UINT64 Reserved             : 17;   /* bits 29:13, must be 0 */
        UINT64 PageFrameNumber      : 22;   /* bits 51:30 - PA >> 30 */
        UINT64 Ignored2             : 11;
        UINT64 ExecuteDisable       : 1;
    };
} GUEST_PDPTE_1GB, *PGUEST_PDPTE_1GB;
C_ASSERT(sizeof(GUEST_PDPTE_1GB) == sizeof(UINT64));

#define PT_ENTRY_COUNT              512

#pragma warning(pop)
