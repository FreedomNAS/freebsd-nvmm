/*	$NetBSD: nvmm_ioctl.h,v 1.12 2020/09/08 16:58:38 maxv Exp $	*/

/*
 * Copyright (c) 2018-2020 Maxime Villard, m00nbsd.net
 * All rights reserved.
 *
 * This code is part of the NVMM hypervisor.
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

#ifndef _NVMM_IOCTL_H_
#define _NVMM_IOCTL_H_

#include <sys/ioccom.h>
#include <dev/nvmm/nvmm.h>

struct nvmm_ioc_capability {
	struct nvmm_capability cap;
};

struct nvmm_ioc_machine_create {
	nvmm_machid_t machid;
};

struct nvmm_ioc_machine_destroy {
	nvmm_machid_t machid;
};

struct nvmm_ioc_machine_configure {
	nvmm_machid_t machid;
	uint64_t op;
	void *conf;
};

struct nvmm_ioc_vcpu_create {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_destroy {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_configure {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	uint64_t op;
	void *conf;
};

struct nvmm_ioc_vcpu_setstate {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_getstate {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_inject {
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
};

struct nvmm_ioc_vcpu_run {
	/* input */
	nvmm_machid_t machid;
	nvmm_cpuid_t cpuid;
	/* output */
	struct nvmm_vcpu_exit exit;
};

struct nvmm_ioc_hva_map {
	nvmm_machid_t machid;
	uintptr_t hva;
	size_t size;
	int flags;
};

struct nvmm_ioc_hva_unmap {
	nvmm_machid_t machid;
	uintptr_t hva;
	size_t size;
	int flags;
};

struct nvmm_ioc_gpa_map {
	nvmm_machid_t machid;
	uintptr_t hva;
	gpaddr_t gpa;
	size_t size;
	int prot;
};

struct nvmm_ioc_gpa_unmap {
	nvmm_machid_t machid;
	gpaddr_t gpa;
	size_t size;
};

struct nvmm_ctl_mach_info {
	/* input */
	nvmm_machid_t machid;
	/* output */
	uint32_t nvcpus;
	uint64_t nram;
	pid_t pid;
	time_t time;
};

struct nvmm_ioc_ctl {
	int op;
#define NVMM_CTL_MACH_INFO	0

	void *data;
	size_t size;
};

#define NVMM_IOC_CAPABILITY		_IOR ('N',  0, struct nvmm_ioc_capability)
#define NVMM_IOC_MACHINE_CREATE		_IOWR('N',  1, struct nvmm_ioc_machine_create)
#define NVMM_IOC_MACHINE_DESTROY	_IOW ('N',  2, struct nvmm_ioc_machine_destroy)
#define NVMM_IOC_MACHINE_CONFIGURE	_IOW ('N',  3, struct nvmm_ioc_machine_configure)
#define NVMM_IOC_VCPU_CREATE		_IOW ('N',  4, struct nvmm_ioc_vcpu_create)
#define NVMM_IOC_VCPU_DESTROY		_IOW ('N',  5, struct nvmm_ioc_vcpu_destroy)
#define NVMM_IOC_VCPU_CONFIGURE		_IOW ('N',  6, struct nvmm_ioc_vcpu_configure)
#define NVMM_IOC_VCPU_SETSTATE		_IOW ('N',  7, struct nvmm_ioc_vcpu_setstate)
#define NVMM_IOC_VCPU_GETSTATE		_IOW ('N',  8, struct nvmm_ioc_vcpu_getstate)
#define NVMM_IOC_VCPU_INJECT		_IOW ('N',  9, struct nvmm_ioc_vcpu_inject)
#define NVMM_IOC_VCPU_RUN		_IOWR('N', 10, struct nvmm_ioc_vcpu_run)
#define NVMM_IOC_GPA_MAP		_IOW ('N', 11, struct nvmm_ioc_gpa_map)
#define NVMM_IOC_GPA_UNMAP		_IOW ('N', 12, struct nvmm_ioc_gpa_unmap)
#define NVMM_IOC_HVA_MAP		_IOW ('N', 13, struct nvmm_ioc_hva_map)
#define NVMM_IOC_HVA_UNMAP		_IOW ('N', 14, struct nvmm_ioc_hva_unmap)
#define NVMM_IOC_CTL			_IOW ('N', 20, struct nvmm_ioc_ctl)

