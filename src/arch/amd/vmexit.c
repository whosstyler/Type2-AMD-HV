/**
 * @file vmexit.c (AMD)
 * @brief AMD SVM VM-exit handler.
 *
 * Handles: MSR (read/write), VMMCALL, VMRUN, INVALID, and unknown exit codes.
 * Uses shadow EFER and HSAVE_PA to hide virtualization from the guest.
 * Clean devirtualization via machine frame + iretq in the asm loop.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - VMCB EXITCODE/EXITINFO1/EXITINFO2/nRIP: Vol 2 §15.7.1 p.456.
 *   - SVM intercept codes (which EXITCODE values we receive):
 *     Vol 2 Table C-1 p.607.
 *   - MSR intercept processing:        Vol 2 §15.11 p.465.
 *   - #VMEXIT(NPF) EXITINFO1 layout:   Vol 2 §15.25.6 p.497.
 *                                       Present (bit 0), R/W (bit 1),
 *                                       User (bit 2), Reserved (bit 3),
 *                                       Execute (bit 4),
 *                                       FinalGpaFault (bit 32),
 *                                       GuestPtWalkFault (bit 33).
 *   - Event injection:                Vol 2 §15.20 p.478 - EVENTINJ
 *                                       fields: Vector/TYPE/EV/Valid.
 *   - nRIP advance past intercepted instruction: Vol 2 §15.7.1 p.456 -
 *     if NRIP save is supported, EXITINFO1's instruction boundary is
 *     in nRIP. We copy it to VMCB.RIP unless the handler sets StopNrip
 *     (e.g. #NPF re-executes the same instruction).
 *   - Disabling SVM:                  Vol 2 §15.4 p.449 - clear
 *                                       EFER.SVME before any non-SVM
 *                                       work. STGI re-enables NMI/SMI
 *                                       delivery.
 */
#include "vmexit.h"
#include "svm.h"
#include "npt.h"
#include "npt_hook.h"
#include "../../core/hv.h"
#include "../../core/process_cache.h"
#include "../../shared/shared.h"
#include "../../memory/host_pt.h"
#include "../../util/log.h"

#include <intrin.h>

static VOID SvmiHandleMsr(_Inout_ PSVM_VCORE Vcore);
static VOID SvmiHandleVmmcall(_Inout_ PSVM_VCORE Vcore);
static VOID SvmiHandleNpf(_Inout_ PSVM_VCORE Vcore);
static BOOLEAN SvmiHandleStopHv(_Inout_ PSVM_VCORE Vcore);
static VOID SvmiInjectException(_Inout_ PSVM_VCORE Vcore, UINT8 Vector,
                                 BOOLEAN PushError, BOOLEAN StopNrip);

/*
 *  Helper: identify calling EPROCESS and cache VMCB CR3
 *  On every VMMCALL, read KPRCB->CurrentThread then KTHREAD.ApcState.Process
 *  to get the calling EPROCESS, then store the live VMCB CR3 in the process
 *  cache. This captures the real CR3 the CPU is using, not the value stored
 *  in EPROCESS (which may differ due to KVAS/KVA shadow).
 */
/*
 * Direct kernel read helper.  During VMEXIT the active CR3 is g_HostCr3
 * which contains the system PML4 - kernel VAs resolve natively.
 * __try protects against the unlikely case of a paged-out structure.
 */
static
BOOLEAN
SvmiReadKernelPtr(
    _In_  PVOID  KernelVa,
    _Out_ PVOID  Buffer,
    _In_  SIZE_T Size
    )
{
    __try
    {
        RtlCopyMemory(Buffer, KernelVa, Size);
        return TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        RtlZeroMemory(Buffer, Size);
        return FALSE;
    }
}

