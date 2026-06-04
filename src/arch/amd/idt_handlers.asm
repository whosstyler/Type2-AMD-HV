;
; idt.asm - Host IDT exception handler stubs for AMD SVM.
;
; Two handlers:
;   AsmIdtGenericHandler:      exceptions WITHOUT error code
;   AsmIdtGenericErrorHandler: exceptions WITH error code (GP, PF, DF, etc.)
;
; Vector 2 (NMI) is intentionally not handled here. We leave the
; original Windows IDT entry intact so KiNmiInterrupt + its IST stack
; take over. Physical NMIs are normally latched while GIF=0 during
; VMEXIT and delivered to the guest on the next VMRUN.
;
; References (AMD APM = AMD64 Architecture Programmer's Manual):
;   - 64-bit IDT interrupt-gate frame:
;     Vol 2 §3.7.4 p.79 + §9.11.1 p.265 (push order: SS, RSP, RFLAGS, CS,
;     RIP; for #-code vectors a synthetic error code is pushed last).
;   - iretq: pops the same frame and resumes. Vol 2 §9.11.1 p.265.
;   - Vectors that push an error code on entry: Vol 2 §9.3 p.256
;     (#DF 8, #TS 10, #NP 11, #SS 12, #GP 13, #PF 14, #AC 17).
;


EXTERN SvmIdtHandleFault : PROC
EXTERN SvmIdtHandleFaultError : PROC

.CODE

; AsmIdtGenericHandler: exceptions WITHOUT error code.
; Calls SvmIdtHandleFault with RCX = pointer to IDT_REGS on stack.
; SvmIdtHandleFault does not return (calls KeBugCheckEx).
AsmIdtGenericHandler PROC

    push    rax
    push    rbx
    push    rcx
    push    rdx
    push    rsi
    push    rdi
    push    rbp
    push    r8
    push    r9
    push    r10
    push    r11
    push    r12
    push    r13
    push    r14
    push    r15

    mov     rcx, rsp
    sub     rsp, 20h
    call    SvmIdtHandleFault
    add     rsp, 20h

    ; Unreachable: SvmIdtHandleFault bugchecks.
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     r11
    pop     r10
    pop     r9
    pop     r8
    pop     rbp
    pop     rdi
    pop     rsi
    pop     rdx
    pop     rcx
    pop     rbx
    pop     rax

    iretq

AsmIdtGenericHandler ENDP

; AsmIdtGenericErrorHandler: exceptions WITH error code (DF, TS, NP,
; SS, GP, PF, AC). CPU pushes error code before the interrupt frame.
; Calls SvmIdtHandleFaultError with RCX = pointer to IDT_REGS_ECODE.
AsmIdtGenericErrorHandler PROC

    push    rax
    push    rbx
    push    rcx
    push    rdx
    push    rsi
    push    rdi
    push    rbp
    push    r8
    push    r9
    push    r10
    push    r11
    push    r12
    push    r13
    push    r14
    push    r15

    mov     rcx, rsp
    sub     rsp, 20h
    call    SvmIdtHandleFaultError
    add     rsp, 20h

    ; Unreachable: SvmIdtHandleFaultError bugchecks.
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     r11
    pop     r10
    pop     r9
    pop     r8
    pop     rbp
    pop     rdi
    pop     rsi
    pop     rdx
    pop     rcx
    pop     rbx
    pop     rax

    add     rsp, 8      ; remove error code
    iretq

AsmIdtGenericErrorHandler ENDP

END
