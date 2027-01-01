/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2011 NetApp, Inc.
 * All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY NETAPP, INC ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL NETAPP, INC OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/pciio.h>
#include <sys/rman.h>
#include <sys/smp.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/eventfd.h>

#include <dev/pci/pcivar.h>
#include <dev/pci/pcireg.h>

#include <machine/resource.h>


#include "nvmm_pt.h"

#include "iommu.h"
#include "ppt.h"

/* XXX locking */

#define	MAX_MSIMSGS	32

/*
 * If the MSI-X table is located in the middle of a BAR then that MMIO
 * region gets split into two segments - one segment above the MSI-X table
 * and the other segment below the MSI-X table - with a hole in place of
 * the MSI-X table so accesses to it can be trapped and emulated.
 *
 * So, allocate a MMIO segment for each BAR register + 1 additional segment.
 */
#define	MAX_MMIOSEGS	((PCIR_MAX_BAR_0 + 1) + 1)

MALLOC_DEFINE(M_PPTMSIX, "pptmsix", "Passthru MSI-X resources");

static struct sx ppt_mtx;
SX_SYSINIT(ppt_mtx, &ppt_mtx, "ppt_mtx");
#define	PPT_LOCK()		sx_xlock(&ppt_mtx)
#define	PPT_UNLOCK()		sx_xunlock(&ppt_mtx)
#define	PPT_ASSERT_LOCKED()	sx_assert(&ppt_mtx, SA_XLOCKED)

struct pptintr_arg {				/* pptintr(pptintr_arg) */
	struct pptdev	*pptdev;
	/* nvmm: QEMU's eventfd for this vector, one reference held. */
	struct eventfd	*efd;
};

struct pptseg {
	vm_paddr_t	gpa;
	size_t		len;
	int		wired;
};

struct pptdev {
	device_t	dev;
	struct nvmm_machine	*vm;			/* owner of this device */
	TAILQ_ENTRY(pptdev)	next;
	struct pptseg mmio[MAX_MMIOSEGS];
	struct {
		int	num_msgs;		/* guest state */

		int	startrid;		/* host state */
		struct resource *res[MAX_MSIMSGS];
		void	*cookie[MAX_MSIMSGS];
		struct pptintr_arg arg[MAX_MSIMSGS];
	} msi;

	struct {
		int num_msgs;
		int startrid;
		int msix_table_rid;
		int msix_pba_rid;
		struct resource *msix_table_res;
		struct resource *msix_pba_res;
		struct resource **res;
		void **cookie;
		struct pptintr_arg *arg;
	} msix;

	/* nvmm: the legacy line; res is NULL when it is off. */
	struct {
		struct resource *res;
		void *cookie;
		struct pptintr_arg arg;
	} intx;
};

SYSCTL_DECL(_hw_nvmm);
SYSCTL_NODE(_hw_nvmm, OID_AUTO, ppt, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "nvmm passthrough devices");

static int num_pptdevs;
SYSCTL_INT(_hw_nvmm_ppt, OID_AUTO, devices, CTLFLAG_RD, &num_pptdevs, 0,
    "number of pci passthru devices");

static TAILQ_HEAD(, pptdev) pptdev_list = TAILQ_HEAD_INITIALIZER(pptdev_list);

static int
ppt_probe(device_t dev)
{
	int bus, slot, func;
	struct pci_devinfo *dinfo;

	/* nvmm: claim nothing unless the hypervisor loaded. */
	if (!nvmm_pt_ready())
		return (ENXIO);

	dinfo = (struct pci_devinfo *)device_get_ivars(dev);

	bus = pci_get_bus(dev);
	slot = pci_get_slot(dev);
	func = pci_get_function(dev);

	/*
	 * To qualify as a pci passthrough device a device must:
	 * - be allowed by administrator to be used in this role
	 * - be an endpoint device
	 */
	if ((dinfo->cfg.hdrtype & PCIM_HDRTYPE) != PCIM_HDRTYPE_NORMAL)
		return (ENXIO);
	else if (nvmm_pt_is_pptdev(bus, slot, func))
		return (0);
	else
		/*
		 * Returning BUS_PROBE_NOWILDCARD here matches devices that the
		 * SR-IOV infrastructure specified as "ppt" passthrough devices.
		 * All normal devices that did not have "ppt" specified as their
		 * driver will not be matched by this.
		 */
		return (BUS_PROBE_NOWILDCARD);
}

