/**
 * @file svm.c
 * @brief AMD SVM lifecycle - support check, vcore setup, virtualize, terminate.
 *
 * Ported 1:1 from svm_hv_2 reference. The per-CPU SVM_VCORE struct IS the
 * VMM stack and contains everything: guest/host VMCBs, MSR permission map,
 * guest context, machine frame, and shadow MSR storage.
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - SVM feature detect:          CPUID Fn8000_0001_ECX[SVM]=2,
 *                                  Fn8000_000A (SVM features, EDX: NPT=0, NRIPS=3, SVML=2).
 *                                  See AMD APM Vol 2, §15.4 (p.449) and §3.3 (p.63).
 *   - VM_CR MSR (SVM lock check):  AMD APM Vol 2, §15.30.1 (p.526).
 *                                  Algorithm: Vol 2, §15.4 (p.449) - refuse if SVMDIS=1.
 *   - EFER.SVME:                   AMD APM Vol 2, §3.2.7 (p.64); enabling requires
 *                                  SVMDIS=0 in VM_CR (Vol 2, §15.4, p.449).
 *   - VMCB fields:                 AMD APM Vol 2, Appendix B (Table B-1, Table B-2).
 *   - VMRUN enable with NPT:       AMD APM Vol 2, §15.25.3 (p.495) - NP_ENABLE in
 *                                  NpControl field of VMCB.
 *   - VM_HSAVE_PA:                 AMD APM Vol 2, §15.5 (p.449) - must be set
 *                                  before VMRUN.
 *   - VMSAVE / VMLOAD:             AMD APM Vol 3, VMSAVE (p.442), VMLOAD (p.434).
 */
#include "svm.h"
#include "npt.h"
#include "msr.h"
#include "idt.h"
#include "../../core/vcpu.h"
#include "../../core/hv.h"
#include "../../cpu/cpuid.h"
#include "../../shared/shared.h"
#include "../../util/util.h"
#include "../../util/log.h"
#include "../../memory/mtrr.h"
#include "../../memory/host_pt.h"
#include "../../memory/fwa.h"

#include <intrin.h>

VOID
NTAPI
RtlCaptureContext(
    _Out_ PCONTEXT ContextRecord
    );

NTSTATUS
SvmCheckSupport(
    VOID
    )
{
    INT32 CpuInfo[4];
    VM_CR_MSR VmCr;

    /*
     * SVM support algorithm (Vol 2 §15.4 p.449):
     *   1. CPUID Fn8000_0001_ECX[SVM] must be 1.
     *   2. VM_CR.SVMDIS must be 0 (or unlockable via SVM_KEY).
     * We also require NPT and NRIP_SAVE from Fn8000_000A.
     */
    __cpuid(CpuInfo, (INT32)CPUID_EXTENDED_FEATURE_BITS);

    if (!(CpuInfo[2] & CPUID_EXT_FEAT_ECX_SVM))
    {
        HvLog("SvmCheckSupport: SVM not supported by CPU\n");
        return STATUS_NOT_SUPPORTED;
    }

    __cpuid(CpuInfo, (INT32)CPUID_SVM_FEATURES);

    if (!(CpuInfo[3] & CPUID_SVM_FEAT_NP))
    {
        HvLog("SvmCheckSupport: nested paging not supported\n");
        return STATUS_NOT_SUPPORTED;
    }

    if (!(CpuInfo[3] & CPUID_SVM_FEAT_NRIP_SAVE))
    {
        HvLog("SvmCheckSupport: NRIP save not supported\n");
        return STATUS_NOT_SUPPORTED;
    }

    VmCr.Value = __readmsr(MSR_VM_CR);

    if (VmCr.SvmDisable)
    {
        /* VM_CR.SVMDIS=1: CPU refused SVME=1. VM_CR.LOCK prevents
         * clearing it (Vol 2 §15.30.1 p.526; SVM-Lock §15.31 p.529). */
        HvLog("SvmCheckSupport: VM_CR.SVMDIS=1 - SVM disabled%s\n",
              VmCr.Lock ? " and LOCKED (no recovery)" : "");
        return STATUS_NOT_SUPPORTED;
    }

    HvLog("SvmCheckSupport: SVM support verified\n");
    return STATUS_SUCCESS;
}

