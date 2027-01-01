/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Sarah Chiandotto
 * All rights reserved.
 *
 * Based on FreeBSD's bhyve (sys/amd64/vmm/vmm.c, vmm_util.c and
 * vmm_mem_machdep.c), Copyright (c) 2011 NetApp, Inc., under the same
 * license.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * PCI passthrough for NVMM on FreeBSD (PORTING.md section 16): the
 * functions that iommu.c, vtd.c, the AMD-Vi files and ppt.c, imported from
 * bhyve, took from vmm.ko. Phase P1 brings the IOMMU drivers and the
 * device claim; a machine cannot own a device yet, so the machine-facing
 * functions below are reached only from P2 on.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/capsicum.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/pctrie.h>
#include <sys/sglist.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>
#include <vm/vm_extern.h>

#include <dev/pci/pcireg.h>

#include <machine/cputypes.h>
#include <machine/md_var.h>
#include <machine/specialreg.h>

#include <dev/nvmm/nvmm.h>
#include <dev/nvmm/nvmm_os.h>
#include <dev/nvmm/nvmm_internal.h>
#include <dev/nvmm/nvmm_ioctl.h>
#ifdef NVMM_DEBUG
#include <dev/nvmm/nvmm_debug.h>
#endif

#include "iommu.h"
#include "ppt.h"
#include "nvmm_pt.h"

static volatile bool nvmm_pt_loaded;

static MALLOC_DEFINE(M_NVMM_PT, "nvmm_pt", "nvmm PCI passthrough");

/*
 * Serializes everything that changes a machine's IOMMU domain: device
 * assignment, and guest memory mapped or unmapped while a domain exists.
 * Taken after the machine's lock.
 */
static struct sx nvmm_pt_sx;
SX_SYSINIT(nvmm_pt_sx, &nvmm_pt_sx, "nvmm passthrough");

SYSCTL_DECL(_hw_nvmm);
static SYSCTL_NODE(_hw_nvmm, OID_AUTO, pt, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "nvmm PCI passthrough");
static u_int nvmm_pt_ndomains;
SYSCTL_UINT(_hw_nvmm_pt, OID_AUTO, domains, CTLFLAG_RD, &nvmm_pt_ndomains, 0,
    "Machines with an IOMMU domain");
static u_long nvmm_pt_npages;
SYSCTL_ULONG(_hw_nvmm_pt, OID_AUTO, pages, CTLFLAG_RD, &nvmm_pt_npages, 0,
    "Guest pages mapped in the machines' IOMMU domains");

bool
nvmm_pt_is_intel(void)
{
	return (cpu_vendor_id == CPU_VENDOR_INTEL);
}

bool
nvmm_pt_is_amd(void)
{
	return (cpu_vendor_id == CPU_VENDOR_AMD ||
	    cpu_vendor_id == CPU_VENDOR_HYGON);
}

vm_paddr_t
nvmm_pt_maxaddr(void)
{
	return (ptoa(Maxmem));
}

/*
 * The devices for passthrough, from the same loader tunables bhyve reads:
 * pptdevs="bus/slot/function ...", pptdevs2 and pptdevs3.
 */
bool
nvmm_pt_is_pptdev(int bus, int slot, int func)
{
	int b, f, i, n, s;
	char *val, *cp, *cp2;
	bool found;
	const char *names[] = { "pptdevs", "pptdevs2", "pptdevs3", NULL };

	found = false;
	for (i = 0; names[i] != NULL && !found; i++) {
		cp = val = kern_getenv(names[i]);
		while (cp != NULL && *cp != '\0') {
			if ((cp2 = strchr(cp, ' ')) != NULL)
				*cp2 = '\0';

			n = sscanf(cp, "%d/%d/%d", &b, &s, &f);
			if (n == 3 && bus == b && slot == s && func == f) {
				found = true;
				break;
			}

			if (cp2 != NULL)
				*cp2++ = ' ';

			cp = cp2;
		}
		freeenv(val);
	}
	return (found);
}

bool
nvmm_pt_ready(void)
{
	return (nvmm_pt_loaded);
}

void
nvmm_pt_set_ready(bool ready)
{
	nvmm_pt_loaded = ready;
}

/* At unload: turn the IOMMU off and free the host domain, if it was used. */
void
nvmm_pt_fini(void)
{
	iommu_cleanup();
}

