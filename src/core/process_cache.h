/**
 * @file process_cache.h
 * @brief Process cache with VMCB-captured CR3 values.
 *
 * Instead of reading CR3 from EPROCESS+0x28 (which can be stale due to
 * KVAS/KVA shadow CR3 rotation), CR3 is captured live from the VMCB
 * StateSaveArea.Cr3 when a process makes a hypercall.
 *
 * The cache is populated lazily: on each VMMCALL, we identify the calling
 * EPROCESS via KPRCB->CurrentThread->ApcState.Process and store the
 * live VMCB CR3 alongside it.
 */
#pragma once

#include <ntddk.h>

#define PROCESS_CACHE_MAX_ENTRIES   4096

typedef struct _EPROCESS_CACHED {
    UINT64  Eprocess;           /* Kernel VA of EPROCESS */
    UINT64  DirectoryBase;      /* CR3 captured from VMCB */
    UINT32  ProcessId;
    UINT32  _Pad;
} EPROCESS_CACHED, *PEPROCESS_CACHED;

typedef struct _PROCESS_CACHE {
    EPROCESS_CACHED     Entries[PROCESS_CACHE_MAX_ENTRIES];
    volatile LONG       Count;
    volatile LONG       Lock;           /* Simple spinlock (0 = free, 1 = held) */
    volatile LONG       Initialized;    /* Set after first full process list walk */
} PROCESS_CACHE, *PPROCESS_CACHE;

extern PROCESS_CACHE g_ProcessCache;

typedef struct _HV_DYNAMIC_OFFSETS {
    UINT16  EprocessDirectoryTableBase;     /* KPROCESS.DirectoryTableBase */
    UINT16  PrcbCurrentThread;              /* KPRCB.CurrentThread */
    UINT16  KThreadApcProcess;              /* KTHREAD offset to ApcState.Process */
    UINT16  _Pad0;
    UINT64  KiProcessorBlock;               /* Array of KPRCB pointers */
    UINT64  PsActiveProcessHead;            /* Head of ActiveProcessLinks */
    UINT64  MmPfnDatabase;
    UINT64  PteBase;

    /* EPROCESS offsets - from the driver init (PsGetProcessId trick) */
    UINT32  EprocessUniqueProcessId;
    UINT32  EprocessActiveProcessLinks;
} HV_DYNAMIC_OFFSETS, *PHV_DYNAMIC_OFFSETS;

extern HV_DYNAMIC_OFFSETS g_DynOffsets;

/**
 * Initialize the process cache. Call once at PASSIVE_LEVEL.
 */
VOID
ProcessCacheInit(
    VOID
    );

/**
 * Acquire/release the cache spinlock. Used during writes.
 */
VOID ProcessCacheLock(VOID);
VOID ProcessCacheUnlock(VOID);

/**
 * Update or insert a process entry.
 * Called from VMMCALL handler with the live VMCB CR3.
 */
VOID
ProcessCacheUpdate(
    _In_ UINT64 Eprocess,
    _In_ UINT64 Cr3,
    _In_ UINT32 ProcessId
    );

/**
 * Look up cached CR3 by EPROCESS pointer.
 * Returns 0 if not found.
 */
UINT64
ProcessCacheGetCr3(
    _In_ UINT64 Eprocess
    );

/**
 * Look up cached EPROCESS by PID.
 * Returns 0 if not found.
 */
UINT64
ProcessCacheGetEprocess(
    _In_ UINT32 ProcessId
    );

/**
 * Remove a process from the cache (on process exit).
 */
VOID
ProcessCacheRemove(
    _In_ UINT64 Eprocess
    );

/**
 * Extract dynamic offsets from KDDEBUGGER_DATA64 via the crash dump trick.
 * Must be called at PASSIVE_LEVEL before virtualization.
 */
NTSTATUS
DynOffsetsInit(
    VOID
    );

/**
 * Derive EPROCESS offsets from PsGetProcessId disassembly.
 * Sets EprocessUniqueProcessId and EprocessActiveProcessLinks.
 */
NTSTATUS
DynOffsetsInitEprocess(
    VOID
    );