/*
 * FreeBSD extension, PCI passthrough (PORTING.md section 16): give a
 * machine a PCI device that the ppt driver claimed (pptdevs), and take it
 * back. The first device puts the machine's memory in an IOMMU domain.
 * Needs PRIV_DRIVER.
 */
struct nvmm_ioc_assign_device {
	nvmm_machid_t machid;
	uint32_t bus;
	uint32_t slot;
	uint32_t func;
};

#define NVMM_IOC_ASSIGN_DEVICE		_IOW ('N', 40, struct nvmm_ioc_assign_device)
#define NVMM_IOC_UNASSIGN_DEVICE	_IOW ('N', 41, struct nvmm_ioc_assign_device)

/*
 * Map a memory BAR of an assigned device (hpa, its host address) into the
 * guest at gpa, so that the guest reaches it without exits; unmap it when
 * the guest moves or disables the BAR. Page-aligned, inside the BAR.
 */
struct nvmm_ioc_map_bar {
	nvmm_machid_t machid;
	uint32_t bus;
	uint32_t slot;
	uint32_t func;
	gpaddr_t gpa;
	uint64_t hpa;
	uint64_t size;
};

#define NVMM_IOC_MAP_BAR		_IOW ('N', 42, struct nvmm_ioc_map_bar)
#define NVMM_IOC_UNMAP_BAR		_IOW ('N', 43, struct nvmm_ioc_map_bar)

/*
 * Interrupts of an assigned device: each host vector signals an eventfd
 * that QEMU turns into the guest's MSI. MSI takes all its vectors at once
 * (count 0 turns it off); MSI-X one table entry at a time, masked or not.
 */
#define NVMM_PT_MAX_MSI		32

struct nvmm_ioc_setup_msi {
	nvmm_machid_t machid;
	uint32_t bus;
	uint32_t slot;
	uint32_t func;
	uint32_t count;
	int32_t fds[NVMM_PT_MAX_MSI];
};

struct nvmm_ioc_setup_msix {
	nvmm_machid_t machid;
	uint32_t bus;
	uint32_t slot;
	uint32_t func;
	uint32_t index;
	int32_t fd;
	uint32_t masked;
};

#define NVMM_IOC_SETUP_MSI		_IOW ('N', 44, struct nvmm_ioc_setup_msi)
#define NVMM_IOC_SETUP_MSIX		_IOW ('N', 45, struct nvmm_ioc_setup_msix)
#define NVMM_IOC_DISABLE_MSIX		_IOW ('N', 46, struct nvmm_ioc_assign_device)

/*
 * The legacy interrupt line (INTx), for when neither MSI nor MSI-X is on;
 * fd -1 turns it off. The line is level-triggered: each host interrupt
 * masks it in the device's command register and signals the eventfd once,
 * and UNMASK_INTX opens it again after the guest's EOI. EOPNOTSUPP when
 * the device has no line or cannot mask it (older than PCI 2.3).
 */
struct nvmm_ioc_setup_intx {
	nvmm_machid_t machid;
	uint32_t bus;
	uint32_t slot;
	uint32_t func;
	int32_t fd;
};

#define NVMM_IOC_SETUP_INTX		_IOW ('N', 47, struct nvmm_ioc_setup_intx)
#define NVMM_IOC_UNMASK_INTX		_IOW ('N', 48, struct nvmm_ioc_assign_device)

#endif /* _NVMM_IOCTL_H_ */
