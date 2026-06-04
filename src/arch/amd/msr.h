/**
 * @file msr.h (AMD)
 * @brief SVM MSR permission map setup.
 */
#pragma once

#include "../../cpu/ia32.h"

#define SVM_MSR_PERMISSION_MAP_SIZE     (2 * PAGE_SIZE)  /* 8 KB */

/**
 * Set intercept bits for EFER and VM_HSAVE_PA in the given MSR PM buffer.
 * The buffer must be zeroed and at least SVM_MSR_PERMISSION_MAP_SIZE bytes.
 * Called during vcore setup - the buffer is embedded in the SVM_VCORE.
 */
VOID
SvmSetupMsrPm(
    _Out_writes_bytes_(SVM_MSR_PERMISSION_MAP_SIZE) PUINT8 MsrPm
    );
