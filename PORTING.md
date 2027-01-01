# Porting NVMM to FreeBSD 15.1 (amd64, Intel VMX and AMD SVM)

Status: **analysis, phase 1**. No virtualization logic written yet.

Sources consulted (cloned into `refs/`, ignored by git):

| Tree | Ref | Commit |
|---|---|---|
| NetBSD `sys/dev/nvmm`, `lib/libnvmm` | trunk | `6af31c31` (2026-11-23) |
| DragonFly `sys/dev/virtual/nvmm`, `lib/libnvmm` | master | `9f0e625c` (2026-11-23) |
| FreeBSD (API only) | `releng/15.1` (15.1-RELEASE-p7) | `bb03631f` |
| QEMU `target/i386/nvmm`, `meson.build` | master | `2bfbe39d` |

---

## 1. Structure of the NVMM code

NVMM is split into three layers: an **MI frontend** (machine independent)
that manages machines, vCPUs, memory and ioctls; an x86 **MD backend**
(VMX for Intel, SVM for AMD) that only knows how to run a vCPU and
translate its exits; and a **userland library** (libnvmm) that provides the
stable ABI and contains the instruction emulator for I/O and MMIO. The
kernel does not emulate devices: QEMU does.

### 1.1 MI frontend (kernel)

| File (DragonFly) | Lines | Role |
|---|---:|---|
| `nvmm.h` | 101 | Public ABI: `nvmm_machid_t`, `nvmm_cpuid_t`, `struct nvmm_capability`, `struct nvmm_comm_page`, `NVMM_KERN_VERSION`. Also included from userland. |
| `nvmm_ioctl.h` | 157 | Ioctl structures and numbers (`_IOR/_IOW/_IOWR('N', n, …)`): capability, machine create/destroy/configure, vcpu create/destroy/configure/setstate/getstate/inject/run, hva/gpa map/unmap, ctl. |
| `nvmm_internal.h` | 147 | Kernel structures: `nvmm_owner` (who opened the device), `nvmm_cpu`, `nvmm_machine` (guest vmspace, hmapping, vCPUs), and above all `struct nvmm_impl`: the function table each backend implements. Limits: 128 machines, 128 vCPUs, 32 hmappings. |
| `nvmm.c` | 1022 | The actual frontend: static table of machines with one rwlock each, per-vCPU mutexes, ioctl dispatch, ownership checks (owner/pid), memory management (hva_map creates a VM object and maps it into the process, gpa_map maps the same object into the guest space), the `nvmm_do_vcpu_run` loop (calls the backend, resolves guest memory faults, returns to userland on a signal or reschedule), `nvmm_ident/init/fini`, `nvmm_ctl` for nvmmctl(8). No direct calls to the host kernel: everything goes through `os_*`. |
| `nvmm_os.h` | 403 | Operating-system abstraction layer: types (`os_vmspace_t`, `os_vmobj_t`, `os_rwl_t`, `os_mtx_t`, `os_cpu_t`, `os_cpuset_t`), macros for locks, malloc, atomics, current CPU, cpuset, preemption, IPIs, copyin/out, and the prototypes of the `os_*` functions to implement in one file per system. |
| `nvmm_dragonfly.c` | 437 | `os_*` implementation for DragonFly (vmspace, vm_object, mappings, physical pages, contiguous memory) + device glue (`make_dev`, cdevpriv, ioctl) + `DECLARE_MODULE`. **This is the file that becomes `nvmm_freebsd.c` for FreeBSD.** |
| `nvmm_netbsd.c` | 474 | The same for NetBSD (kept in the DragonFly tree to stay aligned). |

### 1.2 x86 MD backend

| File | Lines | Role |
|---|---:|---|
| `x86/nvmm_x86.h` | 682 | Public x86 ABI: vCPU state (segments, GPRs, CR, DR, MSR, interrupt state, x87/SSE FPU), exit reasons (`NVMM_VCPU_EXIT_*`: memory, I/O, MSR, HLT, CPUID, …), events to inject, configurations (CPUID, TPR), `nvmm_cap_md`. |
| `x86/nvmm_x86_internal.h` | 527 | DragonFly only: CPUID/MSR/CR constants and per-system CPU primitives (`x86_get_cr*`, debug registers, FPU save/restore, `xgetbv/xsetbv`). In NetBSD these come from `<x86/…>`. |
| `x86/nvmm_x86.c` | 507 | Code shared by VMX/SVM: CPUID masks exposed to the guest, PAT validation, XSAVE size, state sanitization. |
| `x86/nvmm_x86_vmx.c` | 3753 | Intel backend. `vmx_ident` (reads `IA32_VMX_*`: pin/proc/entry/exit controls, 4-level EPT, INVEPT, INVVPID, unrestricted guest), `vmx_init` (VMXON on every CPU via the `vmx_change_cpu` IPI), VPID ("ASID") allocation, per-vCPU VMCS and MSR bitmap/I/O bitmap creation, exit handlers (CPUID, HLT, I/O, RDMSR/WRMSR, CR, XSETBV, EPT violation → memory exit), event injection, get/set state via comm page, TLB generations (guest with INVVPID, host with INVEPT), the `vmx_vcpu_run` loop, L1TF mitigation (L1D flush in the entry MSR list). |
| `x86/nvmm_x86_vmxfunc.S` | 205 | `vmx_vmxon/vmxoff`, `vmx_vmlaunch/vmresume` with save/restore of host and guest GPRs, host LDT. Does not depend on kernel structure offsets (DragonFly generates `assym.h` anyway; we don't need it). |
| `x86/nvmm_x86_svm.c`, `x86/nvmm_x86_svmfunc.S` | 2993 + 179 | AMD backend. Out of scope until the last phase. |

### 1.3 libnvmm (userland)

| File | Lines (DF) | Role |
|---|---:|---|
| `nvmm.h` | 129 | Public API: `struct nvmm_machine`, `nvmm_vcpu`, `nvmm_io`, `nvmm_mem`, assist callbacks, `NVMM_USER_VERSION`. This is the header QEMU uses. |
| `libnvmm.c` | 576 | Opening `/dev/nvmm` (with `O_CLOEXEC`), ioctl wrappers, list of hva↔gpa areas for address translation, comm page management (vCPU state without copies), `nvmm_vcpu_run`. |
| `libnvmm_x86.c` | 3819 | I/O and MMIO assists: x86 instruction decoder and emulator (MOV, MOVS, STOS, INS/OUTS, arithmetic on memory…), GVA→GPA page walk, segment checks. The biggest piece, but pure userland. |
| `libnvmm.3` | 801 | Manual. |

---

## 2. NetBSD vs DragonFly: what DragonFly abstracted and how

The two versions are the same code by Maxime Villard, but split into two
lines that now exchange patches (in February 2026 NetBSD synchronized the
CPUID bits "with DragonFly"; in November 2026 DragonFly did a round of
"Improve OS independence"). The differences that matter:

1. **System layer.** NetBSD calls UVM, `kmem`, `xcall`, the x86 FPU
   functions and autoconf directly. DragonFly put everything behind
   `nvmm_os.h` + `nvmm_<os>.c` (memory and mappings `os_vmspace_*`,
   `os_vmobj_*`, `os_pagemem_*`, `os_pa_*`, `os_contigpa_*`; locks; cpuset;
   IPIs; preemption; `os_return_needed`) and `x86/nvmm_x86_internal.h` for
   CPU primitives. The frontend and backends contain very few `#ifdef`s
   (in `vmx_vcpu_run`, `vmx_machine_create`, `vmx_ident`). Adding a third
   system means adding a `__FreeBSD__` branch and one file.
2. **Comm page (the page shared with the vCPU state).** NetBSD: the user
   does `mmap()` on `/dev/nvmm` at offset `NVMM_COMM_OFF(machid, cpuid)`
   (requires a per-file `fo_mmap`). DragonFly: the kernel maps the object
   both into the kernel and into the process space during `vcpu_create` and
   returns the address in `args->comm`; no mmap on the device.
3. **Mutually incompatible ABIs.** NetBSD: kernel v2, libnvmm v2, with
   `comm->stop` and `nvmm_vcpu_stop()` (race-free exit from `vcpu_run`,
   used by QEMU if `NVMM_USER_VERSION >= 2`), plus
   `NVMM_CAP_ARCH_VCPU_CONF_XCR0_MASK` and extended XSAVE state (July
   2026). DragonFly: kernel v3 (`comm_size` in `nvmm_capability`), libnvmm
   v1, no `stop`. A libnvmm from one system does not talk to the kernel of
   the other.
4. **FPU.** NetBSD: `fpu_kern_enter()` + `fpu_area_save/restore`.
   DragonFly: `kernel_fpu_begin()` + `fpusave/fpurstor` + manual `CR0.TS`
   handling. DragonFly also made the ABI's FPU structures self-contained
   (they no longer include `<x86/cpu_extended_state.h>`).
5. **EPT pmap and host TLB.** Both systems **modified their own pmap** for
   NVMM: `pmap_ept_transform()` turns the pmap of a vmspace into an EPT
   pmap. NetBSD adds a `pm_tlb_flush` callback that increments a generation
   and sends a fake TLB shootdown to all CPUs; DragonFly uses `pm_invgen`,
   `pmap_add_cpu()` and a per-CPU flag (`RQF_HVM_MASK`,
   `hvm_break_wanted()`) added to the kernel for this purpose.
   **FreeBSD needs no kernel changes**: the pmap already has the `PT_EPT`
   type for bhyve (see §3).
6. **Event commit.** DragonFly moves `vmx_vcpu_event_commit()` after the
   `cli` and, if there are pending host events, exits with `ERESTART` so as
   not to lose the injected event. NetBSD does it before.
7. **Preemption.** NetBSD: `kpreempt_disable()` + `curlwp_bind()`.
   DragonFly: `crit_enter()`, no bind (kernel threads don't migrate).
8. **Suspend/resume.** NetBSD only (2022, pmf). DragonFly doesn't handle it.
9. **Device.** NetBSD: autoconf pseudo-device + `fd_clone` with its own
   fileops. DragonFly: `make_dev` + `devfs_set_cdevpriv`; requires
   `O_CLOEXEC` on open; `O_WRONLY` = nvmmctl.
10. **Limits.** Maximum guest RAM 128 GiB in NetBSD, 127 TiB in DragonFly.
11. **Recent fixes not yet cross-checked.** NetBSD 2026: race on the `stop`
    bit, leak in machine destruction, reading `VMCS_EXIT_REASON` after a
    failed `vmlaunch`, #CP, extended XSAVE. DragonFly November 2026: CR0.NE
    in VMX, event filtering and re-injection, dynamic
    `xcr0_valid/cr4_valid/efer_valid`, CPUID, XSETBV. They must be verified
    one by one against the chosen base.

### Choice of base: NetBSD code + DragonFly abstraction layer

With the NetBSD ABI (decision **D1**, §6) the base is the **NetBSD** code:
it is the one that implements that ABI (kernel v2, `comm->stop`,
`NVMM_VCPU_CONF_XCR0_MASK`, extended XSAVE, suspend, 2026 fixes). From
DragonFly we take the **method**, not the frontend:

- DragonFly's `nvmm_os.h` with an additional `__FreeBSD__` branch (the
  NetBSD and DragonFly branches stay, so diffs against the originals remain
  readable);
- NetBSD's `nvmm.c` with the direct UVM/kmem/rwlock calls replaced by
  `os_*`, as DragonFly did; the system glue (autoconf, fileops, pmf) leaves
  `nvmm.c` and goes into `nvmm_freebsd.c`;
- DragonFly's self-contained FPU structures (`struct nvmm_x64_state_fpu`)
  in place of `struct fxsave` from `<x86/cpu_extended_state.h>`, which
  FreeBSD does not have: same field names and same layout (512 bytes), so
  the ABI towards QEMU stays the NetBSD one;
- `__BIT`/`__BITS` defined for FreeBSD where needed (also in headers seen
  by userland).

The comm page follows the NetBSD ABI: the user does `mmap()` on `/dev/nvmm`
at offset `NVMM_COMM_OFF(machid, cpuid)`. On FreeBSD this is
`d_mmap_single` in the `cdevsw`, which returns the VM object of the
machine's comm page at the right offset (the same mechanism as bhyve's
`devmem`).

---

## 3. Kernel API mapping

Legend: NB = NetBSD, DF = DragonFly, FB = FreeBSD 15.1. FreeBSD names are
those verified in `refs/freebsd/sys` and, where there is a precedent, in
bhyve (`sys/amd64/vmm`, `sys/dev/vmm`).