static int
ppt_attach(device_t dev)
{
	struct pptdev *ppt;
	uint16_t cmd, cmd1;
	int error;

	ppt = device_get_softc(dev);

	PPT_LOCK();
	cmd1 = cmd = pci_read_config(dev, PCIR_COMMAND, 2);
	cmd &= ~(PCIM_CMD_PORTEN | PCIM_CMD_MEMEN | PCIM_CMD_BUSMASTEREN);
	pci_write_config(dev, PCIR_COMMAND, cmd, 2);
	error = iommu_remove_device(iommu_host_domain(), dev, pci_get_rid(dev));
	if (error != 0) {
		pci_write_config(dev, PCIR_COMMAND, cmd1, 2);
		PPT_UNLOCK();
		return (error);
	}
	num_pptdevs++;
	TAILQ_INSERT_TAIL(&pptdev_list, ppt, next);
	ppt->dev = dev;
	PPT_UNLOCK();

	if (bootverbose)
		device_printf(dev, "attached\n");

	return (0);
}

static int
ppt_detach(device_t dev)
{
	struct pptdev *ppt;
	int error;

	error = 0;
	ppt = device_get_softc(dev);

	PPT_LOCK();
	if (ppt->vm != NULL) {
		error = EBUSY;
		goto out;
	}
	if (iommu_host_domain() != NULL) {
		error = iommu_add_device(iommu_host_domain(), dev,
		    pci_get_rid(dev));
		if (error != 0)
			goto out;
	}
	num_pptdevs--;
	TAILQ_REMOVE(&pptdev_list, ppt, next);
out:
	PPT_UNLOCK();

	return (error);
}

static device_method_t ppt_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		ppt_probe),
	DEVMETHOD(device_attach,	ppt_attach),
	DEVMETHOD(device_detach,	ppt_detach),
	{0, 0}
};

DEFINE_CLASS_0(ppt, ppt_driver, ppt_methods, sizeof(struct pptdev));
DRIVER_MODULE(ppt, pci, ppt_driver, NULL, NULL);

static int
ppt_find(struct nvmm_machine *vm, int bus, int slot, int func, struct pptdev **pptp)
{
	device_t dev;
	struct pptdev *ppt;
	int b, s, f;

	PPT_ASSERT_LOCKED();

	TAILQ_FOREACH(ppt, &pptdev_list, next) {
		dev = ppt->dev;
		b = pci_get_bus(dev);
		s = pci_get_slot(dev);
		f = pci_get_function(dev);
		if (bus == b && slot == s && func == f)
			break;
	}

	if (ppt == NULL)
		return (ENOENT);
	if (ppt->vm != vm)		/* Make sure we own this device */
		return (EBUSY);
	*pptp = ppt;
	return (0);
}

static void
ppt_unmap_all_mmio(struct nvmm_machine *vm, struct pptdev *ppt)
{
	int i;
	struct pptseg *seg;

	for (i = 0; i < MAX_MMIOSEGS; i++) {
		seg = &ppt->mmio[i];
		if (seg->len == 0)
			continue;
		(void)nvmm_pt_unmap_mmio(vm, seg->gpa, seg->len);
		bzero(seg, sizeof(struct pptseg));
	}
}

static void
ppt_teardown_msi(struct pptdev *ppt)
{
	int i, rid;
	void *cookie;
	struct resource *res;

	if (ppt->msi.num_msgs == 0)
		return;

	for (i = 0; i < ppt->msi.num_msgs; i++) {
		rid = ppt->msi.startrid + i;
		res = ppt->msi.res[i];
		cookie = ppt->msi.cookie[i];

		if (cookie != NULL)
			bus_teardown_intr(ppt->dev, res, cookie);

		if (res != NULL)
			bus_release_resource(ppt->dev, SYS_RES_IRQ, rid, res);

		ppt->msi.res[i] = NULL;
		ppt->msi.cookie[i] = NULL;
		if (ppt->msi.arg[i].efd != NULL) {
			eventfd_put(ppt->msi.arg[i].efd);
			ppt->msi.arg[i].efd = NULL;
		}
	}

	if (ppt->msi.startrid == 1)
		pci_release_msi(ppt->dev);

	ppt->msi.num_msgs = 0;
}

