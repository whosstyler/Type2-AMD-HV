/**
 * @file npt_hook.h
 * @brief NPT hook manager - page-level interception.
 *
 * Each hook entry tracks an original page and a pre-allocated shadow page.
 * On hook installation:
 *   - npt_main:  target PFN keeps original, but NX is set (reads see original)
 *   - npt_hooks: target PFN is swapped to shadow, NX cleared (exec sees shadow)
 *
 * The #NPF handler swaps NCR3 between the two sets to create an invisible
 * split between what the guest reads and what it executes.
 */
#pragma once

#include "npt.h"

#define NPT_HOOK_MAX_ENTRIES    64

typedef struct _NPT_HOOK_PAGE {
    PVOID   Va;
    UINT64  PhysicalAddress;
    UINT64  Pfn;
} NPT_HOOK_PAGE;

typedef struct _NPT_HOOK_ENTRY {
    NPT_HOOK_PAGE   OriginalPage;
    NPT_HOOK_PAGE   ShadowPage;         /* pre-allocated, holds patched copy */
    UINT64          ProcessCr3;
    BOOLEAN         Used;
    BOOLEAN         ExecuteOnlyOnce;
    BOOLEAN         Executed;
    UINT8           _Pad;
} NPT_HOOK_ENTRY, *PNPT_HOOK_ENTRY;

/* Pointer declarations are at the bottom of the file - they reference
 * the typedefs (NPT_HOOK_ENTRY, NPT_INTERCEPTION_ENTRY) which are
 * declared further down. */



/**
 * Initialize the hook manager. Pre-allocates shadow pages.
 * Call once at PASSIVE_LEVEL before virtualization.
 */
NTSTATUS
NptHookInit(
    VOID
    );

/**
 * Clean up hook resources.
 */
VOID
NptHookCleanup(
    VOID
    );

/**
 * Install a hook on a guest virtual address.
 *
 * @param Cr3         Guest CR3 of the target process.
 * @param TargetVa    Guest VA of the page to hook.
 * @param PatchBytes  Bytes to write into the shadow page at the target offset.
 * @param PatchLen    Length of the patch.
 * @param PatchOffset Offset within the page where PatchBytes are applied.
 * @param Npt         Shared NPT context.
 *
 * @return TRUE on success.
 */
BOOLEAN
NptHookInstall(
    _In_ UINT64 Cr3,
    _In_ UINT64 TargetVa,
    _In_reads_bytes_opt_(PatchLen) PVOID PatchBytes,
    _In_ UINT32 PatchLen,
    _In_ UINT32 PatchOffset,
    _In_ PNPT_CONTEXT Npt
    );

/**
 * Remove a hook by original physical address.
 * Restores PFN and permissions in both NPT sets.
 *
 * @return TRUE if found and removed.
 */
BOOLEAN
NptHookRemove(
    _In_ UINT64 OriginalPa,
    _In_ PNPT_CONTEXT Npt
    );

/**
 * Find a hook entry matching the given physical address.
 * Checks both original and shadow PFNs.
 *
 * @return Hook entry, or NULL if not found.
 */
PNPT_HOOK_ENTRY
NptHookFindByPa(
    _In_ UINT64 PhysicalAddress
    );

/**
 * Hide a region of hypervisor memory from the guest.
 *
 * In npt_main: PFN is replaced with the dummy (zeroed) page, NX set.
 * In npt_hooks: PFN is kept original, NX cleared (exec still works).
 * Guest reads see zeros; execution via npt_hooks still uses real code.
 *
 * @return Number of pages hidden.
 */
INT32
NptHideMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ PVOID BaseAddress,
    _In_ SIZE_T SizeInBytes
    );

/**
 * Unhide a previously hidden region of hypervisor memory.
 *
 * Restores the real PFN from npt_hooks back into npt_main for each page
 * that is currently pointing to the dummy page.  Must be called before
 * reusing the hidden memory for anything else.
 *
 * @return Number of pages unhidden.
 */
INT32
NptUnhideMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ PVOID BaseAddress,
    _In_ SIZE_T SizeInBytes
    );

/**
 * Hide a region of a guest process's virtual memory at the NPT level.
 *
 * Walks the guest page tables using Cr3 to resolve each GVA to a GPA,
 * then replaces the PFN in npt_main with the dummy page (reads see zeros)
 * and keeps the real PFN in npt_hooks (execution still works).
 *
 * @return Number of pages hidden.
 */