### 3.1 Guest memory

| NVMM function | NB | DF | FB 15.1 |
|---|---|---|---|
| guest address space | `uvmspace_alloc` + `pmap_ept_transform` (patched pmap) | `vmspace_alloc` + `pmap_ept_transform(pmap, PMAP_EMULATE_AD_BITS?)` (patched pmap) | `vmspace_alloc(min, max, pinit)` with `pinit` = `pmap_pinit_type(pmap, PT_EPT, flags)`, exactly like bhyve's `ept_vmspace_alloc()`; `vmspace_free()` |
| EPT pmap flags | global `pmap_ept_has_ad` | flag in `pmap_ept_transform` | `pm_flags`: `PMAP_PDE_SUPERPAGE`, `PMAP_EMULATE_AD_BITS` (Ivy Bridge has no A/D bits in EPT, Haswell does), `PMAP_SUPPORTS_EXEC_ONLY`, and the IPI vector in `PMAP_NESTED_IPIMASK` |
| memory object (hva/gpa) | `uao_create` | `default_pager_alloc` | `vm_object_allocate(OBJT_SWAP, atop(size))` (or `OBJT_PHYS` if wired, see **D2**); `vm_object_reference` / `vm_object_deallocate` |
| map the object into the process (hva) and into the guest (gpa) | `uvm_map` | `vm_map_insert` + `vm_map_inherit` + `vm_map_kernel_wiring` | `vm_map_fixed()` / `vm_map_find()` with `MAP_INHERIT_SHARE` or `vm_map_inherit()`; `vm_map_wire()` if wired; `vm_map_remove()` |
| fault on EPT violation | `uvm_fault` | `vm_fault(map, va, prot, flags)` | `pmap_emulate_accessed_dirty()` then `vm_fault(map, gpa, ftype, VM_FAULT_NORMAL, NULL)` (like bhyve's `vm_handle_paging`) |
| host TLB invalidation after guest pmap changes | `pm_tlb_flush` callback → per-machine generation + kick to all CPUs | `pm_invgen` + `pmap_add_cpu` + `RQF_HVM_MASK` | **No callback**: the FreeBSD pmap increments `pm_eptgen`, sends the `PMAP_NESTED_IPIMASK` IPI to the CPUs in `pm_active` and waits with SMR (`pm_eptsmr`). The backend must do what bhyve's `vmx_run` does: `CPU_SET_ATOMIC(cpu, &pm_active)`, `smr_enter(pm_eptsmr)`, compare with the per-CPU generation seen, `INVEPT` if different, `smr_exit` after the VM exit. Replaces NVMM's `mach_htlb_gen`/`htlb_want_flush`. |
| aligned kernel pages (VMCS, bitmaps) | `uvm_km_alloc` | `kmem_alloc(kernel_map)` | `kmem_malloc(size, M_WAITOK \| M_ZERO)` / `kmem_free(ptr, size)` |
| one zeroed physical page | `uvm_pagealloc` | `vm_page_alloczwq` | `vm_page_alloc_noobj(VM_ALLOC_WIRED \| VM_ALLOC_ZERO \| VM_ALLOC_WAITOK)` + `VM_PAGE_TO_PHYS`; free with `vm_page_unwire_noq` + `vm_page_free` |
| physically contiguous memory | `uvm_pglistalloc` | `contigmalloc` / `contigfree` | `kmem_alloc_contig(size, M_WAITOK \| M_ZERO, 0, ~0, PAGE_SIZE, 0, VM_MEMATTR_WRITE_BACK)` / `kmem_free`; physical address with `vtophys()` |
| physical address of the guest PML4 | `pm_pdirpa[0]` | `vtophys(pm_pml4)` | `vtophys(pmap->pm_pmltop)` (EPT root; bhyve passes it to `eptp()`) |

### 3.2 Allocation, locks, atomics

| | NB | DF | FB 15.1 |
|---|---|---|---|
| malloc | `kmem_alloc/kmem_zalloc` | `kmalloc(M_NVMM)` | `malloc(9)`, `MALLOC_DEFINE(M_NVMM, …)`, `M_WAITOK \| M_ZERO` |
| machine rwlock | `krwlock_t` | `lockmgr` | `sx(9)` (`sx_slock/sx_xlock/sx_xunlock`, `sx_xlocked`). Not `rwlock(9)`: whoever holds it sleeps (malloc `M_WAITOK`, `vm_map_*`). |
| vCPU mutex | `kmutex_t` | exclusive `lockmgr` | exclusive `sx(9)`. Not `mtx(9)`: it is held for the whole `vcpu_run`, which can sleep in `vm_fault`. |
| atomics | `atomic_inc_uint`… | `atomic_add_int`… | `atomic_add_int`, `atomic_subtract_int`, `atomic_load_int`, `atomic_add_64` (`<machine/atomic.h>`) |
| assert | `KASSERT` | `KKASSERT` | `KASSERT(expr, (msg))` (different syntax: a wrapper is needed), `sx_assert(SA_XLOCKED)` |
| printf | `printf` | `kprintf` | `printf` |
| time | `time_second` | `time_second` | `time_second` |

### 3.3 CPU, per-CPU, preemption, IPI

| | NB | DF | FB 15.1 |
|---|---|---|---|
| iterate over CPUs | `CPU_INFO_FOREACH` | `globaldata_find(i)` | `CPU_FOREACH(i)` + `pcpu_find(i)`; `mp_ncpus`, `mp_maxid`, `MAXCPU` |
| current CPU | `cpu_number()` | `mycpuid` | `curcpu` / `PCPU_GET(cpuid)` |
| TSS, GDT, GS base, host IDT (for the VMCS) | `ci_tss`, `ci_gdt`… | `gd_prvspace->common_tss`… | `PCPU_GET(tssp)`, `*PCPU_PTR(gdt)`, `get_pcpu()`, `r_idt.rd_base`, TR selector `GSEL(GPROC0_SEL, SEL_KPL)` (the same as `vmm_host.h`) |
| cpuset | `kcpuset_t` | `cpumask_t` | `cpuset_t`, `CPU_ISSET`, `CPU_SET_ATOMIC`, `CPU_CLR_ATOMIC`, `all_cpus` |
| no preemption | `kpreempt_disable` | `crit_enter` | `critical_enter()` / `critical_exit()` (hardware interrupts always possible) |
| bind the thread to the CPU | `curlwp_bind` | not needed | `sched_pin()` / `sched_unpin()` |
| "must I return to userland?" | `preempt_needed()`, `LW_USERRET` | `hvm_break_wanted()`, `LWP_MP_URETMASK` | `td->td_ast != 0 \|\| td->td_owepreempt` (identical to bhyve's `vcpu_should_yield()`) |
| IPI to one CPU, with wait | `xc_unicast` + `xc_wait` | `lwkt_send_ipiq` + `lwkt_wait_ipiq` | `smp_rendezvous_cpus(set, smp_no_rendezvous_barrier, fn, smp_no_rendezvous_barrier, arg)` |
| IPI to all CPUs | `xc_broadcast` | `lwkt_cpusync_simple` | `smp_rendezvous(NULL, fn, NULL, arg)` (used by bhyve for VMXON/VMXOFF) |
| kick a running vCPU | fake TLB shootdown | gd_reqflags | own vector from `lapic_ipi_alloc(pti ? &IDTVEC(justreturn1_pti) : &IDTVEC(justreturn))`, then `ipi_cpu()`/`ipi_selected()`; free it with `lapic_ipi_free()` on unload |
| S3 suspend/resume (VMXON lost) | pmf | — | `EVENTHANDLER(power_suspend)` → VMXOFF on all CPUs, `EVENTHANDLER(power_resume)` → VMXON. Not `vmm_resume_p`: `mp_x86.c` calls it only on APs, never on CPU 0 (see **F2-3**). |

### 3.4 FPU, MSR, registers

| | NB | DF | FB 15.1 |
|---|---|---|---|
| free the FPU from the host thread | `fpu_kern_enter()` | `kernel_fpu_begin()` | `fpu_kern_enter(curthread, NULL, FPU_KERN_NOCTX)`: saves user state into the PCB, enters a critical section; `fpu_kern_leave(curthread, NULL)` at the end. bhyve alternative: `fpuexit(curthread)` + `fpu_enable()`/`fpu_disable()`. |
| save/load the guest FPU | `fpu_area_save/restore(area, mask)` | `fpusave/fpurstor` + CR0.TS | inline `xsave`/`xrstor` with the **vCPU mask** (FreeBSD's `fpusave()`/`fpurestore()` use the global `xsave_mask`, unsuitable); guest XCR0 with `xsetbv` (already in NVMM) |
| host XSAVE features and MXCSR mask | `x86_xsave_features`, `x86_fpu_mxcsr_mask` | `npx_xcr0_mask`, `npx_mxcsr_mask` | `xsave_mask` (or `vmm_host_xcr0` computed with `rxcr(0)`), `cpu_mxcsr_mask`, `cpu_max_ext_state_size` |
| MSR | `rdmsr/wrmsr` | same | `rdmsr`, `wrmsr`, `rdmsr_safe` (`<machine/cpufunc.h>`) |
| CR and DR | `rcr0/lcr0`, `rdr0/ldr0` | `load_cr0`, `load_dr0` | `rcr0/load_cr0`, `rcr4/load_cr4`, `rdr0…rdr7`, `load_dr0…load_dr7` |
| host thread debug registers | `x86_dbregs_save(curlwp)` | `pcb_flags & PCB_DBREGS` | same as DF: `curpcb->pcb_flags & PCB_DBREGS`, `pcb_dr0…pcb_dr7` |
| CPUID | `x86_cpuid2` | `cpuid_count` | `cpuid_count(leaf, subleaf, regs[4])`, `do_cpuid`; `cpu_feature2 & CPUID2_VMX`, `cpu_vendor_id == CPU_VENDOR_INTEL` |

### 3.5 Userland, device, module

| | NB | DF | FB 15.1 |
|---|---|---|---|
| copyin/copyout | same | same | `copyin`, `copyout` (the kernel already copies the arguments of `_IOR/_IOW` ioctls, up to `IOCPARM_MAX` = 8 KiB; nested pointers such as `conf` stay with `copyin`) |
| device node | pseudo-device + `fd_clone` | `make_dev` + `dev_ops` | `make_dev_s(&args, &dev, "nvmm")` with `struct cdevsw { .d_version = D_VERSION, .d_name, .d_open, .d_ioctl }`, `mda_mode = 0640`, dedicated group to be decided |
| per-file-descriptor state | own file | `devfs_set_cdevpriv(fp, …)` | `devfs_set_cdevpriv(owner, dtor)` / `devfs_get_cdevpriv(&owner)`; the destructor calls `nvmm_kill_machines()` |
| `O_CLOEXEC` mandatory | yes | yes | FreeBSD's `d_open` does not see `O_CLOEXEC` (it becomes a descriptor flag): the check must be removed or moved into libnvmm |
| comm page in the process | mmap on `/dev/nvmm` | mapped by the kernel | like DF (`vm_map_find` in the `vmspace` of `curproc`) |
| module | `MODULE(MODULE_CLASS_DRIVER, nvmm, …)` | `DECLARE_MODULE` | `DECLARE_MODULE(nvmm, …, SI_SUB_DRIVERS, SI_ORDER_ANY)` + `MODULE_VERSION(nvmm, 1)`; build with `bsd.kmod.mk` |
| is vmm.ko present? | — | — | `MOD_SLOCK` + `module_lookupbyname("vmm")` at `MOD_LOAD` (vmm.ko declares `DECLARE_MODULE(vmm, …)` + `MODULE_VERSION(vmm, 1)` in `sys/dev/vmm/vmm_dev.c`). For the opposite case see **D3**. |

---

## 4. Risk points (hardest first)

1. **Guest memory on FreeBSD's EPT pmap.** The NVMM code assumes a callback
   from the pmap; on FreeBSD we must instead adopt bhyve's protocol
   (`pm_active`, `pm_eptgen`, SMR, IPI vector in the pmap flags). A mistake
   here means stale TLBs: the guest sees pages already freed by the host,
   i.e. host memory corruption. On Ivy Bridge (3rd gen) EPT has no A/D
   bits: `PMAP_EMULATE_AD_BITS` is needed, together with going through
   `pmap_emulate_accessed_dirty()` before `vm_fault()`.
2. **The `vcpu_run` loop inside the FreeBSD scheduler.** Critical section,
   interrupts disabled around VM entry, checking `td_ast`, signals (QEMU
   wakes vCPU threads with a signal), `ERESTART` semantics in FreeBSD
   ioctls (restarts the syscall: fine only if the state is consistent),
   restoring host MSRs (`KGSBASE`, `STAR/LSTAR/SFMASK` already handled by
   NVMM; `TSC_AUX`, `PAT`, `EFER` and the PTI vectors to be verified: on
   3rd/4th-gen Intel FreeBSD enables PTI for Meltdown).
3. **FPU/XSAVE.** FreeBSD does lazy FPU switching (`fpcurthread`,
   `PCB_KERNFPU`): if the guest writes the FPU while the kernel believes it
   belongs to the host thread, the state of user processes is silently
   corrupted. Must be tested with a guest that uses AVX and a host that
   does the same.
4. **Coexistence with other hypervisors.** If vmm.ko is loaded *after*
   nvmm.ko, its `VMXON` fails silently (we are already in VMX root) and on
   unload it does `load_cr4(rcr4() & ~CR4_VMXE)` while the CPU is in VMX
   operation: **#GP and panic**. Worse: with `VMPTRLD` bhyve could run VMs
   inside our VMXON. VirtualBox (vboxdrv), on the other hand, detects
   `CR4.VMXE` by itself and refuses.
5. **Comm page and memory mapped into the process.** Destruction order
   between descriptor close (`cdevpriv` dtor), process exit (vmspace
   already torn down) and `fork()` (mappings not to be inherited).
   DragonFly has a dedicated comment on this at `nvmm.c:154`.
6. **Module unload.** Refuse with active machines, `VMXOFF` and `CR4.VMXE`
   cleared on all CPUs, free the IPI vector, VPID and VMXON regions. A
   mistake here is a panic at `kldunload`.
7. **Suspend/resume.** After S3 the CPUs leave VMX: without hooks the VMs
   restart on a CPU that is not in VMX operation. On a NAS suspend is
   rare: later phase.
8. **Fixes not cross-checked between NetBSD and DragonFly** (§2 point 11):
   must be checked because some are security-related.
9. **libnvmm and QEMU.** Low risk: libnvmm is portable userland; QEMU
   enables NVMM only with `host_os == 'netbsd'` in `meson.build`, so a
   build patch plus system `#include`s are needed.

---

## 5. Roadmap

Each phase ends with a module that loads and unloads without panic on your
test machine, and with one commit per logical step.

| Phase | Content | Acceptance test (yours, on dedicated hardware) |
|---|---|---|
| **1. Skeleton** | `sys/modules/nvmm/Makefile`, `sys/dev/nvmm/`: NetBSD frontend converted to `os_*`, `__FreeBSD__` branch in `nvmm_os.h`, `nvmm_freebsd.c` with device and module; real `vmx_ident` (VMX, EPT, unrestricted guest, INVEPT/INVVPID) without VMXON; refusal if vmm.ko is present; `/dev/nvmm` with working `NVMM_IOC_CAPABILITY` and `ENOSYS` for the rest | clean build; `kldload` on the i5 → "attached" message; on a CPU without VMX/EPT/UG → refusal with message, no panic; with vmm.ko loaded → refusal; a small program reads the capability; clean `kldunload` |
| **2. VMXON per CPU** | `vmx_init/fini`: `IA32_FEATURE_CONTROL`, `CR4.VMXE`, VMXON regions, `smp_rendezvous`, VMXOFF on unload, suspend/resume (F2-1..3) | load/unload repeated 100 times; `kldload vmm` after nvmm refused (per **D3**) |
| **3. Machine and vCPU** | EPT vmspace, VMCS, VPID, MSR/I/O bitmaps, comm page in the process, create/destroy/configure/setstate/getstate ioctls | creation and destruction of 128 machines; process exit without destroying → no leak (`vmstat -m`, `sysctl vm.stats`) |
| **4. Guest memory** | `hva_map/unmap`, `gpa_map/unmap`, VM objects, faults, `pm_eptgen` protocol | test that maps, writes from the host and reads back from the guest pmap; unmap while another vCPU is running |
| **5. vcpu_run** | execution loop, exits, event injection, FPU, signals | minimal guest (a few bytes of real-mode code doing `out` and `hlt`), then a Linux kernel with `-kernel` |
| **6. libnvmm** | port of DragonFly's `lib/libnvmm` (`bsd.lib.mk` Makefile, headers), nvmmctl(8) | libnvmm tests (`tests/lib/libnvmm` from NetBSD/DragonFly) |
| **7. QEMU `accel=nvmm`** | patch to `meson.build` (`host_os == 'freebsd'`), headers, port in local `emulators/qemu` | FreeBSD and Linux guests with `-accel nvmm`, comparison with TCG; then integration into FreedomNAS's VM module |
| **8. SVM** | AMD backend | as phases 5–7 on an AMD machine |

Cross-cutting phases, to be done when needed: suspend/resume, cross-checking
NetBSD↔DragonFly fixes, sysctl/statistics, FreeBSD package.

---

## 6. Decisions taken (2026-11-24)

| | Decision | Notes |
|---|---|---|
| **D1. ABI towards userland** | **NetBSD**: kernel v2, libnvmm v2, `comm->stop` / `nvmm_vcpu_stop()`, `NVMM_VCPU_CONF_XCR0_MASK` | more complete; QEMU already uses it as-is. More work: NetBSD base converted to `os_*` (see §2) and comm page via `d_mmap_single`. |
| **D2. Guest memory** | **pageable** (`OBJT_SWAP`, fault on EPT violation) | wired memory is added later, once the pageable one is stable: one thing at a time, so we know where problems come from. |
| **D3. vmm.ko loaded after nvmm.ko** | nvmm.ko also declares **`MODULE_VERSION(vmm, 1)`** | the linker refuses vmm.ko before running its code; plus the check at nvmm.ko load time if vmm is already present. |
| `/dev/nvmm` permissions | `root:nvmm 0660`, fixed GID 402 (decided 2026-11-25) | the kernel does not resolve group names: the package creates `nvmm` with the same GID, free in the ports GIDs registry. |
| Repo | `~/git-projects/freedomnas/freebsd-nvmm`, local commits | no remote until you create one. |
| Copyright of new files | `Sarah Chiandotto` | confirmed 2026-11-25. |

### Phase 2 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **F2-1. VMXON fails on one CPU** | **clean refusal**: outcome recorded CPU by CPU, VMXOFF on those already enabled, `kldload` fails with a message naming the CPU | NetBSD panics; without a console that would be a machine that stops responding. |
| **F2-2. `CR4.VMXE` already set at load** | **refusal**: "VMX already in use by another hypervisor" | another hypervisor (e.g. VirtualBox with a running VM) is in VMX root; on unload we would switch VMX off under its feet. |
| **F2-3. Resume from S3** | **right away**, via `power_suspend`/`power_resume` → the frontend's `nvmm_suspend()`/`nvmm_resume()` → VMXOFF/VMXON on all CPUs | `power_*` chosen over `vmm_resume_p` because the latter does not cover CPU 0. Not testable on the machine without a display. |

### Phase 3 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **P3-1. VMCS and vCPU migration** | **as NetBSD/DragonFly**: the VMCS stays loaded on the last CPU, remote VMCLEAR via IPI (`smp_rendezvous_cpus`) only when the vCPU changes CPU | code already proven in two systems, ported almost line by line. |
| **P3-2. Leak verification** | **read-only sysctl counters** `hw.nvmm.machines`, `hw.nvmm.vcpus`, `hw.nvmm.kpages` | must return to 0 after every test; later useful for FreedomNAS's VM module. |
| **P3-3. Test tool** | **`tools/nvmmtest`** with direct ioctls now; **NetBSD's libnvmm tests after phase 5** | one thing at a time: libnvmm stays at phase 6, its tests need `vcpu_run`. |

For the rest, phase 3 follows bhyve and NetBSD: vmspace with EPT pmap
(`pmap_pinit_type(PT_EPT)`, `PMAP_EMULATE_AD_BITS` without A/D bits), IPI
vector for EPT invalidations allocated at load with `lapic_ipi_alloc`
(fallback `IPI_AST`, brought forward from phase 5 because the EPT pmap
already wants it at creation), ioctls open only for machines and vCPUs
(memory and `vcpu_run` stay `ENOSYS`).

### Phase 4 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **P4-1. Testing memory before a guest runs** | **debug ioctl only in the test build** (`make -DNVMM_DEBUG`): given a gpa, fault through the EPT pmap and read/write the physical page the guest would see | the riskiest part (faults and EPT mappings) tested on its own, before mixing it with `vcpu_run`. The normal module does not have the ioctl. |

Faults like bhyve: `pmap_emulate_accessed_dirty()` (only on CPUs without EPT
A/D bits, e.g. Ivy Bridge) and then `vm_fault()` on the EPT vmspace. On the
test machine (Haswell, A/D bits present) the emulation is not exercised. The
invalidation protocol (`pm_active`, `pm_eptgen`, SMR) is only needed with a
running guest: phase 5.

### Phase 5 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **P5-1. Sub-steps** | **5a** assembly, loop, HLT/I/O/EPT violation exits, interrupts and NMI; **5b** MMIO exits and EPT protocol under load; **5c** CPUID with masks, MSR, CR, XSETBV; **5d** FPU, debug registers, TSC; **5e** signals, `comm->stop`, preemption. Each tested on the machine | without a console a panic must be attributable to a single piece. The EPT violation exit moved from 5b to 5a: with pageable memory every first access to a page produces it, the guest cannot even read its first instruction without it. |
| **P5-2. FPU** | **like NetBSD**: `fpu_kern_enter(FPU_KERN_NOCTX)` and XRSTOR/XSAVE of the guest state around every entry | simple, and the FPU state of host processes is never exposed to the guest; the lazy bhyve-style optimization will be evaluated later. |
| **P5-3. End-of-phase criterion** | **micro-guest in `nvmmtest`**; booting Linux moves to phase 7 with QEMU | without libnvmm and QEMU we would need a throwaway loader. |

They follow bhyve without choices: EPT protocol (`pm_active`, SMR,
`pm_eptgen`, INVEPT), restoring GDTR/IDTR (limits) and LDTR after every
exit, host NMIs re-raised with `int $2`.

### Phase 6 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **P6-1. Where it installs** | **base-system paths**: `/usr/lib/libnvmm.so.0`, `/usr/include/nvmm.h` and `/usr/include/dev/nvmm/`, `/usr/sbin/nvmmctl`, man pages in `/usr/share/man` | nvmm takes the place of vmm in the system; with pkgbase the files arrive as a package, so they are not mixed with FreeBSD's without control. |
| **P6-2. NetBSD tests** | **ATF tests run with `kyua`** (in FreeBSD's base system): NetBSD's `t_io_assist`/`t_mem_assist` scripts with their programs, installed in `/usr/tests/lib/libnvmm` | NetBSD's structure preserved, result readable with `kyua report`; the programs can still be run by hand. |

### Phase 7 decisions (2026-11-25)

| | Decision | Notes |
|---|---|---|
| **P7-1. How QEMU arrives** | **same `emulators/qemu` port** with the patch in `files/`, in FreedomNAS's pkg repo at higher priority | like Pi-hole: upstream source + `files/patch-*`; the package stays `qemu`. The `meson.build` patch will then be proposed to upstream QEMU. |
| **P7-2. Version** | **the one in the FreeBSD port** | stable release, the one users would run. |
| **P7-3. Test machine and criterion** | build packages from `pkg`; guests: official FreeBSD 15.1 image and **Alpine** (virt); end of phase = both up to login with `-accel nvmm`, timings compared with TCG | first QEMU built by hand with the patch, then the port. |

The rest of NetBSD's `vmx_init` (VPID bitmap, INVEPT/INVVPID type, EPTP
type, L1TF, maximum CPUID leaves) arrives with phase 3, where it is used.
The IPI vector for vCPU kicks arrives with phase 5.

---

## 7. Build and test

Compilation is done on the test machine (Intel i5), booted from a dedicated
disk with **FreeBSD 15.1 only**: no FreedomNAS, so FreedomNAS's disk stays
as it is.

The disk (Hitachi 320 GB) is prepared from the PC with
`tools/devbox/make-devbox.sh`. The script uses the image builder's
`freebsd/qemu-driver.sh` without modifying it: it boots the official
FreeBSD 15.1 VM image and hands it the disk as a second disk, then
`tools/devbox/devbox-in-guest.sh` does the following:

- GPT over the whole disk: `freebsd-boot` (gptboot, BIOS boot), FAT32 ESP
  (UEFI boot), 8 GiB swap, UFS for the rest; labels `nvmm*`, so the disk
  can be moved to any machine;
- base system from pkgbase (`FreeBSD-set-minimal`, `-base`, `-kernels`:
  compiler and headers included) at the latest 15.1 patch level, with the
  FreeBSD-base repository enabled for `pkg upgrade`;
- `git-lite`, `sudo`, `rsync`; `releng/15.1` sources in `/usr/src` (same
  patch level as the kernel);
- `sshd`, DHCP on any NIC, hostname `nvmm-dev`, user `admin` (wheel group,
  passwordless sudo) and `root` with password `freedomnas` and your SSH key.

## 8. Phase 1 status (2026-11-24)

Done, builds clean (`-Werror`) on the development disk (15.1-p7):

- `nvmm.ko`: NetBSD frontend on `os_*`, FreeBSD glue (`/dev/nvmm`
  `root:wheel 0600`, `d_mmap_single` for the comm page), complete
  `vmx_ident` with protected MSR reads (`rdmsr_safe`) and messages for VMX
  disabled in the firmware, missing EPT, unrestricted guest and VPID;
  `NVMM_IOC_CAPABILITY` working, the other ioctls answer `ENOSYS`;
- all external symbols of the module exist in the 15.1-p7 kernel;
- `tools/nvmmcap`: reads the capability and checks `ENOSYS`.

Tested in a throwaway FreeBSD VM on an AMD CPU (never on the work PC): clean
refusal "this CPU is not supported"; with vmm.ko loaded the linker refuses
nvmm.ko. The first version **panicked** in that very refusal: FreeBSD sends
`MOD_UNLOAD` even after a failed `MOD_LOAD`, and `nvmm_fini()` ran on a
never-initialized module. Fixed.

Fixes to NetBSD bugs found while porting (to report upstream):
`nvmm_enter_sig()` returns 0 after an interrupted wait (then `nvmm_exit()`
unbalances the counter), `nvmm_kill_machines()` leaks the comm object,
`gpa_unmap` rejects the last page (DragonFly has already fixed it).

### Test on the test machine (i5)

```sh
cd ~admin && git clone <this repo> freebsd-nvmm   # or rsync from the PC
cd freebsd-nvmm/sys/modules/nvmm && make
cd ../../../tools/nvmmcap && make

sudo kldload ../../sys/modules/nvmm/nvmm.ko && dmesg | tail -3
#   expected: "nvmm: attached, using backend x86-vmx"
./nvmmcap                     # expected: version 2 ... "OK"
sudo kldload vmm              # expected: refused,
dmesg | tail -2               #   "interface vmm.1 already present in the KLD 'nvmm.ko'"
sudo kldunload nvmm           # expected: clean
sudo kldload vmm && sudo kldload ../../sys/modules/nvmm/nvmm.ko
#   expected: nvmm refused by the linker; then: sudo kldunload vmm
```

With `boot -v` (or `sysctl debug.bootverbose=1` before the load) the module
also prints whether EPT has A/D bits (Haswell yes, Ivy Bridge no) and the
XCR0 mask.

On the test machine:

```sh
cd /path/freebsd-nvmm/sys/modules/nvmm
make
kldload ./nvmm.ko && dmesg | tail      # only you, on the test hardware
```

I only build there: you run `kldload`/`kldunload`.

### Result on the test machine (2026-11-25)

Intel Core i5-4440 (Haswell), FreeBSD 15.1-RELEASE-p7, `netfreebsd` disk
over USB. Repo copied with `git archive` + `tar` over SSH, clean build
(`-Werror`) of `nvmm.ko` and `nvmmcap` on the machine.

| Test | Result |
|---|---|
| `kldload nvmm.ko` (bootverbose) | ok: "VMX EPT A/D bits present, XCR0 mask 0x7", "attached, using backend x86-vmx"; `/dev/nvmm` `root:wheel 0600` |
| `nvmmcap` | ok: version 2, state_size 1008, 128 machines, 256 vCPUs, xcr0 0x7, `MACHINE_CREATE` → `ENOSYS` |
| `kldload vmm` with nvmm loaded | refused by `kldload(8)` itself ("module already loaded or in kernel"): it finds `vmm` via `modfind` thanks to `MODULE_VERSION(vmm, 1)`, even before the linker |
| `kldunload nvmm` | ok, `/dev/nvmm` gone |
| `kldload vmm` then `nvmm.ko` | nvmm refused by the linker: "interface vmm.1 already present in the KLD 'vmm.ko'!" |
| `kldunload vmm` | ok, system clean |

No panic. The "failed to load CTF for nvmm.ko" message is informational only
(module without a CTF section for DTrace). Phase 1 closed.

## 9. Phase 2: VMXON per CPU (2026-11-25)

Done (commits `8f542fc`, `70349a8`): per-CPU VMXON regions, lock of
`IA32_FEATURE_CONTROL` if unlocked, `CR4.VMXE` + VMXON in `smp_rendezvous`
with per-CPU outcome; clean refusal if `CR4.VMXE` is already set (F2-2) or
if VMXON fails on a CPU, with rollback on the others (F2-1); VMXOFF on
unload; suspend/resume via `power_suspend`/`power_resume` (F2-3).

On the test machine (i5-4440, 4 CPUs):

| Test | Result |
|---|---|
| `kldload` (bootverbose) | ok: "VMXON on 4 CPUs", "attached, using backend x86-vmx" |
| `kldload vmm` with nvmm loaded | refused |
| 100 `kldload`/`kldunload` cycles | 100/100, no error messages. Each load rechecks `CR4.VMXE` on all CPUs, so every round also verifies that the previous unload did VMXOFF everywhere |
| at the end of the test | no module loaded |

Not tested: S3 suspend (machine without a display) and the error branches
(VMXE busy, VMXON failed), which do not occur on this hardware.

## 10. Phase 3: machines and vCPUs (2026-11-25)

Done (commits `0c603ed`…`d07c370`): vmspace with EPT pmap like bhyve, IPI
vector allocated at load, `hw.nvmm.*` counters, `nvmm_x86.c` on FreeBSD, VMX
backend for machines and vCPUs (VMCS with remote VMCLEAR, MSR bitmap and
guest MSR list, VPID with a spin mutex because it is taken in the VMCS
critical section, setstate/getstate, configure CPUID/TPR/XCR0, event
injection, per-vCPU suspend/resume), ioctls open except memory and
`vcpu_run`, `tools/nvmmtest`.

NetBSD/DragonFly bugs found in this phase (to report):
- RESET state with `fx_mxcsr_mask` at 0: setstate does `mxcsr &= mask` and
  a new vCPU starts with MXCSR 0 instead of 0x1F80 (QEMU hides it by always
  passing its mask);
- `vmx_vcpu_create`/`vmx_vcpu_destroy` free the cpudata with
  `sizeof(*cpudata)`, whereas it is allocated with the XSAVE area at the
  tail.

On the test machine (i5-4440), `nvmmtest` 3 rounds in a row, all OK:

| Test | Result |
|---|---|
| 128 machines, the 129th `ENOBUFS`, double destroy refused | ok |
| 256 vCPUs in one machine, beyond the limit and duplicate refused | ok |
| RESET state (RIP, CS, CR0, CR4 without VMXE, DR7, FPU, MXCSR) | ok |
| 64-bit setstate/getstate (GPR, segments, CR, DR, MSR, FPU) | ok |
| configure CPUID/TPR/XCR0 valid and invalid, #GP injection | ok |
| `VCPU_RUN`, `GPA_MAP`, `HVA_MAP` → `ENOSYS` | ok |
| child with 4 machines × 4 vCPUs exiting without destroying | ok: in the child `kpages 68` (4 VMXON + 16 vCPUs × 4 pages), after exit back to 4 |
| `hw.nvmm.*` counters after each step, final `kldunload` | back to initial values, clean unload |

## 11. Phase 4: guest memory (2026-11-25)

Done (commits `11caaa9`, `6405318`, `86e59a9`): faults like bhyve
(`pmap_emulate_accessed_dirty()` and then `vm_fault()` on the EPT vmspace),
`hva_map/unmap` and `gpa_map/unmap` ioctls open (only `vcpu_run` remains
`ENOSYS`), test ioctl `NVMM_IOC_DEBUG_GPA` only with `make -DNVMM_DEBUG`
(`hw.nvmm.debug` = 1), memory tests in `nvmmtest`.

On the test machine (i5-4440): debug build 3 rounds, normal build 1 round,
all OK, clean unload.

| Test | Result |
|---|---|
| `hva_map` errors (overlap, unaligned) and `gpa_map` errors (unmapped hva, beyond `max_ram`, unaligned, invalid prot) | ok |
| host writes → guest reads, also from the read-only alias | ok |
| guest writes → host reads | ok |
| never-touched page read by the guest: all zeroes | ok |
| write to the read-only alias and read of unmapped gpa → `EFAULT` | ok |
| after `gpa_unmap` the read fails, the alias stays valid | ok |
| double `hva_unmap` → `ENOENT` | ok |
| machine destroyed with memory mapped: the host keeps using it until `munmap` | ok |
| child exiting with 4 machines, 16 vCPUs and written memory | ok (`vmobjs 8` in the child, 0 after) |
| counters at the end of the round, normal build without the test ioctl | ok |

Not tested: A/D bit emulation (Haswell has them), EPT invalidations with a
running vCPU (phase 5).

## 12. Phase 5 (in progress)

### 5a: assembly, loop, HLT, I/O, EPT violation, interrupt, NMI (2026-11-25)

Commits `1edfa41`, `3f66521`, `6594a84`, `8ff5764`. First round: no panic,
but the guest did not start (exit 48, EPT violation, which I had put in 5b:
with pageable memory it is needed from the first instruction). Fixed.

On the test machine, real-mode micro-guest (`nvmmtest run`) and then full
`nvmmtest`, OK:

| Test | Result |
|---|---|
| `out 0x80,ax` twice, values 0x1234 and 0x1235, correct `npc` | ok |
| `sti; hlt` → HALTED exit | ok |
| interrupt 0x20 injected: handler `out 0x81,al` (0x55), `iret`, HALTED again | ok |
| 100000 HLT exits to userland | ok, 3.35 µs each (ioctl, entry/exit, FPU) |
| vCPU moved across all 4 CPUs (remote VMCLEAR, per-CPU host fields) | ok |
| counters and `kldunload` at the end of the test | ok |

### 5b: MMIO and EPT protocol with the vCPU running (2026-11-25)

No kernel changes; test `b90a290`. OK on the test machine:

| Test | Result |
|---|---|
| write to unmapped gpa 0x5000 → MEMORY exit, `prot` WRITE, RIP on the instruction | ok |
| guest tightly looping on gpa 0x3000 while another thread remaps it 1000 times onto pages with different contents | ok: every new value seen by the guest (about 1 ms per round, the test's wait step), no stale EPT translation left |

### 5c: CPUID, MSR, CR, XSETBV, MONITOR/MWAIT (2026-11-25)

Commits `68921a2`, `28434a5`, `f0fb381`. OK on the test machine:

| Test | Result |
|---|---|
| CPUID 0: host vendor, limited maximum leaf | ok (`GenuineIntel`, 0xD) |
| CPUID 0x40000000: signature `___ NVMM ___` | ok |
| CPUID 1: VMX hidden, hypervisor bit set, APIC ID = vCPU | ok |
| CPUID 6 configured with `exit`: CPUID exit, answer from userland | ok |
| RDMSR 0x1B (APIC base): RDMSR exit, answer from userland | ok |
| RDMSR PAT in the kernel: guest reset value | ok |
| CR0 write (CD/NW cleared) handled in the kernel | ok |

### 5d: FPU, debug registers, TSC (2026-11-25)

No kernel changes (switching was already in the 5a loop); tests `9215dca`,
`423e5f8` (the first round segfaulted in userland: my test asm kept a
pointer in R10, which the FreeBSD syscall may change). OK on the test
machine:

| Test | Result |
|---|---|
| host with XMM0/YMM1 (AVX) loaded around 1000 `VCPU_RUN`s while the guest uses XMM0 | ok: host registers intact in all rounds |
| guest XMM0 after 1000 exits with the host using SSE/AVX | ok: guest value preserved |
| guest TSC set to 1000 from userland | ok: ~11 million cycles after ~3.6 ms of execution |

### 5e: signals, `comm->stop`, preemption (2026-11-25)

No kernel changes; test `a3305a0`. Guest in an infinite loop (`jmp $`), OK
on the test machine:

| Test | Result |
|---|---|
| `SIGUSR1` to the vCPU thread | ok: in userland after 0.1 ms |
| `comm->stop` | ok: STOPPED exit after 0.6–0.7 ms, flag cleared by the kernel |
| 8 vCPUs in an infinite loop on 4 CPUs for 2 s | ok: each returns to userland ≥ 20 times; a host thread with `usleep(10 ms)` delayed by at most 5–39 ms |
| `SIGKILL` to a process with a vCPU in an infinite loop | ok: dead in 0.15 ms, everything freed |

**Phase 5 closed.** Full `vcpu_run` on the i5-4440: entry/exit,
HLT/I/O/EPT/MMIO, injected interrupts and NMI, CPUID with masks, MSR, CR,
XSETBV, FPU isolated from the host, guest TSC, EPT invalidations with the
vCPU running, signals, stop, preemption, kill. Booting a Linux kernel is
done in phase 7 with QEMU (decision P5-3).

## 13. Phase 6: libnvmm, nvmmctl, NetBSD tests (2026-11-25)

Done (commits `1bc965f`…`dd12324`): libnvmm, nvmmctl(8) and NetBSD's ATF
tests on FreeBSD, installed in the base-system paths (P6-1) with
`make && make install` from the repo root.

Differences from NetBSD found while testing on the machine:
- libnvmm opens `/dev/nvmm` `O_RDWR`: FreeBSD (`vm_mmap_cdev()`) refuses
  the shared writable mapping of the comm pages on a read-only descriptor,
  NetBSD allows it (`EACCES` from `nvmm_vcpu_create`);
- FreeBSD's `humanize_number()` does not accept a `NULL` suffix;
- FreeBSD has no `snprintb(3)`: a minimal version in nvmmctl;
- `install(1)` does not create `/usr/include/dev/nvmm` and
  `/usr/tests/lib/libnvmm`, which are not in the base mtree: the Makefiles
  create them;
- `kyua test`/`report` want the schema in `/usr/share/kyua/store`, which in
  pkgbase lives in `FreeBSD-tests` (not installed on the machine): the ATF
  tests run with `kyua debug`, which gives the same outcome without a
  database.

On the test machine (i5-4440):

| Test | Result |
|---|---|
| `nvmmctl identify` | ok: API 2, 128 machines, 256 vCPUs, 128G, vCPU conf `<CPUID,TPR>`, FPU `<x87,SSE,AVX>` |
| `nvmmctl list` | ok (empty) |
| `kyua debug t_io_assist:io_assist` (NetBSD) | **passed**: 12/12 (IN/OUT byte/word/dword, INS/OUTS with REP) |
| `kyua debug t_mem_assist:mem_assist` (NetBSD) | **passed**: MMIO emulator 64 and 16 bit (incl. disp16, XCHG) |
| counters and `kldunload` | ok |

## 14. Phase 7: QEMU (in progress, 2026-11-25)

QEMU 11.1.2 (the port's version) built on the test machine with the port's
patches plus `ports/emulators/qemu/files/patch-meson.build`: `-accel nvmm`
available, linked to `/usr/lib/libnvmm.so.0`. Test: `tools/guestboot/guestboot.sh`
(display-less boot, time until `login:` on the serial console).

### Bugs found with real guests

Alpine stopped at boot (CD not found, then `apk` integrity errors). Found
and fixed, in order:

| Commit | Bug | Effect |
|---|---|---|
| `f56162b` | TSC offset recomputed on every physical CPU change (NetBSD code): time spent outside the guest lost | guest TSC ~17% slow relative to HPET, wrong guest timeouts |
| `c3bd223` | TSC offset not fixed at vCPU creation | vCPUs out of phase (hours) with each other |
| `e19a84f` | setstate marked all XSAVE components valid; getstate returned stale x87/SSE areas (same code in NetBSD and DragonFly) | guest registers with old values after a QEMU setstate |
| `489d0a6` | **guest state saved with FXSAVE and restored with XRSTOR**: NetBSD's `fpu_area_save()` flag (32-bit format) read as "no XSAVE" | upper halves of AVX registers zeroed on every exit: decompression and hashes corrupted in the guest |

Ruled out with the `hw.nvmm.evt_*` counters (`0212170`): lost interrupts.
New targeted test: `nvmmtest avx` (256-bit YMM across 1000 exits, with and
without AVX in the host): before corrupted, now intact.

### Results

| Guest | NVMM | TCG |
|---|---|---|
| Alpine 3.24.4 virt, ISO, 2 vCPUs, up to login | **10 s** | 38 s |
| Alpine, extracted kernel, IDE or virtio CD, 1–2 vCPUs | 4 s | 35 s |

To do: FreeBSD as a guest (done, section 18), TSC warp between vCPUs
(~0.8 s, Linux tolerates it by switching to HPET), `emulators/qemu` port
for the FreedomNAS repo.

---

## 15. AMD SVM porting: plan (2026-11-26, decisions S1 A, S2 A, S3 A)

The port only covers Intel VMX: on an AMD processor `nvmm.ko` refuses to
load, so it is not ready to ship. This is the plan for the AMD backend,
`nvmm_x86_svm.c`, along the same path as VMX (decision **D1**: NetBSD code,
DragonFly's `os_*` layer).

### 15.1 What is already there

All the common code is done and tested on Intel, and serves AMD as-is:
frontend `nvmm.c`, `nvmm_freebsd.c` (device, guest memory, comm page, IPI,
S3), `nvmm_x86.c` (CPUID, MSR, state), libnvmm, nvmmctl, the tests, the two
QEMU patches. The `os_*` layer already has the allocations SVM needs:
`os_pa_zalloc` (VMCB, one page), `os_contigpa_zalloc` (IOPM, 3 contiguous
pages; MSRPM, 2 contiguous pages), `os_vmspace_pdirpa`. `nvmm.c` already
lists `nvmm_x86_svm` in `nvmm_impl_list`, currently excluded with
`#if !defined(__FreeBSD__)`.

DragonFly's SVM backend uses the same `os_*` layer (about 45 distinct
calls, all already implemented for VMX): it remains the reference for the
translation, as for VMX.

### 15.2 What changes compared with VMX

| | NetBSD | FreeBSD 15.1 |
|---|---|---|
| enabling SVM | `EFER.SVME` + `MSR_VM_HSAVE_PA` per CPU with `xc_broadcast` | same, with `smp_rendezvous` as for VMXON; one-page host save area per CPU (bhyve: `hsave[]`) |
| refusal if another hypervisor is present | — | `EFER.SVME` already set on a CPU → refusal, like **F2-2** with `CR4.VMXE`. The opposite case (vmm.ko after nvmm.ko) is already covered by **D3** |
| SVM disabled by the BIOS | `MSR_VM_CR.SVMDIS` → refusal | same (`MSR_VM_CR`, `VM_CR_SVMDIS` in `specialreg.h`) |
| guest space | `pmap_npt_transform` (patched pmap) | `pmap_pinit_type(pmap, PT_RVI, flags)`, like bhyve's `svm_npt_init`. A/D bits always exist in NPT tables: no `PMAP_EMULATE_AD_BITS` |
| guest TLB invalidation | `mach_htlb_gen` + `gtlb_want_flush` | in FreeBSD `PT_RVI` is a guest pmap like `PT_EPT` (`pmap_type_guest`): same `pm_active` + SMR + `pm_eptgen` protocol as `vmx_pmap_activate`. When the generation seen by this CPU is old: `tlb_ctrl` = flush of the ASID (or of everything, without FlushByAsid) instead of `INVEPT` |
| ASID | global bitmap, one ASID per vCPU, one shared when they run out | see **S2** |
| host state | `VMSAVE`/`VMLOAD` + manually saved MSRs | same; no PTI on AMD (FreeBSD enables it only where needed) |

### 15.3 Fixes from the Intel port to redo in SVM

Some bugs found on Intel were in the VMX file and so must be redone (or
verified) in the SVM file; the others were in `nvmm_x86.c` and already
apply:

| Commit | Bug | Where |
|---|---|---|
| ce7bf09 | RESET MXCSR at 0 | `nvmm_x86.c`: already applies |
| 68921a2 | CPUID feature names | `nvmm_x86.c`: already applies |
| 489d0a6 | guest FPU saved with FXSAVE: upper half of YMM lost | VMX → **to redo** (NetBSD's `fpu_area_save(…, bool)` means "32-bit format") |
| e19a84f | stale `XSTATE_BV` in setstate/getstate | VMX → **to redo** |
| f56162b, c3bd223 | fixed TSC offset, initial TSC at creation | VMX → **to redo** with `vmcb->ctrl.tsc_offset` |
| 0212170 | `hw.nvmm.evt_*` counters | VMX → to add |

### 15.4 Phases

As for Intel: each phase is tested on real hardware before the next (no
nested VMs). AMD machine: the ASUS M241DA all-in-one (Ryzen 7 3700U, Zen+,
family 17h) with FreeBSD 15.1, connected to the `fnas_lan1` port of the test
machine (bridge `fnas_bridge1`).

| Phase | Content | Test |
|---|---|---|
| A1 | `svm_ident` (AMD, SVM, revision 1, NP, NRIPS, `VM_CR.SVMDIS`), `svm_init`/`svm_fini`: EFER.SVME + HSAVE per CPU, refusal with EFER.SVME already set, S3 as **F2-3**, `nvmm_x86_svm` in the list and in the Makefile | §8 as for Intel: load/unload 100 times, refusals, `nvmmctl identify` |
| A2 | machines and vCPUs: VMCB, IOPM, MSRPM, ASID (**S2**), `svm_vcpu_init`, setstate/getstate with the fixes from 15.3 | `nvmmtest` (machines, vCPUs, state) |
| A3 | guest memory on `PT_RVI` pmap, NPF exit → `vm_fault`, `pm_eptgen` protocol with per-ASID flush | `nvmmtest` memory, `NVMM_IOC_DEBUG_GPA` |
| A4 | `nvmm_x86_svmfunc.S`, `vcpu_run` loop (GIF, interrupts, NMI), I/O, MMIO, HLT, CPUID, MSR, CR, XSETBV, FPU, debug register, TSC exits, signals and `comm->stop` | `nvmmtest` micro-guests (5a–5e), `nvmmtest avx` |
| A5 | libnvmm and NetBSD ATF tests | `kyua debug` as in phase 6 |
| A6 | QEMU with real guests | Alpine and Devuan with UEFI from FreedomNAS's VM module |
| A7 | package: the same `freedomnas-nvmm` with both backends, tag v0.2.0, `distinfo` | installation from the `dev` repo on the ASUS and on the i5 |

**Progress.** The `nvmm_x86_svm.c` file is fully translated (the module only
compiles complete), tests follow the phases. 2026-11-26, ASUS M241DA,
FreeBSD 15.1-p7: **A1 passed**. `nvmm: attached, using backend x86-svm`;
`nvmmctl identify` gives 128 machines, 256 vCPUs, conf `CPUID`, FPU
x87/SSE/AVX; `hw.nvmm.kpages` = 8 (the host save areas); 100
`kldload`/`kldunload` cycles without errors, `/dev/nvmm` disappears on
unload. Still to test for A1: the refusals (vmm.ko loaded, SVM disabled by
the BIOS) and S3. **A2 passed**: `nvmmtest base` (new mode: machines,
vCPUs, state, configuration, memory, exit without destroy, no guests run)
OK; two tests corrected, valid for Intel too: the TSC read can be ahead of
the one written (fixed offset, f56162b) and the TPR configuration, which SVM
does not have (as in NetBSD), must give EINVAL when the capability does not
declare it. **A3 passed** with the `-DNVMM_DEBUG` module: host↔guest data
through the `PT_RVI` pmap. **A4 passed**: `nvmmtest run` OK three times in a
row (100000 HLT exits at 3.11 µs, 8 CPUs in turn; 1000 remaps seen by the
running guest, `pm_eptgen` protocol with per-ASID flush; CPUID AuthenticAMD
leaf 0xd; FPU/TSC; YMM intact after 1000 exits; signals, stop, preemption,
kill). The first run had found a defect in the test, not in the backend: the
guest can read 0x3000 between `gpa_unmap` and `gpa_map`, and the resulting
MEMORY exit is correct; now it retries and counts ("while unmapped"). **A5
passed**: the programs of NetBSD's ATF tests, run by hand from the build
folder, `h_io_assist` 12/12 and `h_mem_assist` 23/23 (64 and 16 bit; on AMD
the MMIO emulator uses the instruction bytes provided by the decode
assists). **A6 passed with Alpine** 3.24.4 (QEMU 11.1.2 from the FreedomNAS
repo, UEFI, 4 vCPUs, `-cpu host`): login in 11 s, network, `apk update`/`apk
add gcc musl-dev xz` and `apk audit` clean, AVX2 in 4 parallel processes,
3×200 MB xz with identical sha256, clocksource `tsc`, no oops. Two defects
found and fixed, both also in the Intel backend (to re-verify on the i5):

- CPUID 0xD.1 EBX = 0 with XSAVEC visible (as in NetBSD): Linux finds an
  inconsistent XSAVE area, turns XSAVE off and panics in `fpstate_reset`.
  There is now the compacted size for the guest's XCR0. The i5-4440 has no
  XSAVEC, which is why it was not visible on Intel.
- TSC out of phase by ~8 s between vCPUs: QEMU resets the APs at INIT and
  writes TSC = 0; OVMF had already run them, so it was not a rewrite of the
  value read and the APs' TSC restarted from 0. Now every machine has a base
  offset taken at creation, vCPUs start from it and a write of the RESET
  value brings them back there (like `kvm_synchronize_tsc`).

Then **Devuan Excalibur 6.1.1** minimal-live (Linux 6.12, UEFI with the ISO
kernel passed to OVMF, 4 vCPUs): `apt-get update`/`install gcc libc6-dev
xz-utils`, AVX2 ×4, 3×200 MB xz with identical sha256, clocksource `tsc`, no
warp or oops. **A6 passed.**

2026-11-26, after A6:

- **A1 refusals passed** on the ASUS, both orders: with `vmm.ko` loaded,
  `kldload nvmm.ko` is refused; with `nvmm.ko` loaded, `kldload vmm` is
  refused. In both cases the kernel already stops the second module
  ("interface vmm.1 already present"), thanks to nvmm's
  `MODULE_VERSION(vmm, 1)` (decision D3), before nvmm's own check. SVM
  disabled by the BIOS is not tested yet; S3 is still to test.
- **VMX re-tested on the i5** with the same module (both backends, the
  XSAVEC and TSC fixes): the Alpine workload of A6 under QEMU + NVMM,
  login in 11 s, XSAVE in the "standard" format (Haswell has no XSAVEC),
  clocksource `tsc` with no warp, `apk` clean, AVX2 ×4 identical, sha256
  identical (the run was stopped by hand during the last xz round).
  Sarah's `alpine` VM was restarted on the new module.

A7 remains (package with both backends), then S3 on the ASUS.

### 15.5 Risks

1. **Stale guest TLBs.** If the per-ASID flush is missing after a
   `pm_eptgen` change, the guest reads pages already returned to the host:
   host memory corruption. It is the same risk as EPT; the A3 tests (5b on
   Intel) cover it.
2. **GIF and NMI.** With GIF off the host receives neither interrupts nor
   NMIs: a mistake in the `clgi`/`stgi` order silently hangs the CPU.
3. **Host MSRs.** `VMSAVE`/`VMLOAD` cover FS/GS/KernelGS,
   STAR/LSTAR/CSTAR/SFMASK, TR, LDTR; `TSC_AUX`, `PAT` (the guest has its
   own `g_pat` with NPT) and `SPEC_CTRL` must be checked one by one against
   FreeBSD.
4. **NetBSD/DragonFly divergences in the SVM file**, as in §2 point 11: to
   be compared before A2.
5. **Only one AMD machine.** Zen+ has FlushByAsid and DecodeAssist: the
   paths without them (older CPUs) remain untested; we will say so in the
   documentation.

### 15.6 Decisions to take

- **S1. Base of the file.**
  A) NetBSD `nvmm_x86_svm.c` translated with the `os_*` layer, like VMX
  (recommended: same base and same fixes as the other backend);
  B) DragonFly's file, already written with `os_*` (less translation, but a
  different base from VMX and less up to date than NetBSD).
- **S2. ASID.**
  A) NetBSD's: one fixed ASID per vCPU from a global bitmap, one shared when
  they run out, plus the per-CPU `pm_eptgen` check that requests the ASID
  flush (recommended: touches less NetBSD code; Zen has 32768 ASIDs);
  B) bhyve's: per-CPU ASIDs with generations, reassigned on every CPU change
  (no limit, but another piece of logic to write and test).
- **S3. Order.**
  A) phases A1–A7 as above, one at a time with a test on the ASUS
  (recommended);
  B) A1–A4 in a row and test only with micro-guests at the end (faster, but
  a panic in A4 is harder to trace back to its cause).

