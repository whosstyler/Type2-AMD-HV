/**
 * @file vmexit.h (AMD)
 * @brief AMD SVM VM-exit handler prototype.
 */
#pragma once

#include "svm.h"

/**
 * C-level SVM VM-exit dispatcher. Called from svm.asm with the vcore pointer.
 * @param Vcore  Pointer to the per-CPU SVM_VCORE structure.
 * @return TRUE to VMRUN again, FALSE to exit virtualization (iretq path).
 */
BOOLEAN
SvmHandleVmexit(
    _Inout_ PSVM_VCORE Vcore
    );