void *
nvmm_pt_iommu_domain(struct nvmm_machine *mach)
{
	return (mach->iommu);
}

/*
 * A BAR of an assigned device in the machine's guest physical space:
 * bhyve's vmm_mmio_alloc() on the machine's vmspace, which is built the
 * same way (os_vmspace_create).
 */
int
nvmm_pt_map_mmio(struct nvmm_machine *mach, vm_paddr_t gpa, size_t len,
    vm_paddr_t hpa)
{
	struct vmspace *vmspace = mach->vm;
	struct sglist *sg;
	vm_object_t obj;
	int error;

	if (gpa + len < gpa || hpa + len < hpa || (gpa & PAGE_MASK) != 0 ||
	    (hpa & PAGE_MASK) != 0 || (len & PAGE_MASK) != 0)
		return (EINVAL);

	sg = sglist_alloc(1, M_WAITOK);
	error = sglist_append_phys(sg, hpa, len);
	KASSERT(error == 0, ("error %d appending physaddr to sglist", error));

	obj = vm_pager_allocate(OBJT_SG, sg, len, VM_PROT_RW, 0, NULL);
	if (obj == NULL) {
		sglist_free(sg);
		return (ENOMEM);
	}

	/*
	 * EPT and NPT ignore the MTRRs: force the device pages uncacheable,
	 * as bhyve does.
	 */
	VM_OBJECT_WLOCK(obj);
	error = vm_object_set_memattr(obj, VM_MEMATTR_UNCACHEABLE);
	VM_OBJECT_WUNLOCK(obj);
	if (error != KERN_SUCCESS)
		panic("nvmm_pt_map_mmio: vm_object_set_memattr error %d",
		    error);

	vm_map_lock(&vmspace->vm_map);
	error = vm_map_insert(&vmspace->vm_map, obj, 0, gpa, gpa + len,
	    VM_PROT_RW, VM_PROT_RW, 0);
	vm_map_unlock(&vmspace->vm_map);
	if (error != KERN_SUCCESS) {
		error = vm_mmap_to_errno(error);
		vm_object_deallocate(obj);
	} else {
		error = 0;
	}

	/* The object holds its own reference on the sglist. */
	sglist_free(sg);

	return (error);
}

int
nvmm_pt_unmap_mmio(struct nvmm_machine *mach, vm_paddr_t gpa, size_t len)
{
	vm_map_remove(&mach->vm->vm_map, gpa, gpa + len);
	return (0);
}

/* -------------------------------------------------------------------------- */

/*
 * The guest RAM in [start, end): the machine's vmspace entries clipped to
 * the range, without the BARs of assigned devices (OBJT_SG). Every entry
 * comes from one NVMM_IOC_GPA_MAP, so a range is one entry and wired as a
 * whole or not at all.
 */
struct pt_range {
	vm_offset_t	start;
	vm_offset_t	end;
	bool		wired;
};

static struct pt_range *
pt_ram_ranges(struct nvmm_machine *mach, vm_offset_t start, vm_offset_t end,
    int *countp)
{
	vm_map_t map = &mach->vm->vm_map;
	vm_map_entry_t entry;
	struct pt_range *r = NULL;
	int count, max = 0;

	for (;;) {
		count = 0;
		vm_map_lock_read(map);
		VM_MAP_ENTRY_FOREACH(entry, map) {
			if (entry->end <= start || entry->start >= end)
				continue;
			if ((entry->eflags & MAP_ENTRY_IS_SUB_MAP) != 0 ||
			    entry->object.vm_object == NULL ||
			    entry->object.vm_object->type == OBJT_SG)
				continue;
			if (count < max) {
				r[count].start = MAX(entry->start, start);
				r[count].end = MIN(entry->end, end);
				r[count].wired = entry->wired_count != 0;
			}
			count++;
		}
		vm_map_unlock_read(map);
		if (count <= max)
			break;
		free(r, M_NVMM_PT);
		max = count;
		r = malloc(max * sizeof(*r), M_NVMM_PT, M_WAITOK);
	}
	*countp = count;
	return (r);
}

/*
 * Take the guest RAM in [start, end) out of the machine's domain, then
 * unwire it. Only mapped pages are removed: amdvi_set_pt() would follow an
 * empty directory entry to physical page 0.
 */