static
VOID
SvmiUpdateProcessCache(
    _In_ UINT64 GuestCr3,
    _In_ UINT32 CpuIndex
    )
{
    UINT64 KiProcBlock;
    UINT64 Prcb;
    UINT64 Thread;
    UINT64 CallerProcess;
    UINT64 Pid;

    KiProcBlock = g_DynOffsets.KiProcessorBlock;
    if (KiProcBlock == 0)
        return;

    /*
     * All reads below use direct kernel VA dereferences - the host CR3
     * (active during VMEXIT) maps the full kernel address space.
     */

    Prcb = 0;
    SvmiReadKernelPtr((PVOID)(KiProcBlock + ((UINT64)CpuIndex * 8)),
                      &Prcb, sizeof(UINT64));
    if (Prcb == 0)
        return;

    Thread = 0;
    SvmiReadKernelPtr((PVOID)(Prcb + g_DynOffsets.PrcbCurrentThread),
                      &Thread, sizeof(UINT64));
    if (Thread == 0)
        return;

    CallerProcess = 0;
    SvmiReadKernelPtr((PVOID)(Thread + g_DynOffsets.KThreadApcProcess),
                      &CallerProcess, sizeof(UINT64));
    if (CallerProcess == 0)
        return;

    Pid = 0;
    SvmiReadKernelPtr((PVOID)(CallerProcess + g_DynOffsets.EprocessUniqueProcessId),
                      &Pid, sizeof(UINT64));

    ProcessCacheUpdate(CallerProcess, GuestCr3, (UINT32)Pid);

    /*
     * On the first call, walk the entire ActiveProcessLinks list and
     * pre-populate the cache with every running process.
     */
    if (!g_ProcessCache.Initialized)
    {
        UINT64 InitialEprocess;
        UINT64 StartLink;
        UINT64 CurrentLink;
        UINT32 OffsetLinks;
        UINT32 OffsetPid;
        UINT32 Iterations;

        g_ProcessCache.Initialized = 1;

        InitialEprocess = g_HvContext.SystemEprocess;
        OffsetLinks = g_DynOffsets.EprocessActiveProcessLinks;
        OffsetPid   = g_DynOffsets.EprocessUniqueProcessId;

        if (InitialEprocess == 0 || OffsetLinks == 0)
            return;

        StartLink   = InitialEprocess + OffsetLinks;
        CurrentLink = 0;

        SvmiReadKernelPtr((PVOID)StartLink, &CurrentLink, sizeof(UINT64));

        for (Iterations = 0;
             CurrentLink && CurrentLink != StartLink && Iterations < 10000;
             Iterations++)
        {
            UINT64 Eprocess = CurrentLink - OffsetLinks;
            UINT64 WalkPid  = 0;

            SvmiReadKernelPtr((PVOID)(Eprocess + OffsetPid),
                              &WalkPid, sizeof(UINT64));

            if (WalkPid != 0)
            {
                UINT64 Dtb = 0;
                SvmiReadKernelPtr(
                    (PVOID)(Eprocess + g_DynOffsets.EprocessDirectoryTableBase),
                    &Dtb, sizeof(UINT64));

                ProcessCacheUpdate(Eprocess, Dtb, (UINT32)WalkPid);
            }

            SvmiReadKernelPtr((PVOID)CurrentLink,
                              &CurrentLink, sizeof(UINT64));
        }
    }
}

/*
 *  #NPF handler - dual-NCR3 swap for page-level hooks.
 *
 *  Two NPT sets share the same identity map but have opposite
 *  permissions on hooked pages.  On execute fault in npt_main, swap
 *  to npt_hooks (shadow page is executable).  On read/write fault in
 *  npt_hooks, swap back to npt_main (original page is readable).
 *  Non-present faults lazily populate 4KB PTEs.
 *
 *  Per Vol 2 §15.25.6 p.497 (EXITINFO1 for nested page fault):
 *    bit 0  Present      (0 = not present, 1 = protection fault)
 *    bit 1  ReadWrite    (1 = write fault)
 *    bit 2  User         (1 = user mode - always 1 for NPT)
 *    bit 3  ReservedBits (1 = reserved bit set in PTE)
 *    bit 4  Execute      (1 = instruction fetch fault)
 *    bit 32 FinalGpaFault (1 = fault on final guest PA translation)
 *    bit 33 GuestPtWalkFault (1 = fault walking guest page table)
 */