## 16. PCI passthrough: feasibility study (2026-11-30)

Question: can a QEMU guest on NVMM own a real PCI device (USB controller,
sound card, network card, later a GPU) on FreeBSD, the way bhyve does with
`ppt` and KVM does with VFIO? This section is a reading of the FreeBSD 15.1
sources in `refs/freebsd` and of our port; nothing was built or loaded.

### 16.1 Verdict

Feasible. The hardest kernel part (driving the IOMMU) already exists in
FreeBSD, inside bhyve's `vmm.ko`, as BSD-licensed code with very few ties to
the rest of bhyve, and our guest memory model is the same as bhyve's. The
largest new piece is in QEMU, not in the kernel. A GPU is a separate, much
riskier goal (see 16.6).

### 16.2 What bhyve has, and how tied it is to bhyve

| File (sys/amd64/vmm) | Lines | Job | Ties to bhyve |
|---|---|---|---|
| `io/iommu.c` | 363 | backend switch, host domain, domains, mappings | `vmm_is_intel()`, `vmm_is_svm()`, `vmm_mem_maxaddr()`, sysctl names |
| `intel/vtd.c` | 779 | Intel VT-d (DMAR) driver | none beyond `iommu.h` |
| `amd/amdvi_hw.c`, `amdviiommu.c`, `ivrs_drv.c` | ~2300 | AMD-Vi driver, IVRS parsing | sysctl names |
| `io/ppt.c` | 857 | claims `pptdevs`, BAR mapping, MSI/MSI-X handlers | `struct vm`, `vm_map_mmio()`, `vm_iommu_domain()`, `lapic_intr_msi()` |
| `vmm.c` `vm_iommu_map/unmap`, `vm_assign_pptdev` | ~130 | IOMMU domain per VM, gpa → hpa for wired memory | `struct vm` memsegs |
| `vmm_mem_machdep.c` `vmm_mmio_alloc` | ~60 | BAR pages into the guest vmspace (OBJT_SG, uncacheable) | none: takes a `struct vmspace` |

