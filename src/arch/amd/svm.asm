;
; svm.asm - AMD SVM VMRUN loop, VMMCALL stub, INVLPGA stub, segment shims.
;
; References (AMD APM = AMD64 Architecture Programmer's Manual):
;   VMRUN:   Vol 3 VMRUN (p.437); Vol 2 §15.5 (p.449).
;            RAX = physical address of VMCB (4KB aligned). Saves host
;            state to page at VM_HSAVE_PA. On #VMEXIT, host state is
;            restored and EXITCODE/EXITINFO1/2/nRIP are written to VMCB.
;   VMLOAD:  Vol 3 VMLOAD (p.434). Loads FS, GS, TR, LDTR (with hidden
;            state), KernelGsBase, STAR, LSTAR, CSTAR, SFMASK,
;            SYSENTER_CS/ESP/EIP from VMCB at RAX.
;   VMSAVE:  Vol 3 VMSAVE (p.442). Stores the same state to VMCB.
;   VMMCALL: Vol 3 VMMCALL (p.436), opcode 0F 01 D9.
;   INVLPGA: Vol 3 INVLPGA (p.404), opcode 0F 01 DF.
;            Operand 1 (implicit): rAX = virtual address to invalidate.
;            Operand 2 (implicit): ECX = ASID.
;
; State that VMRUN does NOT save/restore:
;   - The 14 GPRs other than RAX/RSP (RBX, RCX, RDX, RDI, RSI, RBP, R8-R15).
;     We push/pop these manually around vmrun (Vol 2, p.450).
;   - The hidden segment state (FS/GS/TR/LDTR attributes and bases).
;     Handled by VMLOAD/VMSAVE (Vol 3, VMLOAD p.434).
;
; Stack layout (low to high) relative to &GuestContext.Rax:
;     +0x000  GPRs (16 * 8 = 0x80)
;     +0x080  XMMs (16 * 16 = 0x100)
;     +0x180  GuestVmcbPa  (8)
;     +0x188  HostVmcbPa   (8)
;     +0x190  Self (vcore*) (8)
;     +0x198  MachineFrame  (0x28)
;     +0x1C0  Storage       (0x20)
;


EXTERN SvmHandleVmexit : PROC

.CODE

AsmSvmLaunchVm PROC

    ; Set RSP into the vcore host stack, pointing below the XMM save area.
    ; This lets the vmrun_loop's "add rsp, 100h" reach &GuestVmcbPa uniformly
    ; on every iteration (including the first).
    mov     rsp, rcx
    sub     rsp, 100h

VmRunLoop:

    ; RSP = &GuestContext.Xmm0 (below GuestVmcbPa by 0x100)
    ; Advance past XMM area to reach the VMCB PA fields.
    add     rsp, 100h

    ; RAX = GuestVmcbPa
    mov     rax, [rsp]

    ; VMLOAD: load guest hidden segment state (FS/GS/TR/LDTR/etc.)
    ; from the VMCB. Vol 3 VMLOAD p.434.
    vmload  rax

    ; VMRUN: load guest state from VMCB and execute until #VMEXIT.
    ; Vol 2 §15.5 p.449; Vol 3 VMRUN p.437.
    vmrun   rax

    ; VMSAVE: store guest hidden segment state back to VMCB.
    ; Vol 3 VMSAVE p.442.
    vmsave  rax

    ; Restore host segments from host VMCB.
    ; HostVmcbPa is at [RSP + 8] (next field after GuestVmcbPa).
    mov     rax, [rsp + 8]
    vmload  rax

    ; Back off RSP by 0x100 to point at the XMM save area.
    sub     rsp, 100h

    ; Save all 16 XMM registers (using unaligned stores for safety).
    movups  xmmword ptr [rsp],       xmm0
    movups  xmmword ptr [rsp+10h],   xmm1
    movups  xmmword ptr [rsp+20h],   xmm2
    movups  xmmword ptr [rsp+30h],   xmm3
    movups  xmmword ptr [rsp+40h],   xmm4
    movups  xmmword ptr [rsp+50h],   xmm5
    movups  xmmword ptr [rsp+60h],   xmm6
    movups  xmmword ptr [rsp+70h],   xmm7
    movups  xmmword ptr [rsp+80h],   xmm8
    movups  xmmword ptr [rsp+90h],   xmm9
    movups  xmmword ptr [rsp+0A0h],  xmm10
    movups  xmmword ptr [rsp+0B0h],  xmm11
    movups  xmmword ptr [rsp+0C0h],  xmm12
    movups  xmmword ptr [rsp+0D0h],  xmm13
    movups  xmmword ptr [rsp+0E0h],  xmm14
    movups  xmmword ptr [rsp+0F0h],  xmm15

    ; Save all 16 GPRs. After these pushes, RSP = &GuestContext.Rax.
    ; Note: RAX here is the GuestVmcbPa / HostVmcbPa (not real guest RAX).
    ; Real guest RAX is in the VMCB state save area (synced by C handler).
    push    r15
    push    r14
    push    r13
    push    r12
    push    r11
    push    r10
    push    r9
    push    r8
    push    rdi
    push    rsi
    push    rbp
    push    rsp             ; Saved for pop rsp trick (host stack alignment)
    push    rbx
    push    rdx
    push    rcx
    push    rax

    ; RCX = vcore->Self (for C handler parameter)
    ; Offset: sizeof(GPRs)=0x80, sizeof(XMMs)=0x100, GuestVmcbPa=8, HostVmcbPa=8 = 0x190
    mov     rcx, [rsp + 190h]

    ; Call C exit handler (x64 shadow space)
    sub     rsp, 20h
    call    SvmHandleVmexit
    add     rsp, 20h

    ; AL = return value: 1 = continue guest, 0 = stop hypervisor
    test    al, al

    ; Restore guest GPRs. pop rsp restores host stack pointer for correct
    ; stack traversal. Guest RSP is managed via the VMCB, not via this
    ; register.
    pop     rax
    pop     rcx
    pop     rdx
    pop     rbx
    pop     rsp             ; Restores RSP to point at &GuestContext.Rbp
    pop     rbp
    pop     rsi
    pop     rdi
    pop     r8
    pop     r9
    pop     r10
    pop     r11
    pop     r12
    pop     r13
    pop     r14
    pop     r15

    ; RSP = &GuestContext.Xmm0 (after all GPR pops)
    ; Restore all 16 XMM registers.
    movups  xmm0,  xmmword ptr [rsp]
    movups  xmm1,  xmmword ptr [rsp+10h]
    movups  xmm2,  xmmword ptr [rsp+20h]
    movups  xmm3,  xmmword ptr [rsp+30h]
    movups  xmm4,  xmmword ptr [rsp+40h]
    movups  xmm5,  xmmword ptr [rsp+50h]
    movups  xmm6,  xmmword ptr [rsp+60h]
    movups  xmm7,  xmmword ptr [rsp+70h]
    movups  xmm8,  xmmword ptr [rsp+80h]
    movups  xmm9,  xmmword ptr [rsp+90h]
    movups  xmm10, xmmword ptr [rsp+0A0h]
    movups  xmm11, xmmword ptr [rsp+0B0h]
    movups  xmm12, xmmword ptr [rsp+0C0h]
    movups  xmm13, xmmword ptr [rsp+0D0h]
    movups  xmm14, xmmword ptr [rsp+0E0h]
    movups  xmm15, xmmword ptr [rsp+0F0h]

    ; If handler returned non-zero, loop back to VMRUN.
    jnz     VmRunLoop

    ; Stop hypervisor: exit via IRETQ. Advance RSP past XMMs(0x100) +
    ; GuestVmcbPa(8) + HostVmcbPa(8) + Self(8) to reach the MachineFrame.
    add     rsp, 118h
    iretq

AsmSvmLaunchVm ENDP

AsmSvmVmmcall PROC

    ; RCX = hypercall code, RDX = argument (x64 calling convention).
    ; VMMCALL: Vol 3 p.436, opcode 0F 01 D9.
    vmmcall
    ret

AsmSvmVmmcall ENDP

; void AsmSvmInvlpga(UINT64 VirtualAddress, UINT32 Asid)
;   RCX = virtual address, EDX = ASID
; INVLPGA: Vol 3 p.404, opcode 0F 01 DF. rAX=VA, ECX=ASID.
AsmSvmInvlpga PROC

    mov     rax, rcx
    mov     ecx, edx
    db      0Fh, 01h, 0DFh     ; invlpga rax, ecx
    ret

AsmSvmInvlpga ENDP

; Segment register shims used by host IDT setup.
; MSVC does not expose __readcs / __readds / etc. as intrinsics in
; kernel mode, so we provide them here. The original implementations
; lived in arch/intel/vmx.asm; with the Intel backend removed, the
; AMD build owns these.
__readcs PROC
    mov     ax, cs
    ret
__readcs ENDP

__readds PROC
    mov     ax, ds
    ret
__readds ENDP

__reades PROC
    mov     ax, es
    ret
__reades ENDP

__readfs PROC
    mov     ax, fs
    ret
__readfs ENDP

__readgs PROC
    mov     ax, gs
    ret
__readgs ENDP

__readss PROC
    mov     ax, ss
    ret
__readss ENDP

__readtr PROC
    sub     rsp, 8
    str     word ptr [rsp]
    movzx   eax, word ptr [rsp]
    add     rsp, 8
    ret
__readtr ENDP

__readldtr PROC
    sub     rsp, 8
    sldt    word ptr [rsp]
    movzx   eax, word ptr [rsp]
    add     rsp, 8
    ret
__readldtr ENDP

END