static
VOID
SvmiHandleNpf(
    _Inout_ PSVM_VCORE Vcore
    )
{
    PVMCB_CONTROL_AREA Control;
    NPT_EXITINFO1 ExitInfo;
    UINT64 FaultGpa;
    UINT64 MainNcr3;
    UINT64 HooksNcr3;
    PNPT_CONTEXT Npt;

    Control = &Vcore->GuestVmcb.Control;

    ExitInfo.Value = Control->ExitInfo1;
    FaultGpa       = Control->ExitInfo2;
    MainNcr3       = g_HvContext.NptMainNcr3;
    HooksNcr3      = g_HvContext.NptHooksNcr3;
    Npt            = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

    {
        static volatile LONG NpfLogCount = 0;
        if (InterlockedIncrement(&NpfLogCount) <= 20)
        {
            HvLog("NPF: GPA=0x%llX info=0x%llX P=%d W=%d X=%d ncr3=%s\n",
                  FaultGpa, ExitInfo.Value,
                  (int)ExitInfo.Present, (int)ExitInfo.ReadWrite,
                  (int)ExitInfo.Execute,
                  (Control->NCr3 == MainNcr3) ? "main" : "hooks");
        }
    }

    /* NPF re-executes the faulting instruction - suppress NRip advance */
    Vcore->Storage.StopNrip = 1;

    /*
     * Negative-translation flush. AMD CPUs cache "not-present" TLB entries
     * (Vol 2 §15.16.1 p.475) - without flushing, a lazy-mapped page
     * causes an infinite NPF loop as the CPU retries with the stale
     * "not present" TLB entry instead of re-walking the now-valid NPT.
     *
     * Use TLB_CONTROL=3h ("flush this guest") instead of 1h ("flush all").
     * 1h is a global flush across all ASIDs; we have a single guest ASID
     * (=1), so 3h is functionally equivalent and cheaper. Vol 2
     * Table 15-9 p.476.
     */
    Control->VmcbCleanBits &= ~(1ULL << 4);
    Control->TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;

    /*
     * Case 1: page not present in the active NPT (Present == 0).
     *
     * Two sub-cases:
     *   a) On npt_main and the page is hooked (Present cleared by
     *      Hooks now use NX (not Present=0), so hook faults land in
     *      Case 2 (execute) instead of here.  This path is purely
     *      for genuinely unmapped GPAs.
     */
    if (!ExitInfo.Present)
    {
        BOOLEAN IsHooksTable = (Control->NCr3 == HooksNcr3);
        PNPT_TABLE_SET Set = IsHooksTable
            ? &Npt->Sets[NPT_TABLE_HOOKS]
            : &Npt->Sets[NPT_TABLE_MAIN];

        NptAssignPte(Set, Npt, FaultGpa, TRUE, TRUE, !IsHooksTable);
        return;
    }

    /*
     * Case 2: execute fault (NX violation).
     *
     * Covers both hooks and hidden pages:
     *   - npt_main hooked page:  NX=1, original PFN → swap to npt_hooks
     *   - npt_main hidden page:  NX=1, dummy PFN   → swap to npt_hooks
     *   - npt_hooks any page:    NX=1 (global)      → swap to npt_main
     *
     * Data reads/writes never fault (pages are Present+RW in both sets).
     * Only execute bounces between the two sets.
     */
    if (ExitInfo.Execute)
    {
        if (Control->NCr3 == HooksNcr3)
        {
            /* Leaving hooked/intercepted page - bounce back to npt_main */
            Control->NCr3 = MainNcr3;
        }
        else
        {
            /* Execute fault in npt_main - check interception dispatch
             * before swapping to npt_hooks.  If the handler fires and
             * skips the function (returns TRUE), stay in npt_main -
             * the handler already redirected RIP. */
            if (!NptDispatchInterception(Vcore))
                Control->NCr3 = HooksNcr3;
        }
        return;
    }

    /*
     * Fallback: unexpected protection fault - inject #GP.
     */
    SvmiInjectException(Vcore, EXCEPTION_VECTOR_GP, TRUE, TRUE);
}

/*
 *  Main exit handler - called from svm.asm with RCX = vcore->Self
 */