bhyve's own IOMMU drivers are used instead of the kernel's busdma DMAR
(`hw.dmar.enable` must stay off). Since `nvmm.ko` already refuses to load
next to `vmm.ko`, the two can never fight over the IOMMU units.

### 16.3 Why our port fits

- Guest memory is a `struct vmspace` with an EPT/RVI pmap
  (`os_vmspace_create`), exactly like bhyve. `pmap_extract()` on it gives
  the host page of a guest page, which is what `vm_iommu_map` needs.
- `nvmm_gpa_map` maps the machine's VM object with
  `os_vmobj_map_user(..., false /* !wired */, ...)`: wiring for DMA is the
  same call with `true` once a device is assigned (and a `vm_map_wire` of
  what is already mapped at assignment time).
- `vmm_mmio_alloc` works on any vmspace: it can be called on `mach->vm` for
  the BARs unchanged.
- FreeBSD 15.1 exports `eventfd_get()`/`eventfd_signal()` to the kernel
  (`sys/eventfd.h`), so a device interrupt can wake QEMU through an eventfd,
  which QEMU's `EventNotifier` already uses on FreeBSD.

### 16.4 What has to be written

Kernel (`nvmm.ko`, FreeBSD-specific files):

1. Import `iommu.c`, `vtd.c` and the AMD-Vi files, renamed under
   `hw.nvmm.iommu`; replace the three `vmm_*` helpers.