INT32
NptHideGuestMemory(
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 Cr3,
    _In_ UINT64 VirtualBase,
    _In_ SIZE_T Size
    );

/**
 * Hide all hypervisor-owned memory regions from the guest.
 * Hides: VCPU array, VMM stacks, SVM vcores, host IDT, host page tables.
 * Driver image is deferred to NptHideDriverImage (called on first client ping).
 *
 * NPT structures are NOT hidden - the hardware page walker needs them.
 * FWA-backed allocations are already invisible to Windows but are still
 * identity-mapped in NPT; this hides those too.
 *
 * @return Total pages hidden.
 */
INT32
NptHideHypervisorPages(
    _In_ PNPT_CONTEXT Npt
    );

/**
 * Hide the driver image (.text, .data, .rdata) from the guest.
 * Deferred from NptHideHypervisorPages because DriverEntry is still
 * executing from the image at boot time.  Call once from the first
 * client VMMCALL after DriverEntry has returned.
 *
 * @return Pages hidden (0 if already done or no valid image).
 */
INT32
NptHideDriverImage(
    _In_ PNPT_CONTEXT Npt
    );

/**
 * Signal all other VCPUs to flush their NPT TLB on next VMEXIT.
 * Call after modifying shared NPT entries (hook install/remove/hide).
 */
VOID
NptBroadcastTlbFlush(
    _In_ UINT32 CurrentCpuIndex
);

/**
 * Acquire / release the hook array lock.
 */
VOID NptHookLock(VOID);
VOID NptHookUnlock(VOID);

/*
 *  NPT Interception - VMEXIT-dispatched function hooks
 *  Unlike NPT hooks (shadow page + byte patch), interceptions keep the
 *  same PFN in both tables and only toggle NX.  Execute in npt_main
 *  triggers #NPF → handler runs C code with full VMCB access → NCR3
 *  swaps to npt_hooks to let the original function execute.
 *  No trampolines, no code caves, no assembly stubs.
 */
struct _SVM_VCORE;  /* forward decl - avoids pulling svm.h into this header */

/**
 * Interception handler callback.
 * Called from the #NPF handler when the guest executes an intercepted function.
 *
 * @return TRUE:  function was skipped (handler modified RIP/RSP).
 *                NCR3 stays npt_main - the guest continues elsewhere.
 *         FALSE: let the original function execute.
 *                NCR3 will be swapped to npt_hooks by the caller.
 */
typedef BOOLEAN (*PNPT_INTERCEPTION_HANDLER)(struct _SVM_VCORE *Vcore);

#define NPT_INTERCEPTION_MAX    8

typedef struct _NPT_INTERCEPTION_ENTRY {
    UINT64  TargetVa;                   /* Kernel VA of function entry */
    PNPT_INTERCEPTION_HANDLER Handler;
    BOOLEAN Active;
} NPT_INTERCEPTION_ENTRY, *PNPT_INTERCEPTION_ENTRY;

/*
 * The hook/interception tables are NOT extern .data globals - they're
 * allocated from FWA memory at init (NptHookInit). Keeping them off the
 * standard .data/.bss sections prevents trivial signature scans of the
 * driver image from finding the array layout.
 */
extern PNPT_HOOK_ENTRY          g_NptHooks;
extern volatile LONG *          g_NptHookLockPtr;
extern PNPT_INTERCEPTION_ENTRY  g_NptInterceptions;

/**
 * Install an NPT interception on a kernel function.
 *
 * Marks the target page NX in npt_main (execute → #NPF) and NX-clear
 * in npt_hooks (execute works).  Same PFN in both - no shadow page.
 * The handler is called from the #NPF execute-fault path.
 *
 * @return TRUE on success.
 */
BOOLEAN
NptInstallInterception(
    _In_ PNPT_CONTEXT Npt,
    _In_ UINT64 TargetVa,
    _In_ PNPT_INTERCEPTION_HANDLER Handler
    );

/**
 * Check if the faulting RIP matches a registered interception.
 * Called from the #NPF execute-fault path (npt_main → npt_hooks direction).
 *
 * @return TRUE if handler fired and skipped the function (RIP modified).
 *         FALSE if no match, or handler wants original to execute.
 */
BOOLEAN
NptDispatchInterception(
    _Inout_ struct _SVM_VCORE *Vcore
    );
