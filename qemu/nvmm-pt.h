/*
 * PCI passthrough for the NVMM accelerator on FreeBSD
 *
 * Copyright (c) 2026 Sarah Chiandotto
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef NVMM_PT_H
#define NVMM_PT_H

struct nvmm_machine;

/* The machine nvmm-all.c created, for nvmm-pci-passthru. */
struct nvmm_machine *nvmm_pt_machine(void);

#endif