2. Import `ppt.c`, with `struct nvmm_machine` instead of `struct vm`;
   claim devices with the same `pptdevs` loader tunable bhyve uses.
3. Per machine: an IOMMU domain created at the first assignment; wire guest
   memory; keep the domain in sync in `nvmm_gpa_map`/`nvmm_gpa_unmap`
   (QEMU remaps often: PAM, SMRAM, ROM and emulated BARs), which bhyve does
   not need because its map is fixed.
4. Interrupts: NVMM has no in-kernel LAPIC, QEMU emulates it. The MSI/MSI-X
   handler of an assigned device signals an eventfd per vector; QEMU then
   delivers the MSI through its own APIC (`nvmm_vcpu_inject`). One extra
   hop through user space compared with bhyve: fine for USB, sound, NICs.
5. New ioctls (assign/unassign device, map/unmap BAR, set MSI and MSI-X
   vector → eventfd) and their `libnvmm` wrappers.

QEMU:

6. A new device, e.g. `nvmm-pci-passthru`, that reads and writes the real
   config space through `/dev/pci` (`PCIOCREAD`/`PCIOCWRITE`), emulates the
   parts the guest must not touch (BARs, MSI/MSI-X capabilities, the MSI-X
   table), maps BARs through the new ioctl, and wires the eventfds to its
   MSI vectors. Models: bhyve's `usr.sbin/bhyve/pci_passthru.c` (same
   job, same `/dev/pci` interface) and QEMU's own `hw/xen/xen_pt*.c`, a
   passthrough device that is not VFIO.

