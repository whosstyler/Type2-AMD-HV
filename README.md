# hypervisor

A type-2 (hosted) [AMD SVM](https://en.wikipedia.org/wiki/X86_virtualization#AMD_virtualization_(AMD-V)) hypervisor for Windows. You bring your own driver loader (manual mapper / BYOVD), it loads the driver, the driver brings up SVM and puts the running OS underneath itself as the guest. Written in C with a small amount of MASM for the VMRUN loop and the IDT entry stubs.

This is a substrate, not a bypass. The primitives an offensive hypervisor would build on top of are here ([NPT](https://en.wikipedia.org/wiki/Second_Level_Address_Translation#Rapid_Virtualization_Indexing) page hooks, cross-process read/write via hypercalls, NPT page hiding, a stealth allocator that lives in physical memory gaps) but none of the anti-cheat specific code is - no mouse hook, no window spoofing, no shellcode injection, no NT API emulation layer. See [what's not here](#whats-not-here).

The code was written against the AMD64 Architecture Programmer's Manual (APM) volumes 2 and 3. I think it's architected correctly based on my reading of the manual. References to the manual are scattered through the source wherever the behavior isn't obvious. If you find a spot where I've misread something, open an issue.

Heads up: comment style is uneven across the tree. Some files have detailed explanation blocks tied back to APM sections, others are sparse one-liners. I didn't go on a normalization pass.

## contents

1. [what it does](#what-it-does)
2. [entry and SVM bringup](#entry-and-svm-bringup)
3. [dual-NCR3 NPT scheme](#dual-ncr3-npt-scheme)
4. [host IDT](#host-idt)
5. [FWA (Firmware Wasted Allocator)](#fwa-firmware-wasted-allocator)
6. [NPT page hooks](#npt-page-hooks)
7. [hiding the hypervisor from the guest](#hiding-the-hypervisor-from-the-guest)
8. [hypercall interface](#hypercall-interface)
9. [what's not here](#whats-not-here)
10. [build / use](#build--use)
11. [references](#references)

## what it does

Once loaded, every logical processor is put under VMRUN. Windows keeps running normally. The hypervisor sits underneath and intercepts a small set of things:

- VMRUN and VMMCALL (mandatory, APM Vol 2 Table B-1 p.597)
- two MSRs: EFER and VM_HSAVE_PA (shadowed - the guest sees fake values, see `arch/amd/msr.c`)
- nested page faults caused by the hypervisor's own hooks

Everything else passes through.

A usermode client talks to the hypervisor through VMMCALL. The client can ask the HV to:

- read/write memory in another process (the HV walks NPT directly, no `MmCopyVirtualMemory`)
- install or remove an NPT page hook
- hide a range of memory from anyone reading it
- look up EPROCESS / CR3 / etc. for a target PID

The hypercall surface is small. See [hypercall interface](#hypercall-interface).

## entry and SVM bringup

The driver entry is 49 lines (`src/driver.c`). It refuses to run unless `DriverObject` has the MZ signature, which is the tell that the "DRIVER_OBJECT" param is actually a driver base address (i.e. it was loaded by a manual mapper, not via the normal IoManager path). If a service control manager tries to start it the regular way, it bails.

![DriverEntry to VMRUN bringup](docs/images/init_flow.png)

`HvInitialize` (`src/core/hv.c`) does the bringup in this order:

- `SvmCheckSupport`: `CPUID.Fn8000_0001:ECX[SVM]=1`, `CPUID.Fn8000_000A:EDX[NP]` and `[NRIP_SAVE]` set, `VM_CR.SVMDIS=0`. (APM Vol 2 §15.4 p.449, §15.30.1 p.526)
- `FwaInitialize`: scan physical memory gaps for stealth allocation pages (see [FWA](#fwa-firmware-wasted-allocator))
- `MtrrBuildRangeMap`: read the MTRRs so the NPT builder can pick correct cache types per range
- `HostPtBuild`: build the host's own page tables (its own CR3, separate from Windows')
- allocate per-CPU `VCPU_CONTEXT`s
- `SvmSetupPageTables`: build the two NPT trees (`npt_main` and `npt_hooks`)
- `SvmAllocateHostIdt`: build the host IDT (copies Windows' then overrides vectors 0-20)
- `SvmAllocateCpu` per CPU: VMCBs + MSR permission map (each per-CPU "vcore" is FWA-backed)
- `DynOffsetsInit`: pull `EPROCESS` field offsets out of `KDDEBUGGER_DATA64` so the HV doesn't bake offsets in at compile time
- `ProcessCacheInit` and `NptHookInit`: pre-allocate the hook table and shadow pages
- capture the System process CR3 from `PsInitialSystemProcess`
- `BroadcastVirtualize`: DPC fan-out to every CPU, each one captures its context with `RtlCaptureContext` and enters VMRUN

The early-return trick (capture context, set `Virtualized = TRUE`, VMRUN, captured RIP resumes inside the guest with the flag now set) is the standard way to virtualize an already-running thread. APM Vol 2 §15.5 (p.449) describes the VMRUN semantics that make this work.

The VMRUN loop lives in `src/arch/amd/svm.asm`. Stack layout is documented in the file header. The C exit handler is `SvmHandleVmexit` in `src/arch/amd/vmexit.c`.

## dual-NCR3 NPT scheme

![Dual NPT layout](docs/images/dual_npt.png)

AMD NPT has no execute-only permission (APM Vol 2 §15.25.5 p.496). To get a read-vs-execute split on a single physical page, two NPT trees are built and the active `NCR3` is swapped on the right kind of nested page fault.

- `npt_main`: the read view. Hooked pages have `NX=1` here, original PFN intact. Reads and writes succeed and see the unpatched bytes.
- `npt_hooks`: the execute view. Hooked pages point at an FWA-backed shadow page with the patch applied, `NX=0`. Non-hooked pages are `NX=1` globally so that when the guest's RIP leaves a hooked page, the CPU takes a #NPF and bounces back to `npt_main`.

On `#VMEXIT(NPF)` with `EXITINFO1` showing `P=1 Execute=1` (the instruction-fetch case, Vol 2 §15.25.6 p.497), the handler in `vmexit.c` decides which way to swap. The NP clean bit in `VmcbCleanBits` is cleared and `TlbControl` is set to `FLUSH_GUEST` (3h) so the CPU re-walks the new NPT instead of serving stale cached translations (Vol 2 Table 15-9 p.476).

![NPF dispatch flowchart](docs/images/npf_dispatch.png)

One optimization that matters for performance: when a hook causes a 2MB PDE to split into 512 x 4KB PTEs, the surrounding 511 PTEs in `npt_hooks` get their NX bit pre-cleared. Without this, every cross-page fetch in the same 2MB region would #NPF and ping-pong between the two trees. With it, the fault only fires at 2MB boundaries (rare for normal code). See `NptHookInstall` in `npt_hook.c`.

## host IDT

The host has its own IDT (`src/arch/amd/idt.c`). It starts as a copy of the Windows IDT and then overrides vectors 0-20 with the hypervisor's handlers, except for vector 2 (NMI) and vector 15 (reserved). NMI is intentionally left as the original Windows entry so `KiNmiInterrupt` and its IST stack take over - physical NMIs are normally latched while GIF=0 during VMEXIT and delivered to the guest on the next VMRUN.

When overriding entries the original `IST` field is preserved. The Windows IDT uses dedicated stacks for #DF, #MC and #NMI; clobbering IST would mean those critical exceptions land on whichever stack happened to be active, which on the host side is the VMM stack - exactly the stack that may already be corrupt when #DF fires.

The handlers do a SEH walk through the PE exception tables of the faulting RIP. If a `__try/__except` covers the address, the exception runs through that path. If not, `__svm_stgi` is issued (set GIF so `KeBugCheckEx` works) and the handler bugchecks with the captured frame.

## FWA (Firmware Wasted Allocator)

Credits to [Steven Richter (Hime7864)](https://github.com/Hime7864). The FWA was his work and his findings - he shared his implementation with me and I rewrote it for this project.

Windows only manages physical RAM ranges reported by firmware via `MmGetPhysicalMemoryRanges`. Between those ranges lie gaps. Some of the gaps are MMIO apertures or unmapped address space, but some are real DRAM that the OS just never claimed (typically EFI runtime / loader regions that survived `ExitBootServices`). The FWA allocator finds those gaps, validates them, and exposes a bump allocator over them.

Memory obtained from FWA is invisible to every Windows memory-manager API. No `MmGetPhysicalMemoryRanges` entry, no PFN database tracking, no pool tag. The hypervisor uses FWA for the stuff that would otherwise leave a forensic trail: VMCBs, MSR permission map, host page tables, NPT shadow pages, the hook table itself.

The scanner has to be careful about what's actually in a gap:

- the conventional 3-4 GB PCI MMIO aperture is rejected outright (reads can have side effects on real device registers, e.g. counter increments, FIFO pops, interrupt acks). `FWA_MMIO_APERTURE_LOW` / `_HIGH` in `fwa.h`.
- PE images sometimes live in firmware-reserved memory (loaded by the OS loader and never freed). The scanner reads the MZ header, parses `e_lfanew` as a `UINT32` (with bounds check), reads `SizeOfImage`, and skips past the image to keep scanning the rest of the gap.
- `FwaiIsZeroPage` is used as the final liveness check - if the page reads back as all-zero, it's claimed.

Caveat noted in the header: this is heuristic. Don't assume an FWA page is good until you've written and read it back.

If FWA finds nothing, the system still works - the allocators in `util.h` (`FwaAlloc` etc.) transparently fall back to `MmAllocateContiguousMemory`. You just lose the stealth property.

## NPT page hooks

`NptHookInstall(Cr3, TargetVa, PatchBytes, PatchLen, PatchOffset, Npt)`:

1. Walk the guest's CR3 to resolve the GVA to a GPA.
2. Find or allocate a slot in the global hook table (`g_NptHooks`).
3. Split the 2MB PDE for that GPA into 512 4KB PTEs in both trees.
4. Copy the original page contents into a pre-allocated FWA-backed shadow page, then apply the patch at `PatchOffset`.
5. `npt_main` PTE: original PFN, `NX=1`.
6. `npt_hooks` PTE: shadow page PFN, `NX=0`.
7. Pre-clear NX on the surrounding 511 PTEs in `npt_hooks` (the optimization mentioned in the dual-NPT section above).

`NptHookRemove(OriginalPa, Npt)` undoes those changes. The hook table allocation lives in FWA, so the slots themselves aren't in the driver image and don't show up in pool walks.

There's a separate `NptInstallInterception(Npt, TargetVa, Handler)` for the function-entry redirect case where you don't need a shadow page - just permission control so the execute fault fires a registered C handler before swapping NCR3.

## hiding the hypervisor from the guest

The HV's own pages get hidden by remapping their guest NPT entries to a dummy zero page in `npt_main` (so reads see zeros), while `npt_hooks` keeps the real PFN with `NX=0` (so the HV can still execute through them). See `NptHideMemory` and `NptHideHypervisorPages`.

The hide pass is not automatic - it's driven by the client over `VMMCALL`:

- on the first `HvCallPing`, `NptHideDriverImage` hides the driver `.text` / `.data` / `.rdata`. Hiding it during `DriverEntry` would NX-fault every instruction fetch from the driver code until execution leaves the driver image, so it's deferred until guest RIP is safely in usermode.
- on `HvCallHideHypervisor`, `NptHideHypervisorPages` hides the rest: the `VCPU_CONTEXT` array, every per-CPU VMM stack, every per-CPU vcore (VMCBs + MSR PM), the host IDT, and the host page tables.

Small globals inside the driver image (`g_HvContext`, `g_Fwa`, `g_ProcessCache`) aren't covered by the explicit hide list. The actually-sensitive stuff splits two ways: VMCBs, MSR PMs, host IDT, host PT, NPT shadow pages, and the hook table are FWA-backed (invisible to Windows memory APIs); the VCPU array and per-CPU VMM stacks live in non-paged pool (with `HV_POOL_TAG`) but get hidden via the NPT hide pass so direct PA reads from the guest see zeros.

EFER is intercepted in the MSRPM (`SvmSetupMsrPm`) and the guest sees `SVME=0` in its shadow copy. The real `SVME` bit is set on the host. Same approach for `VM_HSAVE_PA` - guest reads see a fake value.

## hypercall interface

Calling convention (`shared/shared.h`):

- `RCX` = `HV_HYPERCALL_REQUEST` (upper 32 bits = magic `0x56414343`, lower 32 = code)
- `RDX` = pointer to a request struct (guest VA, or 0 if none)
- `RAX` = `HV_STATUS_*` on return

Codes:

| code | name | what it does |
|------|------|--------------|
| 0x01 | `HvCallPing` | handshake; first call also triggers driver image hide |
| 0x02 | `HvCallDevirtualize` | clean shutdown via machine frame + iretq |
| 0x03 | `HvCallReadVirtualMemory` | read from another process's VA into caller |
| 0x04 | `HvCallWriteVirtualMemory` | write from caller into another process's VA |
| 0x05 | `HvCallGetEprocess` | PID -> EPROCESS via `ActiveProcessLinks` walk |
| 0x06 | `HvCallGetCr3` | EPROCESS -> `DirectoryTableBase` |
| 0x07 | `HvCallInstallNptHook` | install a page-level NPT hook |
| 0x08 | `HvCallRemoveNptHook` | remove a page-level NPT hook |
| 0x09 | `HvCallHideMemory` | hide a flat range of memory (map to zero page) |
| 0x0A | `HvCallHideProcessMemory` | hide a process VA range by walking that process's PT |
| 0x0B | `HvCallHideHypervisor` | re-trigger the HV page hide pass |

VMMCALL with a wrong magic (or an unknown code) gets `#UD` injected back into the guest.

The dispatcher and per-call handlers are in `arch/amd/vmexit.c` under `SvmiHandleVmmcall`.

## what's not here

In case it isn't clear from the rest of the doc, this project does not include:

- arbitrary cross-process memory access via shellcode / code injection
- CPUID intercept to hide the hypervisor's presence from CPUID-based detection
- timing-based detection hiding (TSC offset, RDTSC interception, etc.)

Those are all things a fully-featured offensive hypervisor would have. They're missing from here on purpose - this is the substrate, not a finished bypass.

## build / use

Built with WDK / Visual Studio. Standard kernel driver project. AMD-only - there's no Intel/VT-x backend.

Loading is done with a manual mapper / BYOVD loader of your choice (kdmapper, drvmap, whatever you prefer). Direct `sc create` won't work - the driver refuses to run unless `DriverObject` has the MZ signature, which only happens when the loader passes the driver base in that slot instead of a real `DRIVER_OBJECT`.

There's no usermode reference client in the repo right now. The hypercall interface (`shared/shared.h`) is the surface to call against.

## references

AMD references (AMD64 Architecture Programmer's Manual, sometimes called the APM):

- VMRUN / VMMCALL / VMLOAD / VMSAVE semantics: Vol 3 (instruction reference), Vol 2 §15
- VMCB layout: Vol 2 Appendix B (Table B-1 control, Table B-2 state save)
- Nested Paging: Vol 2 §15.25 (entry format §15.25.3 p.495, walk semantics §15.25.5 p.496, #NPF EXITINFO1 §15.25.6 p.497)
- MSR intercepts and MSRPM: Vol 2 §15.11 p.465
- SVM detection: Vol 2 §15.4 p.449, VM_CR §15.30 p.526
- ASID and TLB control: Vol 2 §15.16 p.475
- INVLPGA: Vol 3 p.404
- Event injection: Vol 2 §15.20 p.478

Background reading I found useful:

- noahware's [hyper-reV writeup](https://github.com/noahware/hyper-reV) for the general structure of how to document one of these things
- the AMD APM itself - if a behavior here looks weird, the answer is usually in there

## credits

[Steven Richter (Hime7864 / Bidenator)](https://github.com/Hime7864) - shared a lot of ideas with me on SVM and firmware memory, originally came up with the FWA technique. Overall nerd of knowledge and a good friend.
- aesi - process CR3 caching. 
