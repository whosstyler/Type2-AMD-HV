/**
 * @file shared.h
 * @brief Hypercall codes and structures shared between kernel and usermode.
 *
 * Include this header from both the driver and the client application.
 * It must remain free of kernel-only dependencies.
 *
 * Calling convention (follows svm_hv_2 reference):
 *   RCX = HV_HYPERCALL_REQUEST  (magic upper 32 | code lower 32)
 *   RDX = pointer to parameter struct (guest VA, or 0 if none)
 *   RAX = status return (HV_STATUS_*)
 *
 * Usermode invocation:
 *   extern void __vmmcall(UINT64 rcx, void* rdx);  // asm: vmmcall; ret
 */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
typedef unsigned __int64 UINT64;
typedef unsigned int     UINT32;
typedef unsigned short   UINT16;
typedef unsigned char    UINT8;
typedef UINT64           SIZE_T;
#endif

#define HV_HYPERCALL_MAGIC  0x56414343  /* "VACC" */

#pragma warning(push)
#pragma warning(disable : 4201)

typedef union _HV_HYPERCALL_REQUEST {
    UINT64 Value;
    struct {
        UINT32 Code;        /* Lower 32 bits: HV_HYPERCALL_CODE */
        UINT32 Magic;       /* Upper 32 bits: must be HV_HYPERCALL_MAGIC */
    };
} HV_HYPERCALL_REQUEST;

#pragma warning(pop)

typedef enum _HV_HYPERCALL_CODE {
    HvCallPing                  = 0x0001,
    HvCallDevirtualize          = 0x0002,
    HvCallReadVirtualMemory     = 0x0003,
    HvCallWriteVirtualMemory    = 0x0004,
    HvCallGetEprocess           = 0x0005,
    HvCallGetCr3                = 0x0006,
    HvCallInstallNptHook        = 0x0007,
    HvCallRemoveNptHook         = 0x0008,
    HvCallHideMemory            = 0x0009,
    HvCallHideProcessMemory     = 0x000A,
    HvCallHideHypervisor        = 0x000B,
} HV_HYPERCALL_CODE;

#define HV_STATUS_SUCCESS               0x00000000
#define HV_STATUS_INVALID_HYPERCALL     0x00000001
#define HV_STATUS_INVALID_PARAMETER     0x00000002
#define HV_STATUS_ACCESS_DENIED         0x00000003
#define HV_STATUS_NOT_SUPPORTED         0x00000004

/**
 * HvCallGetEprocess
 *
 * Walks ActiveProcessLinks from PsInitialSystemProcess to find EPROCESS by PID.
 */
typedef struct _HV_GET_EPROCESS_REQUEST {
    UINT32 ProcessId;       /* In:  target PID */
    UINT32 _Pad;
    UINT64 Eprocess;        /* Out: EPROCESS pointer (kernel VA) */
} HV_GET_EPROCESS_REQUEST, *PHV_GET_EPROCESS_REQUEST;

/**
 * HvCallGetCr3
 *
 * Reads KPROCESS.DirectoryTableBase from the given EPROCESS.
 */
typedef struct _HV_GET_CR3_REQUEST {
    UINT64 Eprocess;        /* In:  EPROCESS pointer (kernel VA) */
    UINT64 Cr3;             /* Out: DirectoryTableBase */
} HV_GET_CR3_REQUEST, *PHV_GET_CR3_REQUEST;

/**
 * HvCallReadVirtualMemory / HvCallWriteVirtualMemory
 *
 * Read:  copies from SourceAddress (in TargetCr3) to DestAddress (in caller).
 * Write: copies from SourceAddress (in caller) to DestAddress (in TargetCr3).
 *
 * Size is updated with the actual bytes transferred on return.
 */
typedef struct _HV_RW_MEMORY_REQUEST {
    UINT64 TargetCr3;       /* Directory base of target process */
    UINT64 SourceAddress;   /* Source guest VA */
    UINT64 DestAddress;     /* Destination guest VA */
    UINT64 Size;            /* In: bytes requested, Out: bytes transferred */
} HV_RW_MEMORY_REQUEST, *PHV_RW_MEMORY_REQUEST;

/**
 * HvCallInstallNptHook
 *
 * Installs an NPT page-level hook on a target guest virtual address.
 * The shadow page will contain a copy of the original page with PatchBytes
 * applied at PatchOffset.
 */
typedef struct _HV_NPT_HOOK_REQUEST {
    UINT64 TargetCr3;       /* In: CR3 of the target process */
    UINT64 TargetAddress;   /* In: guest VA of the page to hook */
    UINT64 PatchBuffer;     /* In: guest VA of patch bytes (in caller) */
    UINT32 PatchLength;     /* In: length of patch */
    UINT32 PatchOffset;     /* In: offset within page to apply patch */
} HV_NPT_HOOK_REQUEST, *PHV_NPT_HOOK_REQUEST;

/**
 * HvCallRemoveNptHook
 *
 * Removes an NPT hook by target guest virtual address.
 */
typedef struct _HV_NPT_UNHOOK_REQUEST {
    UINT64 TargetCr3;       /* In: CR3 of the target process */
    UINT64 TargetAddress;   /* In: guest VA of the hooked page */
} HV_NPT_UNHOOK_REQUEST, *PHV_NPT_UNHOOK_REQUEST;

/**
 * HvCallHideMemory
 *
 * Hides a range of guest virtual memory from reads (replaces with zeros).
 * The memory remains executable via the npt_hooks table set.
 */
typedef struct _HV_HIDE_MEMORY_REQUEST {
    UINT64 BaseAddress;     /* In: guest VA base (page-aligned) */
    UINT64 Size;            /* In: size in bytes */
    UINT32 PagesHidden;     /* Out: number of pages hidden */
    UINT32 _Pad;
} HV_HIDE_MEMORY_REQUEST, *PHV_HIDE_MEMORY_REQUEST;

/**
 * HvCallHideProcessMemory
 *
 * Hides a range of a process's virtual memory at the NPT level.
 * Walks the guest page tables (using TargetCr3) to resolve GVA -> GPA,
 * then replaces the PFN in npt_main with a zeroed dummy page.
 * The real PFN is kept in npt_hooks so the process can still execute.
 * Other processes reading those physical pages see zeros.
 */
typedef struct _HV_HIDE_PROCESS_MEMORY_REQUEST {
    UINT64 TargetCr3;       /* In: CR3 of target process */
    UINT64 VirtualBase;     /* In: start VA (page-aligned) */
    UINT64 VirtualSize;     /* In: size in bytes */
    UINT32 PagesHidden;     /* Out: pages hidden */
    UINT32 _Pad;
} HV_HIDE_PROCESS_MEMORY_REQUEST, *PHV_HIDE_PROCESS_MEMORY_REQUEST;