### 16.5 Size and order

Rough size, from the files above: kernel ~4000 imported lines (mostly
unchanged) plus ~800 new; QEMU device ~1500–2500 new lines. Comparable to
the SVM port for the kernel, plus the QEMU device on top.

1. P1: IOMMU drivers in `nvmm.ko`, host domain only, device claim through
   `pptdevs`; boot with a claimed USB controller, no guest yet.
2. P2: domain per machine, wired memory, gpa sync; a test in `nvmmtest`
   that checks the IOMMU mappings against the guest's pages.
3. P3: BAR mapping and config space in QEMU; a guest sees the device.
4. P4: MSI/MSI-X through eventfds; a guest uses a whole USB controller
   (keyboard, USB sound card, disk).
5. P5: a PCI NIC or sound card; then AMD-Vi on the ASUS.
6. Later, separately: GPU.

### 16.6 Risks

- GPUs: option ROM, function level reset that some cards lack, vendor
  drivers that detect a VM. Hard on bhyve and on KVM too; no promise.
- INTx (legacy interrupts): bhyve's ppt.c takes a device without MSI as
  one shared legacy vector and delivers it like an MSI, so it comes for
  free with P4; level-triggered sharing makes it the least reliable path.
- Every page of a guest with a device is wired: no overcommit, as on bhyve
  and VFIO.
- RMRR regions (USB and graphics on Intel boards) must stay identity mapped;
  `vtd.c` handles them for the host domain, to check for guest domains.
- Upstream: NetBSD has, as far as we know, no VT-d driver of its own, so
  what can be proposed there is the ioctl API and the QEMU device, with the
  kernel side per operating system. On FreeBSD NVMM is not in base: the
  natural home is this port.

### 16.7 Hardware

- i5-4440 test box (Intel DH87RL): ACPI DMAR table present, two DRHD units
  and interrupt remapping (checked under Linux, 2026-11-30). VT-d is usable.
- ASUS AIO (Ryzen 7 3700U): IVRS table present, one IVHD, the IOMMU is
  `pci0:0:0:2` (Raven IOMMU, no driver in the stock kernel). Checked
  2026-11-30.

### 16.8 P1: IOMMU drivers and device claim (2026-11-30)

What went in:

- `sys/dev/nvmm/x86/iommu/`: `iommu.c`, `iommu.h`, `vtd.c`, `amdvi_hw.c`,
  `amdviiommu.c`, `ivrs_drv.c`, `amdvi_priv.h`, `ppt.c`, `ppt.h`, copied
  from FreeBSD releng/15.1 (`bb03631`, `sys/amd64/vmm`). Changes kept small
  so that upstream fixes can be merged: sysctls and tunables under
  `hw.nvmm` (`hw.nvmm.iommu.*`, `hw.nvmm.amdvi.*`, `hw.nvmm.ppt.devices`),
  `struct vm` replaced by `struct nvmm_machine`, and the calls into vmm.ko
  replaced by `nvmm_pt_*`. `ivhd_if.m` is built from SYSDIR, like vmm.ko.