static void
ppt_teardown_msix_intr(struct pptdev *ppt, int idx)
{
	int rid;
	struct resource *res;
	void *cookie;

	rid = ppt->msix.startrid + idx;
	res = ppt->msix.res[idx];
	cookie = ppt->msix.cookie[idx];

	if (cookie != NULL)
		bus_teardown_intr(ppt->dev, res, cookie);

	if (res != NULL)
		bus_release_resource(ppt->dev, SYS_RES_IRQ, rid, res);

	ppt->msix.res[idx] = NULL;
	ppt->msix.cookie[idx] = NULL;
	if (ppt->msix.arg != NULL && ppt->msix.arg[idx].efd != NULL) {
		eventfd_put(ppt->msix.arg[idx].efd);
		ppt->msix.arg[idx].efd = NULL;
	}
}

static void
ppt_teardown_msix(struct pptdev *ppt)
{
	int i;

	if (ppt->msix.num_msgs == 0)
		return;

	for (i = 0; i < ppt->msix.num_msgs; i++)
		ppt_teardown_msix_intr(ppt, i);

	free(ppt->msix.res, M_PPTMSIX);
	free(ppt->msix.cookie, M_PPTMSIX);
	free(ppt->msix.arg, M_PPTMSIX);

	pci_release_msi(ppt->dev);

	if (ppt->msix.msix_table_res) {
		bus_release_resource(ppt->dev, SYS_RES_MEMORY,
				     ppt->msix.msix_table_rid,
				     ppt->msix.msix_table_res);
		ppt->msix.msix_table_res = NULL;
		ppt->msix.msix_table_rid = 0;
	}
	if (ppt->msix.msix_pba_res) {
		bus_release_resource(ppt->dev, SYS_RES_MEMORY,
				     ppt->msix.msix_pba_rid,
				     ppt->msix.msix_pba_res);
		ppt->msix.msix_pba_res = NULL;
		ppt->msix.msix_pba_rid = 0;
	}

	ppt->msix.num_msgs = 0;
}

/*
 * nvmm: INTx. The disable bit is in the high byte of the command register:
 * only that byte is written here, as QEMU changes the low one (decoding, bus
 * master) for the guest at any time.
 */
#define	PPT_CMD_HIGH		(PCIR_COMMAND + 1)
#define	PPT_CMD_INTXDIS		(PCIM_CMD_INTxDIS >> 8)

static bool
ppt_intx_masked(device_t dev)
{

	return ((pci_read_config(dev, PPT_CMD_HIGH, 1) & PPT_CMD_INTXDIS) != 0);
}

static void
ppt_intx_mask(device_t dev, bool mask)
{
	uint8_t cmd;

	cmd = pci_read_config(dev, PPT_CMD_HIGH, 1);
	if (mask)
		cmd |= PPT_CMD_INTXDIS;
	else
		cmd &= ~PPT_CMD_INTXDIS;
	pci_write_config(dev, PPT_CMD_HIGH, cmd, 1);
}

/*
 * The line may be shared with other devices, and it stays up until the
 * guest has served this one: mask it at the device, so that the host's
 * interrupt ends here, and leave the eventfd to the ithread.
 */
static int
pptintx_filter(void *arg)
{
	struct pptintr_arg *pptarg = arg;
	device_t dev = pptarg->pptdev->dev;
	uint16_t status;

	status = pci_read_config(dev, PCIR_STATUS, 2);
	if (status == 0xffff || (status & PCIM_STATUS_INTxSTATE) == 0 ||
	    ppt_intx_masked(dev))
		return (FILTER_STRAY);
	ppt_intx_mask(dev, true);
	return (FILTER_SCHEDULE_THREAD);
}

static void
ppt_teardown_intx(struct pptdev *ppt)
{

	if (ppt->intx.res == NULL)
		return;
	if (ppt->intx.cookie != NULL)
		bus_teardown_intr(ppt->dev, ppt->intx.res, ppt->intx.cookie);
	ppt_intx_mask(ppt->dev, true);
	bus_release_resource(ppt->dev, SYS_RES_IRQ, 0, ppt->intx.res);
	ppt->intx.res = NULL;
	ppt->intx.cookie = NULL;
	if (ppt->intx.arg.efd != NULL) {
		eventfd_put(ppt->intx.arg.efd);
		ppt->intx.arg.efd = NULL;
	}
}

