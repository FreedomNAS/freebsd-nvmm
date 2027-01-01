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
 * PCI passthrough for NVMM on FreeBSD (PORTING.md section 16): what the
 * IOMMU drivers and ppt.c, imported from bhyve, need from the hypervisor.
 */

#ifndef _NVMM_PT_H_
#define _NVMM_PT_H_

#include <sys/types.h>

struct nvmm_machine;

bool		nvmm_pt_is_intel(void);
bool		nvmm_pt_is_amd(void);
vm_paddr_t	nvmm_pt_maxaddr(void);
bool		nvmm_pt_is_pptdev(int bus, int slot, int func);

/* Set while nvmm is loaded: ppt claims devices only then. */
bool		nvmm_pt_ready(void);
void		nvmm_pt_set_ready(bool ready);
void		nvmm_pt_fini(void);

void		*nvmm_pt_iommu_domain(struct nvmm_machine *mach);
int		nvmm_pt_map_mmio(struct nvmm_machine *mach, vm_paddr_t gpa,
		    size_t len, vm_paddr_t hpa);
int		nvmm_pt_unmap_mmio(struct nvmm_machine *mach, vm_paddr_t gpa,
		    size_t len);
int		nvmm_pt_unassign_device(struct nvmm_machine *mach, int bus,
		    int slot, int func);

/* Called by nvmm.c (FreeBSD only). */
bool		nvmm_pt_gpa_lock(struct nvmm_machine *mach);
void		nvmm_pt_gpa_unlock(void);
void		nvmm_pt_gpa_release(struct nvmm_machine *mach,
		    vm_offset_t start, vm_offset_t end);
int		nvmm_pt_gpa_acquire(struct nvmm_machine *mach,
		    vm_offset_t start, vm_offset_t end);
int		nvmm_pt_assign(struct nvmm_machine *mach, int bus, int slot,
		    int func);
int		nvmm_pt_unassign(struct nvmm_machine *mach, int bus, int slot,
		    int func);
void		nvmm_pt_machine_destroy(struct nvmm_machine *mach);
int		nvmm_pt_map_bar(struct nvmm_machine *mach, int bus, int slot,
		    int func, vm_paddr_t gpa, vm_paddr_t hpa, size_t len,
		    bool map);
struct nvmm_ioc_setup_msi;
struct nvmm_ioc_setup_msix;
struct nvmm_ioc_setup_intx;
int		nvmm_pt_setup_msi(struct nvmm_machine *mach,
		    struct nvmm_ioc_setup_msi *args);
int		nvmm_pt_setup_msix(struct nvmm_machine *mach,
		    struct nvmm_ioc_setup_msix *args);
int		nvmm_pt_disable_msix(struct nvmm_machine *mach, int bus,
		    int slot, int func);
int		nvmm_pt_setup_intx(struct nvmm_machine *mach,
		    struct nvmm_ioc_setup_intx *args);
int		nvmm_pt_unmask_intx(struct nvmm_machine *mach, int bus,
		    int slot, int func);

#ifdef NVMM_DEBUG
struct nvmm_ioc_debug_pt;
int		nvmm_pt_debug_iommu(void);
void		nvmm_pt_debug_gpa(struct nvmm_machine *mach,
		    struct nvmm_ioc_debug_pt *args);
#endif

#endif /* _NVMM_PT_H_ */