static void
pt_release(struct nvmm_machine *mach, vm_offset_t start, vm_offset_t end)
{
	vm_map_t map = &mach->vm->vm_map;
	struct pt_range *r;
	vm_paddr_t hpa;
	vm_offset_t gpa;
	int i, count;

	sx_assert(&nvmm_pt_sx, SA_XLOCKED);
	r = pt_ram_ranges(mach, start, end, &count);
	for (i = 0; i < count; i++) {
		for (gpa = r[i].start; gpa < r[i].end; gpa += PAGE_SIZE) {
			if (iommu_lookup(mach->iommu, gpa, &hpa) != 0)
				continue;
			iommu_remove_mapping(mach->iommu, gpa, PAGE_SIZE);
			atomic_subtract_long(&nvmm_pt_npages, 1);
		}
	}
	iommu_invalidate_tlb(mach->iommu);
	for (i = 0; i < count; i++) {
		if (r[i].wired)
			(void)vm_map_unwire(map, r[i].start, r[i].end,
			    VM_MAP_WIRE_SYSTEM | VM_MAP_WIRE_NOHOLES);
	}
	free(r, M_NVMM_PT);
}

/*
 * Wire the guest RAM in [start, end) and map it in the machine's domain,
 * gpa to the host page the guest's own pmap uses. System wiring: guest RAM
 * is not counted against vm.max_user_wired, as a whole guest is wired.
 */
static int
pt_acquire(struct nvmm_machine *mach, vm_offset_t start, vm_offset_t end)
{
	vm_map_t map = &mach->vm->vm_map;
	pmap_t pmap = vmspace_pmap(mach->vm);
	struct pt_range *r;
	vm_paddr_t hpa, cur;
	vm_offset_t gpa;
	int i, count, error, rv;

	sx_assert(&nvmm_pt_sx, SA_XLOCKED);
	error = 0;
	r = pt_ram_ranges(mach, start, end, &count);
	for (i = 0; i < count && error == 0; i++) {
		if (!r[i].wired) {
			rv = vm_map_wire(map, r[i].start, r[i].end,
			    VM_MAP_WIRE_SYSTEM | VM_MAP_WIRE_NOHOLES);
			if (rv != KERN_SUCCESS) {
				error = vm_mmap_to_errno(rv);
				break;
			}
		}
		for (gpa = r[i].start; gpa < r[i].end; gpa += PAGE_SIZE) {
			hpa = pmap_extract(pmap, gpa);
			if (hpa == 0) {
				error = EFAULT;
				break;
			}
			if (iommu_lookup(mach->iommu, gpa, &cur) == 0) {
				if (cur == hpa)
					continue;
				iommu_remove_mapping(mach->iommu, gpa,
				    PAGE_SIZE);
				atomic_subtract_long(&nvmm_pt_npages, 1);
			}
			error = iommu_create_mapping(mach->iommu, gpa, hpa,
			    PAGE_SIZE);
			if (error != 0)
				break;
			atomic_add_long(&nvmm_pt_npages, 1);
		}
	}
	free(r, M_NVMM_PT);
	if (error != 0)
		pt_release(mach, start, end);
	else
		iommu_invalidate_tlb(mach->iommu);
	return (error);
}

static void
pt_domain_free(struct nvmm_machine *mach)
{
	iommu_destroy_domain(mach->iommu);
	mach->iommu = NULL;
	atomic_subtract_int(&nvmm_pt_ndomains, 1);
}

/* The last device is gone: memory out of the domain, unwired, no domain. */
static void
pt_teardown(struct nvmm_machine *mach)
{
	pt_release(mach, mach->gpa_begin, mach->gpa_end);
	pt_domain_free(mach);
}

/*
 * NVMM_IOC_GPA_MAP and NVMM_IOC_GPA_UNMAP, under the machine's lock:
 * nvmm_pt_gpa_lock() says whether the machine has a domain. With one, the
 * caller releases the range before it changes the vmspace (a fixed mapping
 * replaces what was there, and the IOMMU must stop pointing at those
 * pages first) and acquires it again after a new mapping.
 */
bool
nvmm_pt_gpa_lock(struct nvmm_machine *mach)
{
	sx_xlock(&nvmm_pt_sx);
	return (mach->iommu != NULL);
}

void
nvmm_pt_gpa_unlock(void)
{
	sx_xunlock(&nvmm_pt_sx);
}