int
ppt_assigned_devices(struct nvmm_machine *vm)
{
	struct pptdev *ppt;
	int num;

	num = 0;
	TAILQ_FOREACH(ppt, &pptdev_list, next) {
		if (ppt->vm == vm)
			num++;
	}
	return (num);
}

bool
ppt_is_mmio(struct nvmm_machine *vm, vm_paddr_t gpa)
{
	int i;
	struct pptdev *ppt;
	struct pptseg *seg;

	TAILQ_FOREACH(ppt, &pptdev_list, next) {
		if (ppt->vm != vm)
			continue;

		for (i = 0; i < MAX_MMIOSEGS; i++) {
			seg = &ppt->mmio[i];
			if (seg->len == 0)
				continue;
			if (gpa >= seg->gpa && gpa < seg->gpa + seg->len)
				return (true);
		}
	}

	return (false);
}

static void
ppt_pci_reset(device_t dev)
{

	if (pcie_flr(dev,
	     max(pcie_get_max_completion_timeout(dev) / 1000, 10), true))
		return;

	pci_power_reset(dev);
}

static uint16_t
ppt_bar_enables(struct pptdev *ppt)
{
	struct pci_map *pm;
	uint16_t cmd;

	cmd = 0;
	for (pm = pci_first_bar(ppt->dev); pm != NULL; pm = pci_next_bar(pm)) {
		if (PCI_BAR_IO(pm->pm_value))
			cmd |= PCIM_CMD_PORTEN;
		if (PCI_BAR_MEM(pm->pm_value))
			cmd |= PCIM_CMD_MEMEN;
	}
	return (cmd);
}

int
ppt_assign_device(struct nvmm_machine *vm, int bus, int slot, int func)
{
	struct pptdev *ppt;
	int error;
	uint16_t cmd;

	PPT_LOCK();
	/* Passing NULL requires the device to be unowned. */
	error = ppt_find(NULL, bus, slot, func, &ppt);
	if (error != 0)
		goto out;

	pci_save_state(ppt->dev);
	ppt_pci_reset(ppt->dev);
	pci_restore_state(ppt->dev);
	error = iommu_add_device(nvmm_pt_iommu_domain(vm), ppt->dev,
	    pci_get_rid(ppt->dev));
	if (error != 0)
		goto out;
	ppt->vm = vm;
	cmd = pci_read_config(ppt->dev, PCIR_COMMAND, 2);
	cmd |= PCIM_CMD_BUSMASTEREN | ppt_bar_enables(ppt);
	pci_write_config(ppt->dev, PCIR_COMMAND, cmd, 2);
out:
	PPT_UNLOCK();
	return (error);
}

int
ppt_unassign_device(struct nvmm_machine *vm, int bus, int slot, int func)
{
	struct pptdev *ppt;
	int error;
	uint16_t cmd;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error != 0)
		goto out;

	/* Before the reset: the filter reads the config space. */
	ppt_teardown_intx(ppt);
	cmd = pci_read_config(ppt->dev, PCIR_COMMAND, 2);
	cmd &= ~(PCIM_CMD_PORTEN | PCIM_CMD_MEMEN | PCIM_CMD_BUSMASTEREN);
	pci_write_config(ppt->dev, PCIR_COMMAND, cmd, 2);
	pci_save_state(ppt->dev);
	ppt_pci_reset(ppt->dev);
	pci_restore_state(ppt->dev);
	ppt_unmap_all_mmio(vm, ppt);
	ppt_teardown_msi(ppt);
	ppt_teardown_msix(ppt);
	error = iommu_remove_device(nvmm_pt_iommu_domain(vm), ppt->dev,
	    pci_get_rid(ppt->dev));
	ppt->vm = NULL;
out:
	PPT_UNLOCK();
	return (error);
}

int
ppt_unassign_all(struct nvmm_machine *vm)
{
	struct pptdev *ppt;
	int bus, slot, func;
	device_t dev;

	TAILQ_FOREACH(ppt, &pptdev_list, next) {
		if (ppt->vm == vm) {
			dev = ppt->dev;
			bus = pci_get_bus(dev);
			slot = pci_get_slot(dev);
			func = pci_get_function(dev);
			nvmm_pt_unassign_device(vm, bus, slot, func);
		}
	}

	return (0);
}