static
UINT16
SvmiGetSegmentAttributes(
    _In_ UINT64 GdtBase,
    _In_ UINT16 Selector
    )
{
    PSEGMENT_DESCRIPTOR_32 Desc;
    UINT16 Attr;

    if (Selector == 0)
        return 0;

    Desc = (PSEGMENT_DESCRIPTOR_32)(GdtBase + (Selector & SEGMENT_SELECTOR_INDEX_MASK));

    /*
     * VMCB segment attributes layout - AMD APM Vol 2, Table B-2 (p.598).
     *   Bits  3:0  = Type
     *   Bit   4    = S (system bit)
     *   Bits  6:5  = DPL
     *   Bit   7    = Present
     *   Bit   8    = AVL
     *   Bit   9    = L (long mode)
     *   Bit  10    = D/B (default size)
     *   Bit  11    = G (granularity)
     *
     * Desc->Flags has bits [15:0] = BaseMid[7:0], Type[3:0], S, DPL[1:0], P,
     *                                LimitHigh[3:0], AVL, L, D/B, G, BaseHigh[7:0]
     * We need: Type(4) | S(1) | DPL(2) | P(1) from bits 8..15 of Flags,
     *          AVL(1) | L(1) | D/B(1) | G(1) from bits 20..23 of Flags.
     */
    Attr = (UINT16)(
        ((Desc->Flags >> 8) & 0xFF) |           /* Type, S, DPL, P  (low byte) */
        (((Desc->Flags >> 20) & 0x0F) << 8)     /* AVL, L, D/B, G   (high nibble) */
    );

    return Attr;
}

/*
 *  Internal: set up the guest VMCB - matches svm_hv_2 setup_guest()
 */
static
VOID
SvmiSetupGuest(
    _Inout_ PSVM_VCORE Vcore,
    _In_    PCONTEXT StartContext,
    _In_    UINT64 NptRoot,
    _In_    UINT64 MsrPmPa
    )
{
    PVMCB Vmcb;
    DESCRIPTOR_TABLE_REG Gdtr, Idtr;

    Vmcb = &Vcore->GuestVmcb;

    RtlZeroMemory(Vmcb, sizeof(VMCB));

    /* Mandatory intercepts. Vol 2 Table B-1 p.597 (InterceptMisc2 bits 0/1). */
    Vmcb->Control.InterceptMisc2 = SVM_INTERCEPT_VMRUN |
                                    SVM_INTERCEPT_VMMCALL;

    /* MSR protection. Vol 2 §15.11 p.465. Per-MSR intercepts are in
     * the MSRPM pointed to by MsrpmBasePa; bits are set in SvmSetupMsrPm. */
    Vmcb->Control.InterceptMisc1 = SVM_INTERCEPT_MSR_PROT;
    Vmcb->Control.MsrpmBasePa = MsrPmPa;

    /* Guest ASID must be non-zero. Vol 2 §15.16 p.475. */
    Vmcb->Control.GuestAsid = 1;

    /* Nested Paging enable. Vol 2 §15.25.3 p.495.
     * NP_ENABLE in NpControl + NCR3 = host nested PML4. With this set,
     * the CPU walks both guest and nested page tables on every access
     * (§15.25.5). #VMEXIT(NPF) is taken on any nested-page-level fault. */
    Vmcb->Control.NpControl = SVM_NP_ENABLE;
    Vmcb->Control.NCr3 = NptRoot;

    /* RIP / RSP / RFLAGS from captured context */
    Vmcb->StateSave.Rip = StartContext->Rip;
    Vmcb->StateSave.Rsp = StartContext->Rsp;
    Vmcb->StateSave.Rflags = StartContext->EFlags;

    /* Control registers */
    Vmcb->StateSave.Cr0 = __readcr0();
    Vmcb->StateSave.Cr2 = __readcr2();
    Vmcb->StateSave.Cr3 = __readcr3();
    Vmcb->StateSave.Cr4 = __readcr4();
    Vmcb->StateSave.Efer = __readmsr(MSR_IA32_EFER);
    Vmcb->StateSave.GPat = __readmsr(MSR_IA32_PAT);

    /* Descriptor tables */
    __sidt(&Idtr);
    _sgdt(&Gdtr);

    Vmcb->StateSave.Idtr.Base  = Idtr.Base;
    Vmcb->StateSave.Idtr.Limit = Idtr.Limit;
    Vmcb->StateSave.Gdtr.Base  = Gdtr.Base;
    Vmcb->StateSave.Gdtr.Limit = Gdtr.Limit;

    /* Segment registers - only CS/ES/DS/SS need manual attribute setup.
     * FS/GS/TR/LDTR are saved by __svm_vmsave below. */
    Vmcb->StateSave.Cs.Selector = (UINT16)StartContext->SegCs;
    Vmcb->StateSave.Es.Selector = (UINT16)StartContext->SegEs;
    Vmcb->StateSave.Ds.Selector = (UINT16)StartContext->SegDs;
    Vmcb->StateSave.Ss.Selector = (UINT16)StartContext->SegSs;

    Vmcb->StateSave.Cs.Attributes = SvmiGetSegmentAttributes(Gdtr.Base, (UINT16)StartContext->SegCs);
    Vmcb->StateSave.Es.Attributes = SvmiGetSegmentAttributes(Gdtr.Base, (UINT16)StartContext->SegEs);
    Vmcb->StateSave.Ds.Attributes = SvmiGetSegmentAttributes(Gdtr.Base, (UINT16)StartContext->SegDs);
    Vmcb->StateSave.Ss.Attributes = SvmiGetSegmentAttributes(Gdtr.Base, (UINT16)StartContext->SegSs);

    Vmcb->StateSave.Cs.Limit = __segmentlimit((UINT32)StartContext->SegCs);
    Vmcb->StateSave.Es.Limit = __segmentlimit((UINT32)StartContext->SegEs);
    Vmcb->StateSave.Ds.Limit = __segmentlimit((UINT32)StartContext->SegDs);
    Vmcb->StateSave.Ss.Limit = __segmentlimit((UINT32)StartContext->SegSs);

    /* GPRs - VMRUN loads RAX from the VMCB; the rest are restored by
     * the asm loop's push/pop from this struct. */
    Vcore->GuestContext.Rax = StartContext->Rax;
    Vcore->GuestContext.Rcx = StartContext->Rcx;
    Vcore->GuestContext.Rdx = StartContext->Rdx;
    Vcore->GuestContext.Rbx = StartContext->Rbx;
    Vcore->GuestContext.Rbp = StartContext->Rbp;
    Vcore->GuestContext.Rsi = StartContext->Rsi;
    Vcore->GuestContext.Rdi = StartContext->Rdi;
    Vcore->GuestContext.R8  = StartContext->R8;
    Vcore->GuestContext.R9  = StartContext->R9;
    Vcore->GuestContext.R10 = StartContext->R10;
    Vcore->GuestContext.R11 = StartContext->R11;
    Vcore->GuestContext.R12 = StartContext->R12;
    Vcore->GuestContext.R13 = StartContext->R13;
    Vcore->GuestContext.R14 = StartContext->R14;
    Vcore->GuestContext.R15 = StartContext->R15;

    /* VMSAVE guest VMCB: captures FS/GS/TR/LDTR/KernelGsBase/STAR/LSTAR/
     * CSTAR/SFMASK/SYSENTER_* so VMRUN can load them. Vol 3 VMSAVE p.442. */
    __svm_vmsave(Vcore->GuestVmcbPa);

    /*
     * Switch to host page tables before VMRUN saves the host CR3.
     * The host PT is a copy of the system PML4 plus a 512 GB identity-
     * mapped physical memory region - the VMM can access any GPA via
     * g_HostPhysicalBase + gpa after VMEXIT.
     */
    __writecr3(g_HostCr3);

    /* Load host IDT - VMRUN saves IDTR, VMEXIT restores it. */
    SvmLoadHostIdt(g_HvContext.HostIdt);

    /* VM_HSAVE_PA must point to a host save page before VMRUN.
     * Vol 2 §15.5 p.449. The save format is opaque to software. */
    __writemsr(MSR_VM_HSAVE_PA, Vcore->HostVmcbPa);

    /* VMSAVE host VMCB: snapshot host hidden state for VMLOAD after #VMEXIT. */
    __svm_vmsave(Vcore->HostVmcbPa);
}