BOOLEAN
SvmHandleVmexit(
    _Inout_ PSVM_VCORE Vcore
    )
{
    PVMCB_CONTROL_AREA Control;
    UINT32 CpuIdx;

    Vcore->Storage.StopNrip = 0;

    Control = &Vcore->GuestVmcb.Control;

    /*
     * VMRUN does NOT clear TLB_CONTROL (Vol 2 §15.16.1 p.475). Reset
     * every exit so a flush request from one intercept doesn't
     * persist across all subsequent VMRUNs.
     */
    Control->TlbControl = SVM_TLB_CONTROL_DO_NOTHING;

    /*
     * Consume cross-core TLB flush requests. Other VCPUs set this flag
     * after modifying shared NPT entries. FLUSH_GUEST (=3h) is sufficient:
     * it covers our single guest ASID. Vol 2 Table 15-9 p.476.
     */
    CpuIdx = KeGetCurrentProcessorNumberEx(NULL);
    if (CpuIdx < g_HvContext.CpuCount &&
        InterlockedCompareExchange(
            &g_HvContext.VcpuArray[CpuIdx].NptTlbFlushPending, 0, 1) == 1)
    {
        Control->NCr3 = g_HvContext.NptMainNcr3;
        Control->VmcbCleanBits = 0;
        Control->TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
    }

    /*
     * Update process cache on NPT faults. Tracks the live VMCB CR3
     * for every actively-running process, handling EAC CR3 shuffling
     * for external read/write operations.
     */
    if (Control->ExitCode == SVM_EXIT_NPF)
    {
        SvmiUpdateProcessCache(Vcore->GuestVmcb.StateSave.Cr3, CpuIdx);
    }

    /* Dispatch on EXITCODE (Vol 2 §15.7.1 p.456). See Table C-1 p.607. */
    switch (Control->ExitCode)
    {
    case SVM_EXIT_VMMCALL:
        SvmiHandleVmmcall(Vcore);
        break;

    case SVM_EXIT_MSR:
        SvmiHandleMsr(Vcore);
        break;

    case SVM_EXIT_NPF:
        SvmiHandleNpf(Vcore);
        break;

    case SVM_EXIT_VMRUN:
        break;

    case SVM_EXIT_INVALID:
        Vcore->Storage.StopHv = 1;
        break;

    default:
        break;
    }

    /* Advance RIP to next instruction unless StopNrip is set */
    if (!Vcore->Storage.StopNrip)
    {
        Vcore->GuestVmcb.StateSave.Rip = Control->NRip;
    }

    /* If stop requested, do clean devirtualization. */
    if (Vcore->Storage.StopHv)
    {
        return SvmiHandleStopHv(Vcore);
    }

    return TRUE;    /* continue guest */
}

/*
 *  MSR handler - shadow EFER and HSAVE_PA, passthrough everything else.
 *
 *  Triggered when an MSR is accessed that has its bit set in the
 *  MSRPM pointed to by VMCB.MSRPM_BASE_PA. Vol 2 §15.11 p.465.
 *  EXITINFO1 bit 0 = 0 for RDMSR, 1 for WRMSR.
 */