static bool
ppt_valid_bar_mapping(struct pptdev *ppt, vm_paddr_t hpa, size_t len)
{
	struct pci_map *pm;
	pci_addr_t base, size;

	for (pm = pci_first_bar(ppt->dev); pm != NULL; pm = pci_next_bar(pm)) {
		if (!PCI_BAR_MEM(pm->pm_value))
			continue;
		base = pm->pm_value & PCIM_BAR_MEM_BASE;
		size = (pci_addr_t)1 << pm->pm_size;
		if (hpa >= base && hpa + len <= base + size)
			return (true);
	}
	return (false);
}

int
ppt_map_mmio(struct nvmm_machine *vm, int bus, int slot, int func,
	     vm_paddr_t gpa, size_t len, vm_paddr_t hpa)
{
	int i, error;
	struct pptseg *seg;
	struct pptdev *ppt;

	if (len % PAGE_SIZE != 0 || len == 0 || gpa % PAGE_SIZE != 0 ||
	    hpa % PAGE_SIZE != 0 || gpa + len < gpa || hpa + len < hpa)
		return (EINVAL);

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error)
		goto out;

	if (!ppt_valid_bar_mapping(ppt, hpa, len)) {
		error = EINVAL;
		goto out;
	}

	error = ENOSPC;
	for (i = 0; i < MAX_MMIOSEGS; i++) {
		seg = &ppt->mmio[i];
		if (seg->len == 0) {
			error = nvmm_pt_map_mmio(vm, gpa, len, hpa);
			if (error == 0) {
				seg->gpa = gpa;
				seg->len = len;
			}
			break;
		}
	}
out:
	PPT_UNLOCK();
	return (error);
}

int
ppt_unmap_mmio(struct nvmm_machine *vm, int bus, int slot, int func,
	       vm_paddr_t gpa, size_t len)
{
	int i, error;
	struct pptseg *seg;
	struct pptdev *ppt;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error)
		goto out;

	error = ENOENT;
	for (i = 0; i < MAX_MMIOSEGS; i++) {
		seg = &ppt->mmio[i];
		if (seg->gpa == gpa && seg->len == len) {
			error = nvmm_pt_unmap_mmio(vm, seg->gpa, seg->len);
			if (error == 0) {
				seg->gpa = 0;
				seg->len = 0;
			}
			break;
		}
	}
out:
	PPT_UNLOCK();
	return (error);
}

/*
 * nvmm: an ithread handler, not a filter: eventfd_signal() takes a sleep
 * mutex. QEMU reads the eventfd and delivers the guest's MSI.
 */
static void
pptintr(void *arg)
{
	struct pptintr_arg *pptarg;

	pptarg = arg;
	if (pptarg->efd != NULL)
		eventfd_signal(pptarg->efd);
}

int
ppt_setup_msi(struct nvmm_machine *vm, int bus, int slot, int func,
	      struct eventfd **efds, int numvec)
{
	int i, rid, flags;
	int msi_count, startrid, error, tmp;
	struct pptdev *ppt;

	if (numvec < 0 || numvec > MAX_MSIMSGS)
		return (EINVAL);

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error)
		goto out;

	/* Reject attempts to enable MSI while MSI-X or INTx is active. */
	if ((ppt->msix.num_msgs != 0 || ppt->intx.res != NULL) &&
	    numvec != 0) {
		error = EBUSY;
		goto out;
	}

	/* Free any allocated resources */
	ppt_teardown_msi(ppt);

	if (numvec == 0)		/* nothing more to do */
		goto out;

	flags = RF_ACTIVE;
	msi_count = pci_msi_count(ppt->dev);
	if (msi_count == 0) {
		/* nvmm: the legacy line is ppt_setup_intx()'s. */
		error = EOPNOTSUPP;
		goto out;
	} else
		startrid = 1;		/* MSI */

	/*
	 * The device must be capable of supporting the number of vectors
	 * the guest wants to allocate.
	 */
	if (numvec > msi_count) {
		error = EINVAL;
		goto out;
	}

	/*
	 * Make sure that we can allocate all the MSI vectors that are needed
	 * by the guest.
	 */
	if (startrid == 1) {
		tmp = numvec;
		error = pci_alloc_msi(ppt->dev, &tmp);
		if (error)
			goto out;
		else if (tmp != numvec) {
			pci_release_msi(ppt->dev);
			error = ENOSPC;
			goto out;
		} else {
			/* success */
		}
	}

	ppt->msi.startrid = startrid;

	/*
	 * Allocate the irq resource and attach it to the interrupt handler.
	 */
	for (i = 0; i < numvec; i++) {
		ppt->msi.num_msgs = i + 1;
		ppt->msi.cookie[i] = NULL;

		rid = startrid + i;
		ppt->msi.res[i] = bus_alloc_resource_any(ppt->dev, SYS_RES_IRQ,
							 &rid, flags);
		if (ppt->msi.res[i] == NULL)
			break;

		ppt->msi.arg[i].pptdev = ppt;
		ppt->msi.arg[i].efd = efds[i];
		efds[i] = NULL;

		error = bus_setup_intr(ppt->dev, ppt->msi.res[i],
				       INTR_TYPE_MISC | INTR_MPSAFE,
				       NULL, pptintr, &ppt->msi.arg[i],
				       &ppt->msi.cookie[i]);
		if (error != 0)
			break;
	}

	if (i < numvec) {
		ppt_teardown_msi(ppt);
		error = ENXIO;
	}