- `nvmm_pt.c`/`nvmm_pt.h`: the glue. CPU vendor, `Maxmem`, the `pptdevs`
  tunables (same names as bhyve, so an existing `loader.conf` line works),
  BAR mapping into the machine's vmspace (bhyve's `vmm_mmio_alloc`), and
  stubs for P2 (domain teardown on unassign) and P4 (MSI delivery).
- `struct nvmm_machine` has an `iommu` field on FreeBSD (unused until P2).
- The nvmm module is now `SI_ORDER_FIRST` in `SI_SUB_DRIVERS`, and `ppt`
  claims nothing until nvmm loaded (`nvmm_pt_ready`). Unload runs
  `iommu_cleanup()`.
- Debug build: `NVMM_IOC_DEBUG_IOMMU` brings the IOMMU up as the first
  assignment will; `nvmmtest iommu` runs it twice.

Decisions taken without asking (cheap to change):

- I1. The IOMMU comes up at the first assignment, as in bhyve, never at
  load: a host that does not use passthrough never runs with DMA
  remapping. AMD-Vi also needs `hw.nvmm.amdvi.enable=1`, as in bhyve.
- I2. To claim a device that has a host driver, nvmm.ko must be loaded by
  the loader (`nvmm_load="YES"`), not by `kld_list`: newbus only offers
  unattached devices to a driver that arrives later. The VM module will
  have to write that when passthrough is configured.

Bug found (also in bhyve, by reading): a kld unloads its modules in the
reverse order they loaded (`kern_module.c`), so the `ivhd` driver detached
first and freed the AMD-Vi command and event buffers while the IOMMU was
still on; the nvmm module then wrote through the detached softcs in
`amdvi_disable()`. The ASUS reset on `kldunload` with no dump (no swap).
Fix: `ivhd_detach()` calls `iommu_cleanup()` first, and `iommu_cleanup()`
leaves `ops`/`iommu_avail` cleared so that a second call does nothing.
bhyve's vmm.ko has the same order (vmm at `SI_SUB_SMP + 1`, the drivers at
`SI_SUB_DRIVERS`): to report upstream once reproduced with vmm.ko.

Results on the ASUS (AMD-Vi, debug module):

| Test | Result |
|---|---|
| build, normal and `-DNVMM_DEBUG`, `-Werror`; every undefined symbol in the 15.1-p7 kernel; imported symbols local to the module | ok |
| runtime load, `nvmmtest iommu`: initialized 0 → 1, twice | ok |
| host after bring-up: NVMe read 1.5 GB/s, write + fsync, network, `dev.ivhd.0` event log empty | ok |
| `kldunload` with the IOMMU on, before the fix | host reset |
| `kldunload` with the IOMMU on, after the fix: ivhd and amdviiommu detach, packaged module loads again | ok |
| boot with `pptdevs="1/0/0"`, `nvmm_load`: Wi-Fi card `iwm0` becomes `ppt0`, `hw.nvmm.ppt.devices` 1 | ok |
| bring-up with `ppt0` outside the host domain, then the full `nvmmtest` | ok |

Intel VT-d (`vtd.c`) is built but not run yet: the i5 box runs Debian now.
Next: P2, a domain per machine with its memory wired and kept in sync with
`nvmm_gpa_map`/`nvmm_gpa_unmap`.

### 16.9 P2: a domain per machine, wired memory, gpa sync (2026-11-30)

What went in:

- ABI (FreeBSD extension, `nvmm_ioctl.h`): `NVMM_IOC_ASSIGN_DEVICE` and
  `NVMM_IOC_UNASSIGN_DEVICE` (`'N'` 40 and 41, `{machid, bus, slot,
  func}`, PCI segment 0 like bhyve). The first device creates the machine's
  IOMMU domain (up to `gpa_end`), wires every guest RAM entry of its
  vmspace and maps each page to the host page `pmap_extract()` gives on the
  guest's EPT/NPT pmap; the last device, `NVMM_IOC_MACHINE_DESTROY` and the
  owner's exit (`nvmm_kill_machines`) give the devices back (ppt resets
  them) and remove the domain.
- `nvmm_gpa_map`/`nvmm_gpa_unmap`: with a domain, the range leaves the
  domain before the vmspace changes (a fixed mapping replaces what was
  there, and the IOMMU must stop pointing at those pages before they can be
  freed), and a new mapping enters it afterwards; a failed map puts the old
  range back. A global sx (`nvmm_pt_sx`, after the machine lock) orders all
  of it.
- `iommu_ops.lookup` (new op, `vtd.c` and `amdvi_hw.c`): read-only walk of
  a domain. Used to remove only pages that are mapped: `amdvi_set_pt()`
  with an empty directory entry follows it to physical page 0.
- `hw.nvmm.pt.domains`, `hw.nvmm.pt.pages`.
- Debug build: `NVMM_IOC_DEBUG_PT` (`'N'` 102) returns a guest page as the
  guest sees it and as the domain does; `nvmmtest pt bus/slot/func`.

Decisions taken without asking:

- I3. Assigning needs `PRIV_DRIVER` (root): a device in a guest is more
  than access to `/dev/nvmm` gives.
- I4. Guest RAM is wired as `VM_MAP_WIRE_SYSTEM`, not counted against
  `vm.max_user_wired`: a passthrough guest is wired as a whole, as with
  bhyve and VFIO.
- I5. The IOMMU maps guest RAM read-write, read-only guest mappings
  included, as bhyve does.

Results on the ASUS (AMD-Vi, `ppt0` = the Wi-Fi card, debug module loaded
by the loader):

| Test | Result |
|---|---|
| no domain before the first device | ok |
| assign: domain +1, 12 pages; every page of the rw and ro ranges at the guest's host page; a hole unmapped | ok |
| host writes through the hva: pages do not move | ok |
| the device to a second machine, or twice: `EBUSY` | ok |
| gpa_unmap: pages leave; gpa_map: pages enter; fixed gpa_map over two pages: they point at the new pages | ok |
| unassign: domain and pages back to 0; again: error | ok |
| destroy with a device; owner exits with a device (child): domain and pages back to 0, device free again | ok |
| a device ppt did not claim: `ENOENT` | ok |
| AMD-Vi event log empty; full `nvmmtest` | ok |
| 50 runs: wired pages +36 (idle noise +19 in 30 s), `nvmm_pt` malloc 0 in use | no leak |

The host domain's identity page tables take about 26 MB on the ASUS (4 KB
pages over all of RAM, `vmstat -m` amdvi), once, when the IOMMU comes up.

Next: P3, the QEMU device: config space through `/dev/pci`, BARs mapped
with a new ioctl over `nvmm_pt_map_mmio`, the MSI-X table trapped.

### 16.10 P3: the QEMU device and the BARs (2026-11-30)

What went in:

- Kernel: `NVMM_IOC_MAP_BAR`/`NVMM_IOC_UNMAP_BAR` (`'N'` 42/43,
  `{machid, bus, slot, func, gpa, hpa, size}`) over ppt's
  `ppt_map_mmio`/`ppt_unmap_mmio`: a memory BAR of an assigned device in
  the guest (OBJT_SG, uncacheable), page-aligned and inside the BAR.
- On FreeBSD the machine's vmspace now ends at `VM_MAXUSER_ADDRESS_LA48`,
  as bhyve's, instead of `gpa_end` (128 GB): OVMF puts 64-bit BARs above
  the RAM, at `0x380000000000` with the ASUS's 48 address bits. RAM stays
  below `gpa_end`; the memory exit path faults beyond it only for machines
  with an assigned device.
- `libnvmm`: `nvmm_assign_device`, `nvmm_unassign_device`, `nvmm_map_bar`,
  `nvmm_unmap_bar` (FreeBSD only, in `nvmm.h`).
- QEMU (`qemu/nvmm-pt.c`, `qemu/nvmm-pt.h`, added to a patched 11.1.2 tree
  by `qemu/apply.sh`): `-device nvmm-pci-passthru,host=BB:DD.F` (hex, as
  vfio-pci). It assigns the device at realize; the config header is QEMU's
  (BARs, command, ROM hidden), the command register's I/O, memory and bus
  master bits are also written to the device, every other config byte is
  the device's through `/dev/pci` (`PCIOCREAD`/`PCIOCWRITE`); MSI and
  MSI-X are taken out of the capability list until P4. BARs are QEMU I/O
  regions forwarded with `PCIOCBARIO` (slow path); after each config write
  a page-aligned memory BAR is mapped by nvmm where the guest put it (fast
  path), and moved or removed with it. An address nvmm refuses is not
  retried.

Results on the ASUS (Alpine virt guest, OVMF, `host=01:00.0` = the Wi-Fi
card claimed by ppt):

| Test | Result |
|---|---|
| `nvmmtest pt`: BAR outside the device refused, over guest RAM refused, map/unmap/again, high address `0x380000000000` | ok |
| guest sees `8086:24fd` class `0x028000` at `00:06.0`, BAR 0 64-bit 8 KB | ok |
| first try: BAR at `0x380000000000` refused (`gpa_end`), slow path still worked; fixed as above | fixed |
| guest maps BAR 0 (`resource0`) and reads `CSR_HW_REV` = `0x230`, 5 of 5, the value the host's iwm driver printed before the card was claimed; no slow-path warning, so through nvmm's mapping | ok |
| QEMU exits 0; `hw.nvmm.pt` domains and pages 0; AMD-Vi event log empty | ok |

Build used for the test: QEMU 11.1.2 from FreeBSD's distcache (SHA256 as
in the port's distinfo), the port's patches, `apply.sh`, x86_64-softmmu
only, linked with the new libnvmm through an rpath; the packaged QEMU and
libnvmm on the ASUS are untouched. Packaging (the port's `files/` and the
freedomnas-nvmm release) waits for P4.