void
nvmm_pt_gpa_release(struct nvmm_machine *mach, vm_offset_t start,
    vm_offset_t end)
{
	pt_release(mach, start, end);
}

int
nvmm_pt_gpa_acquire(struct nvmm_machine *mach, vm_offset_t start,
    vm_offset_t end)
{
	return (pt_acquire(mach, start, end));
}

/* NVMM_IOC_ASSIGN_DEVICE, under the machine's lock as writer. */
int
nvmm_pt_assign(struct nvmm_machine *mach, int bus, int slot, int func)
{
	bool first;
	int error;

	error = priv_check(curthread, PRIV_DRIVER);
	if (error != 0)
		return (error);

	sx_xlock(&nvmm_pt_sx);
	first = mach->iommu == NULL;
	if (first) {
		mach->iommu = iommu_create_domain(mach->gpa_end);
		if (mach->iommu == NULL) {
			error = ENXIO;
			goto out;
		}
		atomic_add_int(&nvmm_pt_ndomains, 1);
	}
	error = ppt_assign_device(mach, bus, slot, func);
	if (error == 0 && first) {
		error = pt_acquire(mach, mach->gpa_begin, mach->gpa_end);
		if (error != 0)
			(void)ppt_unassign_device(mach, bus, slot, func);
	}
	if (error != 0 && first)
		pt_domain_free(mach);
out:
	sx_xunlock(&nvmm_pt_sx);
	return (error);
}

/* nvmm_pt_sx held: from NVMM_IOC_UNASSIGN_DEVICE and ppt_unassign_all(). */
int
nvmm_pt_unassign_device(struct nvmm_machine *mach, int bus, int slot,
    int func)
{
	int error;

	sx_assert(&nvmm_pt_sx, SA_XLOCKED);
	error = ppt_unassign_device(mach, bus, slot, func);
	if (error == 0 && mach->iommu != NULL &&
	    ppt_assigned_devices(mach) == 0)
		pt_teardown(mach);
	return (error);
}

/* NVMM_IOC_MAP_BAR and NVMM_IOC_UNMAP_BAR, under the machine's lock. */
int
nvmm_pt_map_bar(struct nvmm_machine *mach, int bus, int slot, int func,
    vm_paddr_t gpa, vm_paddr_t hpa, size_t len, bool map)
{
	int error;

	if (gpa + len < gpa || gpa + len > vm_map_max(&mach->vm->vm_map))
		return (EINVAL);
	sx_xlock(&nvmm_pt_sx);
	if (map)
		error = ppt_map_mmio(mach, bus, slot, func, gpa, len, hpa);
	else
		error = ppt_unmap_mmio(mach, bus, slot, func, gpa, len);
	sx_xunlock(&nvmm_pt_sx);
	return (error);
}

/* NVMM_IOC_UNASSIGN_DEVICE, under the machine's lock as writer. */
int
nvmm_pt_unassign(struct nvmm_machine *mach, int bus, int slot, int func)
{
	int error;

	sx_xlock(&nvmm_pt_sx);
	error = nvmm_pt_unassign_device(mach, bus, slot, func);
	sx_xunlock(&nvmm_pt_sx);
	return (error);
}

/*
 * A machine goes away (destroy or its owner's exit), under its lock as
 * writer: give its devices back, reset, before its memory is freed.
 */
void
nvmm_pt_machine_destroy(struct nvmm_machine *mach)
{
	if (mach->iommu == NULL)
		return;
	sx_xlock(&nvmm_pt_sx);
	ppt_unassign_all(mach);
	if (mach->iommu != NULL)
		pt_teardown(mach);
	sx_xunlock(&nvmm_pt_sx);
}

/* A file descriptor of the calling process that must be an eventfd. */
static int
pt_eventfd(int fd, struct eventfd **efdp)
{
	struct thread *td = curthread;
	struct file *fp;
	int error;

	error = fget(td, fd, &cap_no_rights, &fp);
	if (error != 0)
		return (error);
	*efdp = eventfd_get(fp);
	fdrop(fp, td);
	return (*efdp == NULL ? EINVAL : 0);
}