out:
	PPT_UNLOCK();
	return (error);
}

int
ppt_setup_msix(struct nvmm_machine *vm, int bus, int slot, int func,
	       int idx, struct eventfd **efdp, uint32_t vector_control)
{
	struct pptdev *ppt;
	struct pci_devinfo *dinfo;
	int numvec, alloced, rid, error;
	size_t res_size, cookie_size, arg_size;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error)
		goto out;

	/* Reject attempts to enable MSI-X while MSI or INTx is active. */
	if (ppt->msi.num_msgs != 0 || ppt->intx.res != NULL) {
		error = EBUSY;
		goto out;
	}

	dinfo = device_get_ivars(ppt->dev);
	if (dinfo == NULL) {
		error = ENXIO;
		goto out;
	}

	/*
	 * First-time configuration:
	 * 	Allocate the MSI-X table
	 *	Allocate the IRQ resources
	 *	Set up some variables in ppt->msix
	 */
	if (ppt->msix.num_msgs == 0) {
		numvec = pci_msix_count(ppt->dev);
		if (numvec <= 0) {
			error = EINVAL;
			goto out;
		}

		ppt->msix.startrid = 1;
		ppt->msix.num_msgs = numvec;

		res_size = numvec * sizeof(ppt->msix.res[0]);
		cookie_size = numvec * sizeof(ppt->msix.cookie[0]);
		arg_size = numvec * sizeof(ppt->msix.arg[0]);

		ppt->msix.res = malloc(res_size, M_PPTMSIX, M_WAITOK | M_ZERO);
		ppt->msix.cookie = malloc(cookie_size, M_PPTMSIX,
					  M_WAITOK | M_ZERO);
		ppt->msix.arg = malloc(arg_size, M_PPTMSIX, M_WAITOK | M_ZERO);

		rid = dinfo->cfg.msix.msix_table_bar;
		ppt->msix.msix_table_res = bus_alloc_resource_any(ppt->dev,
					       SYS_RES_MEMORY, &rid, RF_ACTIVE);

		if (ppt->msix.msix_table_res == NULL) {
			ppt_teardown_msix(ppt);
			error = ENOSPC;
			goto out;
		}
		ppt->msix.msix_table_rid = rid;

		if (dinfo->cfg.msix.msix_table_bar !=
		    dinfo->cfg.msix.msix_pba_bar) {
			rid = dinfo->cfg.msix.msix_pba_bar;
			ppt->msix.msix_pba_res = bus_alloc_resource_any(
			    ppt->dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);

			if (ppt->msix.msix_pba_res == NULL) {
				ppt_teardown_msix(ppt);
				error = ENOSPC;
				goto out;
			}
			ppt->msix.msix_pba_rid = rid;
		}

		alloced = numvec;
		error = pci_alloc_msix(ppt->dev, &alloced);
		if (error || alloced != numvec) {
			ppt_teardown_msix(ppt);
			if (error == 0)
				error = ENOSPC;
			goto out;
		}
	}

	if (idx >= ppt->msix.num_msgs) {
		error = EINVAL;
		goto out;
	}

	if ((vector_control & PCIM_MSIX_VCTRL_MASK) == 0) {
		/* Tear down the IRQ if it's already set up */
		ppt_teardown_msix_intr(ppt, idx);

		/* Allocate the IRQ resource */
		ppt->msix.cookie[idx] = NULL;
		rid = ppt->msix.startrid + idx;
		ppt->msix.res[idx] = bus_alloc_resource_any(ppt->dev, SYS_RES_IRQ,
							    &rid, RF_ACTIVE);
		if (ppt->msix.res[idx] == NULL) {
			error = ENXIO;
			goto out;
		}

		ppt->msix.arg[idx].pptdev = ppt;
		ppt->msix.arg[idx].efd = *efdp;
		*efdp = NULL;

		/* Setup the MSI-X interrupt */
		error = bus_setup_intr(ppt->dev, ppt->msix.res[idx],
				       INTR_TYPE_MISC | INTR_MPSAFE,
				       NULL, pptintr, &ppt->msix.arg[idx],
				       &ppt->msix.cookie[idx]);
		if (error != 0) {
			bus_release_resource(ppt->dev, SYS_RES_IRQ, rid, ppt->msix.res[idx]);
			ppt->msix.cookie[idx] = NULL;
			ppt->msix.res[idx] = NULL;
			error = ENXIO;
			goto out;
		}
	} else {
		/* Masked, tear it down if it's already been set up */
		ppt_teardown_msix_intr(ppt, idx);
	}