static
VOID
SvmiHandleMsr(
    _Inout_ PSVM_VCORE Vcore
    )
{
    PVMCB_CONTROL_AREA Control;
    PVMCB_STATE_SAVE_AREA StateSave;
    PSVM_GUEST_CONTEXT Ctx;
    PSVM_STORAGE Storage;
    UINT32 MsrIndex;
    BOOLEAN IsWrite;
    UINT64 Value;

    Control   = &Vcore->GuestVmcb.Control;
    StateSave = &Vcore->GuestVmcb.StateSave;
    Ctx       = &Vcore->GuestContext;
    Storage   = &Vcore->Storage;

    MsrIndex = (UINT32)Ctx->Rcx;
    IsWrite  = (BOOLEAN)(Control->ExitInfo1 & 1);

    /* Validate MSR range - inject #GP for out-of-range MSRs */
    if (!((MsrIndex <= 0x00001FFF) ||
          ((MsrIndex >= 0xC0000000) && (MsrIndex <= 0xC0001FFF)) ||
          ((MsrIndex >= 0xC0010000) && (MsrIndex <= 0xC0011FFF))))
    {
        SvmiInjectException(Vcore, EXCEPTION_VECTOR_GP, TRUE, TRUE);
        return;
    }

    if (!IsWrite)
    {
        switch (MsrIndex)
        {
        case MSR_IA32_EFER:
            StateSave->Rax = (UINT32)(Storage->ShadowEfer & 0xFFFFFFFF);
            Ctx->Rdx       = (UINT32)(Storage->ShadowEfer >> 32);
            break;

        case MSR_VM_HSAVE_PA:
            StateSave->Rax = (UINT32)(Storage->ShadowHsavePa & 0xFFFFFFFF);
            Ctx->Rdx       = (UINT32)(Storage->ShadowHsavePa >> 32);
            break;

        default:
        {
            Value = __readmsr(MsrIndex);
            StateSave->Rax = (UINT32)(Value & 0xFFFFFFFF);
            Ctx->Rdx       = (UINT32)(Value >> 32);
            break;
        }
        }
    }
    else
    {
        Value = ((UINT64)(UINT32)Ctx->Rdx << 32) | (UINT32)StateSave->Rax;

        switch (MsrIndex)
        {
        case MSR_IA32_EFER:
        {
            IA32_EFER_MSR NewEfer;
            NewEfer.Value = Value;

            Storage->ShadowEfer = NewEfer.Value;

            NewEfer.SvmEnable = 1;
            StateSave->Efer = NewEfer.Value;
            break;
        }

        case MSR_VM_HSAVE_PA:
            Storage->ShadowHsavePa = Value;
            break;

        default:
            __writemsr(MsrIndex, Value);
            break;
        }
    }
}

/*
 *  VMMCALL handler - magic validation + command dispatch
 */