Next: P4, interrupts: MSI and MSI-X emulated in QEMU (`msi_init`,
`msix_init` over the device's table), the host vectors set up with
`ppt_setup_msi`/`ppt_setup_msix` and delivered through eventfds that QEMU
turns into guest MSIs.

### 16.11 P4: interrupts (2026-11-30)

What went in:

- Kernel: `NVMM_IOC_SETUP_MSI` (`'N'` 44, all vectors at once, up to 32,
  count 0 turns MSI off), `NVMM_IOC_SETUP_MSIX` (45, one table entry,
  masked or not) and `NVMM_IOC_DISABLE_MSIX` (46). QEMU passes an eventfd
  per vector; nvmm takes a reference (`fget` + `eventfd_get`), ppt keeps
  it in the vector's `pptintr_arg`, and the host interrupt handler calls
  `eventfd_signal()`. The handler is now an ithread handler, not bhyve's
  filter, because `eventfd_signal()` takes a sleep mutex. A device without
  MSI is refused (`EOPNOTSUPP`): no legacy INTx yet, a level-triggered line
  needs masking until the guest's EOI.
- `libnvmm`: `nvmm_setup_msi`, `nvmm_setup_msix`, `nvmm_disable_msix`.
- QEMU: MSI and MSI-X are emulated where the device has them, with its
  sizes (`msi_init`, `msix_init` over the device's table and PBA BARs); the
  guest never writes the device's own capabilities or table. The pages of
  the MSI-X table and PBA stay trapped (QEMU emulates the table, the rest of
  those pages goes through `PCIOCBARIO`); the rest of the BAR is mapped by
  nvmm, in at most two pieces. MSI: when the guest enables it or changes the
  vector count, nvmm sets the vectors up. MSI-X: QEMU's vector notifiers
  call nvmm for each vector the guest unmasks or masks. Each eventfd is a
  main-loop handler that calls `msi_notify`/`msix_notify`. Reset and exit
  take the host vectors down. The interrupt pin reads 0. `x-debug=on`
  reports the set-up and the first interrupt of each vector.

Bug found on the way: QEMU's `msix_notify()` drops vectors that the device
never declared with `msix_vector_use()`; the host interrupts reached QEMU
and went nowhere. All vectors are now declared at realize, as vfio-pci
does.

Results on the ASUS (AMD-Vi), `-device nvmm-pci-passthru,host=04:00.3`:
xhci0, the AMD Raven USB 3.1 controller (MSI-X 8 vectors, table and PBA in
the last two pages of its 1 MB BAR 0), with nothing of the host on it, and
an 8 GB USB stick in one of its ports; Alpine virt guest, OVMF:

| Test | Result |
|---|---|
| guest `xhci_hcd` binds, MSI-X on vector 0 (`0xfee00000`, data `0x23`), USB 2 and 3 root hubs | ok |
| before the `msix_vector_use` fix: host `ppt1` 2 interrupts, guest 0, Enable Slot aborted | fixed |
| stick enumerated in the guest (0718:0710 TF10, serial as on the host), `sda` with its two partitions | ok |
| first 64 MB read in the guest: SHA-256 `7d1093df…04b6`, the same as read on the host before the run | ok |
| interrupts: host `ppt1` 2791, guest `xhci_hcd` 2789 | ok |
| QEMU exits 0; `hw.nvmm.pt` domains and pages 0, no machines; AMD-Vi event log empty | ok |

PCI passthrough works end to end on AMD: IOMMU domain, BARs, config
space, MSI-X and DMA. Still open:

- Packaging: the port's `files/` (copy `nvmm-pt.[ch]`, the meson and
  `nvmm-all.c` changes), a freedomnas-nvmm release with the new ABI.
- Intel VT-d on the i5 box (built, never run): done, 16.13.
- MSI only (no MSI-X) device, and a PCIe device on q35: done, 16.12 and
  16.13.
- Legacy INTx: done, 16.15.
- The ivhd unload bug (16.8): reproduce with bhyve's vmm.ko and report.
- FreedomNAS VM module: choose a device, write `pptdevs` and `nvmm_load`
  to `loader.conf`.

### 16.12 q35 and PCIe (2026-11-30)

The device declares both PCI interfaces and is sized as PCI Express before
realize, like vfio-pci; realize keeps it express only behind a port of an
express bus (q35 with `pcie-root-port`) and for a device with a PCIe
capability. On the root bus or on pc it is a conventional device that
keeps its PCIe capability. The extended config space reads 0 (no extended
capabilities: AER and the like stay hidden).

Same xhci0 test on the ASUS, three topologies:

| Machine | Guest address | Config | Stick, first 64 MB |
|---|---|---|---|
| pc | `00:06.0` | 256 bytes | `7d1093df…04b6` ok |
| q35, root bus | `00:06.0` | 256 bytes | `7d1093df…04b6` ok |
| q35, `pcie-root-port` | `01:00.0` | 4096 bytes, link 8 GT/s | `7d1093df…04b6` ok |

MSI-X interrupts in all three, no AER or other errors in the guest, QEMU
exits 0, `hw.nvmm.pt` back to 0, AMD-Vi event log empty.

### 16.13 Intel VT-d (2026-12-01)

Box .200 (i5-4440, H81): packaged `freedomnas-nvmm` 0.3.0 and
`qemu-nox11` 11.1.2_3, `nvmm_load="YES"` and `pptdevs="0/25/0"` in
`loader.conf`. The onboard Intel I217-V (8086:153b) is a PCH device with
power management, MSI (one vector, 64 bit) and Advanced Features: no
MSI-X, no PCIe capability. Alpine virt 3.24 guest with `e1000e`; the
cable leads to a machine that is off (link at 100 Mb/s, nobody answers
ARP).

| Machine | Guest address | Config | Result |
|---|---|---|---|
| pc | `00:06.0` | 256 bytes | driver up, MAC from the EEPROM, link up |
| q35, `pcie-root-port` | `01:00.0` | 256 bytes (conventional endpoint, as on the host) | same |

MSI in both: QEMU reports one vector and the first interrupt; host
`ppt0` 28 and guest `eth1` 27 per run. No DMAR faults, QEMU exits 0,
`hw.nvmm.pt` domains and pages back to 0.

Taking a card that a FreedomNAS bridge uses breaks that bridge on
FreeBSD: `ifconfig_<bridge>="inet … addm a addm b"` stops at the missing
port and the address is never set. The card has to leave the bridge first
(the VM module's passthrough tab has to do it).

### 16.14 PCIe extended capabilities (2027-01-01)

`nvmm_pci_ext_caps()` in `qemu/nvmm-pt.c`: behind an express port the guest
now reads and writes the device's extended capabilities. Their headers are
QEMU's, so the chain can skip the hidden ones: SR-IOV, ARI and Resizable
BAR. On pc and on the root bus the config space stays 256 bytes.

Test box: Acer Aspire M3985, i5-3330 (Ivy Bridge), FreeBSD 15.2 with the
`freedomnas-nvmm` 0.3.0 package built for 15.1. Card: JMicron JMB585
(197b:0585, MSI, no MSI-X), `pptdevs="3/0/0"`, with a SATA disk on it.
Alpine virt 3.24 guest, UEFI.

| Test | q35, `pcie-root-port` | pc |
|---|---|---|
| config space | 4096 bytes | 256 bytes |
| extended capabilities | AER, serial number, power budgeting, LTR, secondary PCIe, L1 PM substates, at the host's offsets | none, as expected |
| first 64 MB of the disk, SHA-256 | `aa207839...6839`, as on the host | same |
| MSI interrupts in the guest | 210 | 206 |

QEMU exits 0, `hw.nvmm.pt` back to 0, no AER or ATA errors in the guest, no
DMAR faults. None of the three hidden capabilities is on this card: hiding
them is not tested.

The same module on 15.2 without the card: Alpine to login in 10 s with
SeaBIOS and in 11.5 s with OVMF, packaged and new QEMU.

Found on the way: the first run used SeaBIOS without a boot order, and the
guest stopped with VM exit 9 (task switch), which the VMX backend did not
handle (section 17). SeaBIOS had booted the 32-bit Windows 7 on the card's
disk; with the boot order fixed to the CD it does not happen. A guest with a passed-through disk
controller needs an explicit boot order.

### 16.15 Legacy INTx (2027-01-01)

For a device without MSI, or a guest that does not use it. The line is
level-triggered: it stays up until the guest has served the device, and the
host must not see it meanwhile.

- Module: `NVMM_IOC_SETUP_INTX` (`'N'` 47, an eventfd, -1 to turn it off) and
  `NVMM_IOC_UNMASK_INTX` (48). `pptintx_filter()` looks at the interrupt bit of
  the status register (the host's line can be shared), sets the disable bit of
  the command register and leaves the eventfd to the ithread. Only the high
  byte of the command register is written: QEMU writes the low one. A device
  whose disable bit does not work (before PCI 2.3) is refused with
  `EOPNOTSUPP`. INTx excludes MSI and MSI-X. bhyve delivers the legacy line as
  if it were an MSI, without masking it.
- QEMU: the guest sees the device's interrupt pin. The line is on while MSI and
  MSI-X are off. An interrupt raises the guest's line; at the guest's EOI the
  line goes down and the device is unmasked, so it interrupts again if it still
  has something. This is KVM's resample, with the interrupt controllers in
  userland: three small patches add a notifier to `i8259.c` and `ioapic.c`.
- The notifier also fires when the guest opens a level-triggered line. QEMU's
  I/O APIC ignores a line raised while its entry is still masked and
  edge-triggered, as at reset: a device that interrupted under SeaBIOS left its
  line up for good and the guest never got an interrupt.

Tests on the i5-3330 (FreeBSD 15.2), Alpine virt 3.24 guest, two devices:
`ehci0` of the chipset (8086:1e2d, no MSI at all) with a USB stick, and the
JMB585 of 16.14 with `pci=nomsi`. SHA-256 of the first 64 MB of the disk, equal
to the host's in every run:

| Device | Machine | Interrupt controller | Result |
|---|---|---|---|
| EHCI | pc, SeaBIOS | I/O APIC | ok |
| EHCI | pc, SeaBIOS, `noapic` | 8259 | ok, line shared with virtio |
| EHCI | q35, OVMF | I/O APIC | ok |
| EHCI | q35, SeaBIOS, guest rebooted | I/O APIC | ok before and after |
| JMB585, INTx | pc, and q35 behind `pcie-root-port` | I/O APIC | ok, see below |
| JMB585, MSI | q35, and pc with the guest rebooted | MSI | ok: INTx goes off when MSI comes on |

EHCI: about 2300 interrupts per run, none while idle. `hw.nvmm.pt` back to 0.

The JMB585 never lowers its INTx line after the first interrupt: the status bit
stays set with every AHCI cause at 0, `GHC.IE` off and no driver in the guest,
and in MSI mode too. With INTx it costs 15000 to 19000 empty interrupts per
second; the disk works. Masking keeps the host alive. Use MSI with this card.

Trying the same card with INTx on the host's own `ahci` (no machine running)
the box rebooted. There is no dump, as it has no swap. The stuck line is the
likely cause, not a proven one: `ehci0` went from `ppt` to `ehci` and back three
times without trouble, except that the first attach after a guest had used it
failed with `run timeout` and the next one worked.

Not tested: a host line shared with a busy device, AMD-Vi, a device older than
PCI 2.3.

## 17. Hardware task switches on Intel (2027-01-01)

VMX exits on every task switch (exit reason 9) and the hypervisor does all of
it. NetBSD returns EXIT_INVALID. SVM does not intercept them here: the
processor switches by itself.

- Module: a new exit, `NVMM_VCPU_EXIT_TASK_SWITCH` (0x1005, FreeBSD only),
  with the selector, the reason, the RIP to save and, for a task gate, whether
  the event was external and its error code. The event is delivered by the
  switch, so the module takes it back from the VM-entry field.
- libnvmm: `nvmm_assist_task_switch()` in `libnvmm_x86_task.c`, along the lines
  of bhyve's `task_switch.c`. Unlike bhyve it also does 16-bit TSSs,
  virtual-8086 tasks, the T bit, the accessed bits and the clearing of DR7's
  local bits. All memory accesses are checked before the first write.
- QEMU: the exit calls the assist, then takes RFLAGS and the interrupt shadow
  again (an interrupt injected with the old task's IF would make the VM entry
  fail) and holds interrupts back for one entry if a fault was injected.
- PDPTEs: with EPT a guest in PAE paging has them in the VMCS, and the CPU
  loads them only when the guest itself writes CR3. `vmx_pdpte_load()` does it
  when the state from userland changes CR3, CR0.PG or CR4.PAE, and when a CR0
  write handled in the kernel turns paging on (an old XXX of NetBSD's).
- Not done: accessed and dirty bits in the guest's page tables are not set by
  the emulated accesses, as in the other assists.

Tested with `tests/guest/taskswitch` on the i5-3330 (FreeBSD 15.2), pc and q35:
the same output on both, in accord with Intel's manual. 0.3.0 stops at the first switch.
Alpine still boots in the six combinations of 16.14, and the 35 libnvmm tests
pass. The Windows 7 that stopped on exit 9 boots from a snapshot of its disk
with both versions, so its own task switch was not reproduced.

### 17.1 FreeBSD 15.2

`lapic_ipi_alloc()` has a second argument in 15.2, the handler for processors
with FRED. The module did not build there, and the package built for 15.1
passed whatever was in the register: harmless without FRED, where the pointer
is only stored, a jump to a random address with it. The module now always
passes an empty handler, as `vmm.ko` does; 15.1 ignores it, so one binary is
right on both.

## 18. FreeBSD as a guest (2027-01-01)

Packages 0.5.0 and QEMU 11.1.2_6 on the i5-3330 (FreeBSD 15.2), with FreeBSD's
own BASIC-CI images, which have a serial console:

| Guest | Machine | Firmware | Disk, network | CPUs |
|---|---|---|---|---|
| 15.2 | pc | SeaBIOS | virtio, virtio | 2, and 4 with a `make -j4` of `nvmm.ko` |
| 15.2 | pc | SeaBIOS | IDE, e1000 | 1 |
| 15.2 | q35, root ports | OVMF | virtio, virtio | 2 |
| 15.2 | q35 | SeaBIOS | AHCI, e1000e | 2 |
| 14.5 | pc | SeaBIOS | virtio, virtio | 4 |
| 14.5 | q35, root ports | OVMF | NVMe, virtio | 2 |

Each one: 256 MB read, written and read back, and fetched over the network,
always with the host's SHA-256; AES and SHA jobs on all CPUs with equal results;
2400 processes started; a clock that stays within 1 ms of the host's over 20 to
40 seconds; power off. Three were also rebooted from inside (15.2 on pc, on q35
with OVMF and with AHCI). Login after 9 to 23 seconds. No errors in the guests'
`dmesg`. The guest takes TSC-low as its clock.

On q35 with virtio only and no PCIe device the guest's AHCI controller fell back
to INTx ("Failed to allocate MSI/MSI-x"); with root ports or an e1000e it uses
MSI. It looks like FreeBSD's own rule about chipsets without PCIe, not checked
further.

Not tested: FreeBSD as a guest on AMD, and with a passed-through device.
