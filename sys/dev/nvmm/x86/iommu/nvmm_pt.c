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
#include <sys/mutex.h>
#include <sys/rwlock.h>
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

#include <machine/cputypes.h>
#include <machine/md_var.h>
#include <machine/specialreg.h>

#include <dev/nvmm/nvmm.h>
#include <dev/nvmm/nvmm_os.h>
#include <dev/nvmm/nvmm_internal.h>

#include "iommu.h"
#include "ppt.h"
#include "nvmm_pt.h"

static volatile bool nvmm_pt_loaded;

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

/* P2 adds the IOMMU domain teardown once the last device is gone. */
int
nvmm_pt_unassign_device(struct nvmm_machine *mach, int bus, int slot,
    int func)
{
	return (ppt_unassign_device(mach, bus, slot, func));
}

/* P4: signal the eventfd QEMU gave for this vector. */
void
nvmm_pt_intr_msi(struct nvmm_machine *mach __unused, uint64_t addr __unused,
    uint64_t msg __unused)
{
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
#endif