static
VOID
SvmiHandleVmmcall(
    _Inout_ PSVM_VCORE Vcore
    )
{
    HV_HYPERCALL_REQUEST Request;
    UINT64 GuestCr3;

    Request.Value = Vcore->GuestContext.Rcx;

    /* Validate magic - reject non-hypervisor VMMCALL attempts. */
    if (Request.Magic != HV_HYPERCALL_MAGIC)
    {
        {
            static volatile LONG VmmcallLogCount = 0;
            if (InterlockedIncrement(&VmmcallLogCount) <= 3)
            {
                HvLog("VMMCALL: non-magic RCX=0x%llX RIP=0x%llX CR3=0x%llX\n",
                      Request.Value, Vcore->GuestVmcb.StateSave.Rip,
                      Vcore->GuestVmcb.StateSave.Cr3);
            }
        }
        SvmiInjectException(Vcore, EXCEPTION_VECTOR_UD, FALSE, TRUE);
        return;
    }

    GuestCr3 = Vcore->GuestVmcb.StateSave.Cr3;

    /*
     * Capture the caller's EPROCESS + live VMCB CR3 on every VMMCALL -
     * the same way NPT faults capture the live CR3 for the process cache.
     */
    SvmiUpdateProcessCache(GuestCr3, KeGetCurrentProcessorNumberEx(NULL));

    switch ((HV_HYPERCALL_CODE)Request.Code)
    {
    case HvCallPing:
    {
        /*
         * The first client VMMCALL (initialize_hypervisor) hides the
         * driver image. By this point DriverEntry has returned and guest
         * RIP is in usermode, so hiding the driver image won't cause
         * cascading NPFs on the current instruction stream.
         */
        PNPT_CONTEXT PingNpt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;
        INT32 DriverHidden = NptHideDriverImage(PingNpt);

        if (DriverHidden > 0)
        {
            Vcore->GuestVmcb.Control.NCr3 = g_HvContext.NptMainNcr3;
            Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
            Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
            NptBroadcastTlbFlush(KeGetCurrentProcessorNumberEx(NULL));
        }

        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallDevirtualize:
        Vcore->Storage.StopHv = 1;
        break;

    case HvCallReadVirtualMemory:
    {
        PHV_RW_MEMORY_REQUEST Req;
        SIZE_T BytesDone;

        Req = (PHV_RW_MEMORY_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        BytesDone = HostPtCopyVirtual(
                        Req->TargetCr3, (PVOID)Req->SourceAddress,
                        GuestCr3,       (PVOID)Req->DestAddress,
                        (SIZE_T)Req->Size);

        Req->Size = (UINT64)BytesDone;
        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallWriteVirtualMemory:
    {
        PHV_RW_MEMORY_REQUEST Req;
        SIZE_T BytesDone;

        Req = (PHV_RW_MEMORY_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        BytesDone = HostPtCopyVirtual(
                        GuestCr3,       (PVOID)Req->SourceAddress,
                        Req->TargetCr3, (PVOID)Req->DestAddress,
                        (SIZE_T)Req->Size);

        Req->Size = (UINT64)BytesDone;
        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallGetEprocess:
    {
        PHV_GET_EPROCESS_REQUEST Req;
        UINT64 CachedEproc;

        Req = (PHV_GET_EPROCESS_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->ProcessId == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        /*
         * Try the process cache first (populated by SvmiUpdateProcessCache
         * on every VMMCALL, including the initial full process list walk).
         */
        CachedEproc = ProcessCacheGetEprocess(Req->ProcessId);

        if (CachedEproc != 0)
        {
            Req->Eprocess = CachedEproc;
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        }
        else
        {
            UINT32 OffsetLinks = g_DynOffsets.EprocessActiveProcessLinks;
            UINT32 OffsetPid   = g_DynOffsets.EprocessUniqueProcessId;
            UINT64 StartLink   = g_HvContext.SystemEprocess + OffsetLinks;
            UINT64 CurrentLink = 0;
            UINT32 Iterations;

            SvmiReadKernelPtr((PVOID)StartLink,
                              &CurrentLink, sizeof(UINT64));

            Req->Eprocess = 0;
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;

            for (Iterations = 0;
                 CurrentLink && CurrentLink != StartLink && Iterations < 10000;
                 Iterations++)
            {
                UINT64 Eprocess = CurrentLink - OffsetLinks;
                UINT64 Pid = 0;

                SvmiReadKernelPtr((PVOID)(Eprocess + OffsetPid),
                                  &Pid, sizeof(UINT64));

                if ((UINT32)Pid == Req->ProcessId)
                {
                    UINT64 Dtb = 0;

                    Req->Eprocess = Eprocess;
                    Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;

                    SvmiReadKernelPtr(
                        (PVOID)(Eprocess + g_DynOffsets.EprocessDirectoryTableBase),
                        &Dtb, sizeof(UINT64));
                    ProcessCacheUpdate(Eprocess, Dtb, (UINT32)Pid);
                    break;
                }

                SvmiReadKernelPtr((PVOID)CurrentLink,
                                  &CurrentLink, sizeof(UINT64));
            }
        }

        break;
    }

    case HvCallGetCr3:
    {
        PHV_GET_CR3_REQUEST Req;
        UINT64 Cr3Value;

        Req = (PHV_GET_CR3_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->Eprocess == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        /*
         * Pure cache lookup. The cache is populated on every VMMCALL by
         * SvmiUpdateProcessCache above, and pre-seeded with all processes
         * on the first call. If not found, fall back to reading
         * EPROCESS.DirectoryTableBase.
         */
        Cr3Value = ProcessCacheGetCr3(Req->Eprocess);

        if (Cr3Value == 0)
        {
            SvmiReadKernelPtr(
                (PVOID)(Req->Eprocess + g_DynOffsets.EprocessDirectoryTableBase),
                &Cr3Value, sizeof(UINT64));
        }

        if (Cr3Value == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        Req->Cr3 = Cr3Value;
        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallInstallNptHook:
    {
        PHV_NPT_HOOK_REQUEST Req;
        PNPT_CONTEXT Npt;
        PVOID PatchHva;

        Req = (PHV_NPT_HOOK_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->TargetAddress == 0 || Req->TargetCr3 == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        if (Req->PatchLength > PAGE_SIZE)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        Npt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

        /* Map the caller's patch buffer directly (avoids 4KB stack alloc) */
        PatchHva = NULL;
        if (Req->PatchBuffer != 0 && Req->PatchLength > 0)
        {
            PatchHva = HostPtGva2Hva(GuestCr3, (PVOID)Req->PatchBuffer);
        }

        if (NptHookInstall(Req->TargetCr3, Req->TargetAddress,
                           PatchHva, Req->PatchLength,
                           Req->PatchOffset, Npt))
        {
            AsmSvmInvlpga(Req->TargetAddress & ~0xFFFULL,
                          Vcore->GuestVmcb.Control.GuestAsid);
            Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
            Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
            NptBroadcastTlbFlush(
                KeGetCurrentProcessorNumberEx(NULL));
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        }
        else
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
        }
        break;
    }

    case HvCallRemoveNptHook:
    {
        PHV_NPT_UNHOOK_REQUEST Req;
        PNPT_CONTEXT Npt;
        UINT64 TargetPa;

        Req = (PHV_NPT_UNHOOK_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->TargetAddress == 0 || Req->TargetCr3 == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        Npt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

        TargetPa = HostPtGva2Gpa(Req->TargetCr3, (PVOID)Req->TargetAddress);
        if (TargetPa == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        if (NptHookRemove(TargetPa, Npt))
        {
            AsmSvmInvlpga(Req->TargetAddress & ~0xFFFULL,
                          Vcore->GuestVmcb.Control.GuestAsid);
            Vcore->GuestVmcb.Control.NCr3 = g_HvContext.NptMainNcr3;
            Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
            Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
            NptBroadcastTlbFlush(
                KeGetCurrentProcessorNumberEx(NULL));
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        }
        else
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
        }
        break;
    }

    case HvCallHideMemory:
    {
        PHV_HIDE_MEMORY_REQUEST Req;
        PNPT_CONTEXT Npt;

        Req = (PHV_HIDE_MEMORY_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->BaseAddress == 0 || Req->Size == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        Npt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

        Req->PagesHidden = (UINT32)NptHideMemory(
            Npt, (PVOID)Req->BaseAddress, (SIZE_T)Req->Size);

        {
            UINT64 Addr;
            UINT32 Asid = Vcore->GuestVmcb.Control.GuestAsid;
            for (Addr = Req->BaseAddress & ~0xFFFULL;
                 Addr < Req->BaseAddress + Req->Size;
                 Addr += PAGE_SIZE)
            {
                AsmSvmInvlpga(Addr, Asid);
            }
        }

        Vcore->GuestVmcb.Control.NCr3 = g_HvContext.NptMainNcr3;
        Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
        Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
        NptBroadcastTlbFlush(KeGetCurrentProcessorNumberEx(NULL));
        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallHideProcessMemory:
    {
        PHV_HIDE_PROCESS_MEMORY_REQUEST Req;
        PNPT_CONTEXT Npt;

        Req = (PHV_HIDE_PROCESS_MEMORY_REQUEST)HostPtGva2Hva(
                    GuestCr3, (PVOID)Vcore->GuestContext.Rdx);

        if (Req == NULL || Req->TargetCr3 == 0 ||
            Req->VirtualBase == 0 || Req->VirtualSize == 0)
        {
            Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_INVALID_PARAMETER;
            break;
        }

        Npt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

        Req->PagesHidden = (UINT32)NptHideGuestMemory(
            Npt, Req->TargetCr3, Req->VirtualBase, (SIZE_T)Req->VirtualSize);

        {
            UINT64 Addr;
            UINT32 Asid = Vcore->GuestVmcb.Control.GuestAsid;
            for (Addr = Req->VirtualBase & ~0xFFFULL;
                 Addr < Req->VirtualBase + Req->VirtualSize;
                 Addr += PAGE_SIZE)
            {
                AsmSvmInvlpga(Addr, Asid);
            }
        }

        Vcore->GuestVmcb.Control.NCr3 = g_HvContext.NptMainNcr3;
        Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
        Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
        NptBroadcastTlbFlush(KeGetCurrentProcessorNumberEx(NULL));
        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        break;
    }

    case HvCallHideHypervisor:
    {
        PNPT_CONTEXT Npt;
        INT32 PagesHidden;

        Npt = (PNPT_CONTEXT)g_HvContext.SharedNptContext;

        PagesHidden = NptHideHypervisorPages(Npt);

        Vcore->GuestVmcb.Control.NCr3 = g_HvContext.NptMainNcr3;
        Vcore->GuestVmcb.Control.VmcbCleanBits = 0;
        Vcore->GuestVmcb.Control.TlbControl = SVM_TLB_CONTROL_FLUSH_GUEST;
        NptBroadcastTlbFlush(KeGetCurrentProcessorNumberEx(NULL));

        Vcore->GuestVmcb.StateSave.Rax = HV_STATUS_SUCCESS;
        Vcore->GuestContext.Rdx = (UINT64)PagesHidden;
        break;
    }

    default:
        SvmiInjectException(Vcore, EXCEPTION_VECTOR_UD, FALSE, TRUE);
        break;
    }
}

/*
 *  Stop hypervisor - clean devirtualization via machine frame + iretq.
 *
 *  Per Vol 2 §15.4 p.449: leaving SVM requires clearing EFER.SVME
 *  before any non-SVM work. STGI re-enables GIF so NMIs and SMIs
 *  can be delivered normally.
 */
static
BOOLEAN
SvmiHandleStopHv(
    _Inout_ PSVM_VCORE Vcore
    )
{
    PVMCB_CONTROL_AREA Control;
    PVMCB_STATE_SAVE_AREA StateSave;
    PSVM_MACHINE_FRAME Frame;
    IA32_EFER_MSR Efer;
    DESCRIPTOR_TABLE_REG Idtr;

    Control   = &Vcore->GuestVmcb.Control;
    StateSave = &Vcore->GuestVmcb.StateSave;

    /* Set return value for the caller */
    Vcore->GuestContext.Rax = HV_STATUS_SUCCESS;

    /* Fill machine frame for iretq */
    Frame = &Vcore->MachineFrame;
    Frame->Rip     = Control->NRip;
    Frame->Cs      = Vcore->GuestVmcb.StateSave.Cs.Selector;
    RtlZeroMemory(Frame->Fill1, sizeof(Frame->Fill1));
    Frame->Eflags  = (UINT32)StateSave->Rflags;
    Frame->Fill2   = 0;
    Frame->Rsp     = StateSave->Rsp;
    Frame->Ss      = Vcore->GuestVmcb.StateSave.Ss.Selector;
    RtlZeroMemory(Frame->Fill3, sizeof(Frame->Fill3));

    /* Restore guest segments (FS/GS/TR/LDTR/KernelGsBase/STAR/LSTAR/etc.) */
    __svm_vmload(Vcore->GuestVmcbPa);

    /* Restore guest CR3 */
    __writecr3(StateSave->Cr3);

    /* Restore guest IDT (saved during SvmiSetupGuest) */
    Idtr.Limit = (UINT16)StateSave->Idtr.Limit;
    Idtr.Base  = StateSave->Idtr.Base;
    __lidt(&Idtr);

    /* Disable interrupts and enable GIF (allow NMIs again) */
    _disable();
    __svm_stgi();

    /* Disable SVM */
    Efer.Value = StateSave->Efer;
    Efer.SvmEnable = 0;
    __writemsr(MSR_IA32_EFER, Efer.Value);

    /* Clear VM_HSAVE_PA */
    __writemsr(MSR_VM_HSAVE_PA, 0);

    /* Return FALSE to exit the VMRUN loop. The asm code will execute iretq
     * using the machine frame, cleanly returning to guest code. */
    return FALSE;
}

/*
 * Queue an exception injection on the next VMRUN via EVENTINJ.
 * Vol 2 §15.20 p.478; field layout in VMCB_EVENT_INJECTION.
 */
static
VOID
SvmiInjectException(
    _Inout_ PSVM_VCORE Vcore,
    _In_    UINT8 Vector,
    _In_    BOOLEAN PushError,
    _In_    BOOLEAN StopNrip
    )
{
    VMCB_EVENT_INJECTION *Evt = &Vcore->GuestVmcb.Control.EventInjection;

    if (StopNrip)
    {
        Vcore->Storage.StopNrip = 1;
    }

    Evt->Value = 0;
    Evt->Vector = Vector;
    Evt->Type = SVM_EVENT_TYPE_EXCEPTION;
    Evt->Valid = 1;
    Evt->ErrorCode = 0;

    if (PushError)
    {
        Evt->ErrorCodeValid = 1;
    }
}