/*
 *  SvmAllocateCpu - allocate the per-CPU vcore at PASSIVE_LEVEL
 */
NTSTATUS
SvmAllocateCpu(
    _Inout_ PVCPU_CONTEXT Vcpu
    )
{
    PSVM_VCORE Vcore;

    /*
     * Allocate the vcore via FWA (falls back to MmAllocateContiguous).
     * No pool tag - invisible to BigPoolInformation scans.
     */
    Vcore = (PSVM_VCORE)FwaAlloc(
                (sizeof(SVM_VCORE) + PAGE_SIZE - 1) / PAGE_SIZE
                );

    if (Vcore == NULL)
    {
        HvLog("SvmAllocateCpu: vcore allocation failed for CPU %u\n",
              Vcpu->CpuIndex);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(Vcore, sizeof(SVM_VCORE));

    /* Compute physical addresses for VMCBs and MSR PM */
    Vcore->GuestVmcbPa = UtilPaFromVa(&Vcore->GuestVmcb);
    Vcore->HostVmcbPa  = UtilPaFromVa(&Vcore->HostVmcb);
    Vcore->Self         = Vcore;

    /* Set up the MSR permission map (intercept EFER + VM_HSAVE_PA) */
    SvmSetupMsrPm(Vcore->MsrPm);

    Vcpu->Vcore = Vcore;

    return STATUS_SUCCESS;
}

/*
 *  SvmFreeCpu - free the per-CPU vcore at PASSIVE_LEVEL
 */
VOID
SvmFreeCpu(
    _Inout_ PVCPU_CONTEXT Vcpu
    )
{
    if (Vcpu->Vcore != NULL)
    {
        if (g_Fwa.Initialized)
            MmUnmapIoSpace(Vcpu->Vcore,
                ((sizeof(SVM_VCORE) + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE);
        else
            UtilFreeContiguousPages(Vcpu->Vcore);
        Vcpu->Vcore = NULL;
    }
}

/*
 *  SvmVirtualizeCpu - DPC-safe: enter the VMRUN loop
 */
NTSTATUS
SvmVirtualizeCpu(
    _Inout_ PVCPU_CONTEXT Vcpu
    )
{
    PSVM_VCORE Vcore;
    CONTEXT StartContext;
    IA32_EFER_MSR Efer;

    Vcore = Vcpu->Vcore;

    /* Enable SVM in EFER.SVME (bit 12). Vol 2 §15.4 p.449.
     * Setting SVME=0 in MSRPM + MSR_PROT intercept hides SVM from
     * the guest via SvmiHandleMsr; the shadow stores the real value. */
    Efer.Value = __readmsr(MSR_IA32_EFER);
    Efer.SvmEnable = 1;
    __writemsr(MSR_IA32_EFER, Efer.Value);

    /* Shadow EFER - what the guest sees on RDMSR. SVME=0 hides virtualization. */
    Efer.SvmEnable = 0;
    Vcore->Storage.ShadowEfer = Efer.Value;

    /*
     * Capture current context. After VMRUN starts the guest, execution
     * resumes at the RIP captured here. The Virtualized flag tells the
     * guest to take the early-return path.
     */
    StartContext.ContextFlags = CONTEXT_ALL;
    RtlCaptureContext(&StartContext);

    if (Vcpu->Virtualized)
    {
        HvLog("SvmVirtualizeCpu: CPU %u now running as guest\n",
              Vcpu->CpuIndex);
        return STATUS_SUCCESS;
    }

    /* Set up the guest VMCB from the captured context */
    SvmiSetupGuest(
        Vcore,
        &StartContext,
        Vcpu->PageTableRoot,
        UtilPaFromVa(Vcore->MsrPm)
    );

    /*
     * Mark as virtualized BEFORE entering VMRUN. The guest will resume
     * at the RtlCaptureContext return point and see Virtualized == TRUE.
     */
    Vcpu->Virtualized = TRUE;

    HvLog("SvmVirtualizeCpu: CPU %u entering VMRUN loop\n", Vcpu->CpuIndex);

    /*
     * Enter the VMRUN loop. RSP is switched to the vcore host stack.
     * The argument is a pointer to the GuestVmcbPa field within the vcore.
     * This function only returns when the hypervisor is stopped (iretq path).
     */
    AsmSvmLaunchVm(&Vcore->GuestVmcbPa);

    /*
     * If we reach here, the VMRUN loop exited via iretq (devirtualize).
     * CPU is back to native mode.
     */
    HvLog("SvmVirtualizeCpu: CPU %u exited VMRUN loop\n", Vcpu->CpuIndex);
    Vcpu->Virtualized = FALSE;

    return STATUS_SUCCESS;
}

VOID
SvmTerminateCpu(
    _Inout_ PVCPU_CONTEXT Vcpu
    )
{
    HV_HYPERCALL_REQUEST Req;

    /*
     * Issue VMMCALL to trigger clean devirtualization. The exit handler
     * (SvmiHandleStopHv) clears EFER.SVME, zeroes VM_HSAVE_PA, restores
     * guest state, and exits the VMRUN loop via iretq back here.
     */
    Req.Magic = HV_HYPERCALL_MAGIC;
    Req.Code  = HvCallDevirtualize;
    AsmSvmVmmcall(Req.Value, 0);

    HvLog("SvmTerminateCpu: CPU %u devirtualized\n", Vcpu->CpuIndex);
}

NTSTATUS
SvmSetupPageTables(
    _In_  struct _MTRR_STATE *MtrrState,
    _Out_ PVOID *PageTableContext,
    _Out_ UINT64 *PageTableRoot
    )
{
    NTSTATUS Status;
    PNPT_CONTEXT Npt = NULL;

    Status = NptAllocateAndBuild(
                (PMTRR_STATE)MtrrState,
                &Npt,
                PageTableRoot
                );

    if (NT_SUCCESS(Status) && Npt != NULL)
    {
        *PageTableContext = Npt;
        g_HvContext.NptHooksNcr3 = Npt->Sets[NPT_TABLE_HOOKS].Ncr3;
    }

    return Status;
}

VOID
SvmFreePageTables(
    _In_ PVOID PageTableContext
    )
{
    NptFree((PNPT_CONTEXT)PageTableContext);
}

VOID
SvmInvalidateTlb(
    _In_ PVOID PageTableContext
    )
{
    UNREFERENCED_PARAMETER(PageTableContext);
}
