/**
 * @file msr.c (AMD)
 * @brief SVM MSR permission map configuration.
 *
 * The MSRPM is 8 KB (two pages). Each MSR has 2 bits (read/write intercept).
 * By default, all zeros (allow all). We set bits for EFER and VM_HSAVE_PA.
 * The buffer is embedded in the SVM_VCORE (already zeroed on allocation).
 *
 * References (AMD APM = AMD64 Architecture Programmer's Manual):
 *   - MSRPM layout:           Vol 2 Table 15-8 p.467 - three 2K ranges plus
 *                             2K reserved:
 *                               0000-07FFh : MSR 0000_0000h-0000_1FFFh
 *                               0800-0FFFh : MSR C000_0000h-C000_1FFFh
 *                               1000-17FFh : MSR C001_0000h-C001_1FFFh
 *                               1800-1FFFh : reserved
 *                             Each MSR has 2 bits: read-intercept (low) and
 *                             write-intercept (high). 8K MSRs * 2 bits = 16K
 *                             bits = 2K bytes per range.
 *   - MSR intercept flow:     Vol 2 §15.11 p.465 - bit set causes
 *                             #VMEXIT(MSR); bit clear lets guest RDMSR/WRMSR
 *                             pass through.
 *   - EFER / VM_HSAVE_PA:     Vol 2 §3.2.7 (EFER) and §15.30.2 (VM_HSAVE_PA).
 *                             Must be intercepted or the guest can read
 *                             SVME=1 (detects hypervisor) or read/modify
 *                             the host save area.
 */
#include "msr.h"
#include "../../util/log.h"

/*
 * Set the read/write intercept bits for one MSR in the MSRPM.
 *
 * Per Vol 2 Table 15-8 p.467: the MSRPM is four 2K-byte regions.
 * Within each region, MSR N is at bit offset 2N (low bit = read
 * intercept, next bit = write intercept). The regions are at
 * byte offsets 0, 0x800, 0x1000, 0x1800.
 */
static
VOID
SvmiSetMsrpmInterceptBit(
    _Inout_updates_bytes_(SVM_MSR_PERMISSION_MAP_SIZE) PUINT8 Msrpm,
    _In_ UINT32 MsrIndex,
    _In_ BOOLEAN InterceptRead,
    _In_ BOOLEAN InterceptWrite
    )
{
    UINT32 BitOffset;
    UINT32 ByteOffset;
    UINT8 BitShift;

    if (MsrIndex <= 0x1FFF)
    {
        BitOffset = MsrIndex * 2;                              /* region 0, byte 0 */
    }
    else if (MsrIndex >= 0xC0000000 && MsrIndex <= 0xC0001FFF)
    {
        BitOffset = (UINT32)(0x4000 + ((MsrIndex - 0xC0000000) * 2));  /* region 1, byte 0x800 = bit 0x4000 */
    }
    else if (MsrIndex >= 0xC0010000 && MsrIndex <= 0xC0011FFF)
    {
        BitOffset = (UINT32)(0x8000 + ((MsrIndex - 0xC0010000) * 2));  /* region 2, byte 0x1000 = bit 0x8000 */
    }
    else
    {
        return;
    }

    ByteOffset = BitOffset >> 3;
    BitShift   = (UINT8)(BitOffset & 7);

    if (InterceptRead)
    {
        Msrpm[ByteOffset] |= (UINT8)(1U << BitShift);
    }
    if (InterceptWrite)
    {
        Msrpm[ByteOffset] |= (UINT8)(1U << (BitShift + 1));
    }
}

VOID
SvmSetupMsrPm(
    _Out_writes_bytes_(SVM_MSR_PERMISSION_MAP_SIZE) PUINT8 MsrPm
    )
{
    /* Buffer is already zeroed (vcore was zeroed on allocation).
     * Set intercept bits for the virtualization-sensitive MSRs. */
    SvmiSetMsrpmInterceptBit(MsrPm, MSR_IA32_EFER, TRUE, TRUE);
    SvmiSetMsrpmInterceptBit(MsrPm, MSR_VM_HSAVE_PA, TRUE, TRUE);
}