/* NVMM_IOC_SETUP_MSI, under the machine's lock. */
int
nvmm_pt_setup_msi(struct nvmm_machine *mach, struct nvmm_ioc_setup_msi *args)
{
	struct eventfd *efds[NVMM_PT_MAX_MSI];
	int i, error;

	if (args->count > NVMM_PT_MAX_MSI)
		return (EINVAL);
	memset(efds, 0, sizeof(efds));
	error = 0;
	for (i = 0; i < (int)args->count && error == 0; i++)
		error = pt_eventfd(args->fds[i], &efds[i]);
	if (error == 0) {
		sx_xlock(&nvmm_pt_sx);
		error = ppt_setup_msi(mach, args->bus, args->slot, args->func,
		    efds, args->count);
		sx_xunlock(&nvmm_pt_sx);
	}
	/* What ppt did not take. */
	for (i = 0; i < NVMM_PT_MAX_MSI; i++) {
		if (efds[i] != NULL)
			eventfd_put(efds[i]);
	}
	return (error);
}

/* NVMM_IOC_SETUP_MSIX, under the machine's lock. */
int
nvmm_pt_setup_msix(struct nvmm_machine *mach,
    struct nvmm_ioc_setup_msix *args)
{
	struct eventfd *efd = NULL;
	int error;

	if (!args->masked) {
		error = pt_eventfd(args->fd, &efd);
		if (error != 0)
			return (error);
	}
	sx_xlock(&nvmm_pt_sx);
	error = ppt_setup_msix(mach, args->bus, args->slot, args->func,
	    args->index, &efd, args->masked ? PCIM_MSIX_VCTRL_MASK : 0);
	sx_xunlock(&nvmm_pt_sx);
	if (efd != NULL)
		eventfd_put(efd);
	return (error);
}

/* NVMM_IOC_DISABLE_MSIX, under the machine's lock. */
int
nvmm_pt_disable_msix(struct nvmm_machine *mach, int bus, int slot, int func)
{
	int error;

	sx_xlock(&nvmm_pt_sx);
	error = ppt_disable_msix(mach, bus, slot, func);
	sx_xunlock(&nvmm_pt_sx);
	return (error);
}

/* NVMM_IOC_SETUP_INTX, under the machine's lock. */
int
nvmm_pt_setup_intx(struct nvmm_machine *mach,
    struct nvmm_ioc_setup_intx *args)
{
	struct eventfd *efd = NULL;
	int error;

	if (args->fd != -1) {
		error = pt_eventfd(args->fd, &efd);
		if (error != 0)
			return (error);
	}
	sx_xlock(&nvmm_pt_sx);
	error = ppt_setup_intx(mach, args->bus, args->slot, args->func, &efd);
	sx_xunlock(&nvmm_pt_sx);
	if (efd != NULL)
		eventfd_put(efd);
	return (error);
}

/* NVMM_IOC_UNMASK_INTX, under the machine's lock. */
int
nvmm_pt_unmask_intx(struct nvmm_machine *mach, int bus, int slot, int func)
{
	int error;

	sx_xlock(&nvmm_pt_sx);
	error = ppt_unmask_intx(mach, bus, slot, func);
	sx_xunlock(&nvmm_pt_sx);
	return (error);
}

#ifdef NVMM_DEBUG
/*
 * Test-only (NVMM_IOC_DEBUG_IOMMU, phase P1): bring the IOMMU up the way
 * the first device assignment will, with the host domain mapping all of
 * memory 1:1 for every device but the claimed ones, then create and free
 * one machine domain. ENXIO when there is no usable IOMMU.
 */
int
nvmm_pt_debug_iommu(void)
{
	void *dom;

	dom = iommu_create_domain(nvmm_pt_maxaddr());
	if (dom == NULL)
		return (ENXIO);
	iommu_destroy_domain(dom);
	return (0);
}

/* Test-only (NVMM_IOC_DEBUG_PT, phase P2), under the machine's lock. */
void
nvmm_pt_debug_gpa(struct nvmm_machine *mach, struct nvmm_ioc_debug_pt *args)
{
	vm_paddr_t hpa;

	sx_xlock(&nvmm_pt_sx);
	args->ept_hpa = pmap_extract(vmspace_pmap(mach->vm), args->gpa);
	args->iommu_hpa = 0;
	if (mach->iommu == NULL) {
		args->iommu_error = ENXIO;
	} else {
		args->iommu_error = iommu_lookup(mach->iommu, args->gpa, &hpa);
		if (args->iommu_error == 0)
			args->iommu_hpa = hpa;
	}
	sx_xunlock(&nvmm_pt_sx);
}
#endif