out:
	PPT_UNLOCK();
	return (error);
}

int
ppt_disable_msix(struct nvmm_machine *vm, int bus, int slot, int func)
{
	struct pptdev *ppt;
	int error;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error != 0) {
		PPT_UNLOCK();
		return (error);
	}
	ppt_teardown_msix(ppt);
	PPT_UNLOCK();
	return (0);
}

/*
 * nvmm: turn the legacy line on with an eventfd, or off with none. It opens
 * unmasked.
 */
int
ppt_setup_intx(struct nvmm_machine *vm, int bus, int slot, int func,
	       struct eventfd **efdp)
{
	struct pptdev *ppt;
	device_t dev;
	int error, rid;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error != 0)
		goto out;
	dev = ppt->dev;

	if (*efdp == NULL) {
		ppt_teardown_intx(ppt);
		goto out;
	}
	if (ppt->msi.num_msgs != 0 || ppt->msix.num_msgs != 0) {
		error = EBUSY;
		goto out;
	}
	ppt_teardown_intx(ppt);

	if (pci_get_intpin(dev) == 0) {
		error = EOPNOTSUPP;
		goto out;
	}
	/* PCI 2.3: the disable bit has to follow what is written to it. */
	ppt_intx_mask(dev, false);
	error = ppt_intx_masked(dev) ? EOPNOTSUPP : 0;
	ppt_intx_mask(dev, true);
	if (error == 0 && !ppt_intx_masked(dev))
		error = EOPNOTSUPP;
	if (error != 0)
		goto out;

	rid = 0;
	ppt->intx.res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid,
	    RF_ACTIVE | RF_SHAREABLE);
	if (ppt->intx.res == NULL) {
		error = ENXIO;
		goto out;
	}
	ppt->intx.arg.pptdev = ppt;
	ppt->intx.arg.efd = *efdp;
	*efdp = NULL;

	/* The PCI bus clears the disable bit once the handler is in place. */
	error = bus_setup_intr(dev, ppt->intx.res, INTR_TYPE_MISC | INTR_MPSAFE,
	    pptintx_filter, pptintr, &ppt->intx.arg, &ppt->intx.cookie);
	if (error != 0) {
		ppt->intx.cookie = NULL;
		ppt_teardown_intx(ppt);
	}
out:
	PPT_UNLOCK();
	return (error);
}

/*
 * nvmm: the guest's EOI. If the device still wants service the line goes up
 * again at once, and so does the eventfd.
 */
int
ppt_unmask_intx(struct nvmm_machine *vm, int bus, int slot, int func)
{
	struct pptdev *ppt;
	int error;

	PPT_LOCK();
	error = ppt_find(vm, bus, slot, func, &ppt);
	if (error == 0) {
		if (ppt->intx.res == NULL)
			error = ENXIO;
		else
			ppt_intx_mask(ppt->dev, false);
	}
	PPT_UNLOCK();
	return (error);
}
