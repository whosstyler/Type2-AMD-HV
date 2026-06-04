/**
 * @file cpuid.h
 * @brief CPUID leaf constants, feature bit definitions, and result types.
 */
#pragma once

#include <ntddk.h>

#pragma warning(push)
#pragma warning(disable : 4201)

#define CPUID_BASIC_INFORMATION                     0x00000000
#define CPUID_VERSION_INFORMATION                   0x00000001
#define CPUID_CACHE_TLB_INFO                        0x00000002
#define CPUID_SERIAL_NUMBER                         0x00000003
#define CPUID_CACHE_TOPOLOGY                        0x00000004
#define CPUID_MONITOR_MWAIT                         0x00000005
#define CPUID_THERMAL_POWER                         0x00000006
#define CPUID_EXTENDED_FEATURES                     0x00000007
#define CPUID_PERF_MONITORING                       0x0000000A
#define CPUID_EXTENDED_STATE                        0x0000000D

/* Hypervisor range */
#define CPUID_HV_VENDOR_ID                          0x40000000
#define CPUID_HV_INTERFACE                          0x40000001
#define CPUID_HV_MAX_LEAF                           0x400000FF

/* Extended */
#define CPUID_EXTENDED_MAX_FUNCTION                 0x80000000
#define CPUID_EXTENDED_FEATURE_BITS                 0x80000001
#define CPUID_BRAND_STRING_1                        0x80000002
#define CPUID_BRAND_STRING_2                        0x80000003
#define CPUID_BRAND_STRING_3                        0x80000004
#define CPUID_L1_CACHE_TLB                          0x80000005
#define CPUID_L2_CACHE                              0x80000006
#define CPUID_ADVANCED_POWER_MGMT                   0x80000007
#define CPUID_ADDRESS_SIZES                          0x80000008
#define CPUID_SVM_FEATURES                          0x8000000A

/* ECX bits */
#define CPUID_EXT_FEAT_ECX_SVM                      (1U << 2)

/* EDX bits */
#define CPUID_SVM_FEAT_NP                           (1U << 0)    /* nested paging */
#define CPUID_SVM_FEAT_LBRVIRT                      (1U << 1)
#define CPUID_SVM_FEAT_SVML                         (1U << 2)    /* SVM lock */
#define CPUID_SVM_FEAT_NRIP_SAVE                    (1U << 3)    /* NRIP save */
#define CPUID_SVM_FEAT_TSC_RATE                     (1U << 4)
#define CPUID_SVM_FEAT_VMCB_CLEAN                   (1U << 5)
#define CPUID_SVM_FEAT_FLUSH_BY_ASID                (1U << 6)
#define CPUID_SVM_FEAT_DECODE_ASSISTS               (1U << 7)
#define CPUID_SVM_FEAT_PAUSE_FILTER                 (1U << 10)
#define CPUID_SVM_FEAT_PAUSE_THRESHOLD              (1U << 12)
#define CPUID_SVM_FEAT_AVIC                         (1U << 13)
#define CPUID_SVM_FEAT_VMSAVE_VMLOAD_VIRT           (1U << 15)
#define CPUID_SVM_FEAT_GIF_VIRT                     (1U << 16)
#define CPUID_SVM_FEAT_VNMI                         (1U << 25)

typedef struct _CPUID_RESULT {
    INT32 Eax;
    INT32 Ebx;
    INT32 Ecx;
    INT32 Edx;
} CPUID_RESULT, *PCPUID_RESULT;

#define CPUID_VENDOR_AMD_EBX        0x68747541  /* "Auth" */
#define CPUID_VENDOR_AMD_ECX        0x444D4163  /* "cAMD" */
#define CPUID_VENDOR_AMD_EDX        0x69746E65  /* "enti" */

#pragma warning(pop)
