/*
 * PCI passthrough for the NVMM accelerator on FreeBSD
 *
 * Copyright (c) 2026 Sarah Chiandotto
 *
 * A PCI device that the host's ppt driver claimed (pptdevs in
 * loader.conf) given to the guest: its config space through /dev/pci, its
 * memory BARs mapped straight into the guest by nvmm (NVMM_IOC_MAP_BAR),
 * the rest of its BARs trapped and forwarded with PCIOCBARIO. nvmm puts
 * the guest's memory in an IOMMU domain when the device is assigned.
 *
 * Like bhyve's usr.sbin/bhyve/pci_passthru.c, in QEMU. MSI and MSI-X are
 * hidden from the guest until interrupts are delivered (FreeBSD NVMM
 * port, PORTING.md section 16, phase P4).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/range.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "system/nvmm.h"

#include <sys/ioctl.h>
#include <sys/pciio.h>
#include <nvmm.h>

#include "nvmm-pt.h"

#define TYPE_NVMM_PCI "nvmm-pci-passthru"
OBJECT_DECLARE_SIMPLE_TYPE(NvmmPciState, NVMM_PCI)

typedef struct NvmmPciBar {
    NvmmPciState *s;
    int nr;
    bool present;
    bool io;
    uint64_t hpa;           /* host address of a memory BAR */
    uint64_t size;
    pcibus_t mapped;        /* guest address nvmm maps it at */
    pcibus_t failed;        /* last address nvmm refused, not retried */
    MemoryRegion mr;
} NvmmPciBar;

struct NvmmPciState {
    PCIDevice parent_obj;

    char *host;             /* "bus:slot.function", hex, like vfio-pci */
    unsigned bus, slot, func;
    int fd;                 /* /dev/pci */
    bool assigned;
    /* 1: the guest sees QEMU's copy of this config byte, not the device */
    uint8_t emulated[PCI_CONFIG_SPACE_SIZE];
    NvmmPciBar bars[PCI_ROM_SLOT];
};

static struct pcisel
nvmm_pci_sel(NvmmPciState *s)
{
    struct pcisel sel = {
        .pc_domain = 0, .pc_bus = s->bus, .pc_dev = s->slot,
        .pc_func = s->func,
    };
    return sel;
}

static uint32_t
nvmm_pci_host_read(NvmmPciState *s, int reg, int width)
{
    struct pci_io pi = {
        .pi_sel = nvmm_pci_sel(s), .pi_reg = reg, .pi_width = width,
    };

    if (ioctl(s->fd, PCIOCREAD, &pi) == -1) {
        return width == 4 ? 0xffffffff : (1u << (width * 8)) - 1;
    }
    return pi.pi_data;
}

static void
nvmm_pci_host_write(NvmmPciState *s, int reg, int width, uint32_t val)
{
    struct pci_io pi = {
        .pi_sel = nvmm_pci_sel(s), .pi_reg = reg, .pi_width = width,
        .pi_data = val,
    };

    if (ioctl(s->fd, PCIOCWRITE, &pi) == -1) {
        warn_report_once("%s: config write at 0x%x: %s", TYPE_NVMM_PCI,
                         reg, strerror(errno));
    }
}

/* Slow path: an access the guest made to a BAR nvmm does not map. */
static uint64_t
nvmm_pci_bar_read(void *opaque, hwaddr addr, unsigned size)
{
    NvmmPciBar *bar = opaque;
    struct pci_bar_ioreq r = {
        .pbi_sel = nvmm_pci_sel(bar->s), .pbi_op = PCIBARIO_READ,
        .pbi_bar = bar->nr, .pbi_offset = addr, .pbi_width = size,
    };

    if (ioctl(bar->s->fd, PCIOCBARIO, &r) == -1) {
        return ~0ULL;
    }
    return r.pbi_value;
}

static void
nvmm_pci_bar_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NvmmPciBar *bar = opaque;
    struct pci_bar_ioreq r = {
        .pbi_sel = nvmm_pci_sel(bar->s), .pbi_op = PCIBARIO_WRITE,
        .pbi_bar = bar->nr, .pbi_offset = addr, .pbi_width = size,
        .pbi_value = val,
    };

    if (ioctl(bar->s->fd, PCIOCBARIO, &r) == -1) {
        warn_report_once("%s: BAR %d write at 0x%" HWADDR_PRIx ": %s",
                         TYPE_NVMM_PCI, bar->nr, addr, strerror(errno));
    }
}

static const MemoryRegionOps nvmm_pci_bar_ops = {
    .read = nvmm_pci_bar_read,
    .write = nvmm_pci_bar_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/*
 * Fast path: a page-aligned memory BAR is mapped by nvmm where the guest
 * placed it, so the guest reaches the device without exits. Called after
 * every config write, as the guest moves or enables BARs.
 */
static void
nvmm_pci_update_bars(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    struct nvmm_machine *mach = nvmm_pt_machine();
    uint64_t page = qemu_real_host_page_size();
    pcibus_t addr;
    int i;

    for (i = 0; i < PCI_ROM_SLOT; i++) {
        NvmmPciBar *bar = &s->bars[i];

        if (!bar->present || bar->io || (bar->size & (page - 1)) != 0 ||
            (bar->hpa & (page - 1)) != 0) {
            continue;
        }
        addr = pci_get_bar_addr(pdev, i);
        if (addr != PCI_BAR_UNMAPPED && (addr & (page - 1)) != 0) {
            addr = PCI_BAR_UNMAPPED;
        }
        if (addr == bar->mapped) {
            continue;
        }
        if (bar->mapped != PCI_BAR_UNMAPPED) {
            if (nvmm_unmap_bar(mach, s->bus, s->slot, s->func, bar->mapped,
                               bar->size) == -1) {
                warn_report("%s: unmap BAR %d: %s", TYPE_NVMM_PCI, i,
                            strerror(errno));
            }
            bar->mapped = PCI_BAR_UNMAPPED;
        }
        if (addr == PCI_BAR_UNMAPPED || addr == bar->failed) {
            continue;
        }
        if (nvmm_map_bar(mach, s->bus, s->slot, s->func, addr, bar->hpa,
                         bar->size) == -1) {
            warn_report("%s: map BAR %d at 0x%" PRIx64 ": %s, trapping it",
                        TYPE_NVMM_PCI, i, (uint64_t)addr, strerror(errno));
            bar->failed = addr;
            continue;
        }
        bar->mapped = addr;
    }
}

static uint32_t
nvmm_pci_config_read(PCIDevice *pdev, uint32_t addr, int len)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    uint32_t val = 0;
    int i, emul = 0;

    for (i = 0; i < len; i++) {
        emul += addr + i >= PCI_CONFIG_SPACE_SIZE || s->emulated[addr + i];
    }
    if (emul == len) {
        return pci_default_read_config(pdev, addr, len);
    }
    if (emul == 0 && (addr & (len - 1)) == 0) {
        return nvmm_pci_host_read(s, addr, len);
    }
    for (i = 0; i < len; i++) {
        uint32_t b = s->emulated[addr + i] ?
            pci_default_read_config(pdev, addr + i, 1) :
            nvmm_pci_host_read(s, addr + i, 1);
        val |= (b & 0xff) << (8 * i);
    }
    return val;
}

static void
nvmm_pci_config_write(PCIDevice *pdev, uint32_t addr, uint32_t val, int len)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    int i, emul = 0;

    for (i = 0; i < len; i++) {
        emul += addr + i >= PCI_CONFIG_SPACE_SIZE || s->emulated[addr + i];
    }
    if (emul == len) {
        pci_default_write_config(pdev, addr, val, len);
    } else if (emul == 0 && (addr & (len - 1)) == 0) {
        nvmm_pci_host_write(s, addr, len, val);
    } else {
        for (i = 0; i < len; i++) {
            uint8_t b = val >> (8 * i);

            if (s->emulated[addr + i]) {
                pci_default_write_config(pdev, addr + i, b, 1);
            } else {
                nvmm_pci_host_write(s, addr + i, 1, b);
            }
        }
    }

    /*
     * The command register is QEMU's (it decides where the BARs are) and
     * the device's: memory, I/O and bus master decoding follow the guest.
     */
    if (ranges_overlap(addr, len, PCI_COMMAND, 2)) {
        uint16_t mask = PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
            PCI_COMMAND_MASTER;
        uint16_t host = nvmm_pci_host_read(s, PCI_COMMAND, 2);
        uint16_t guest = pci_get_word(pdev->config + PCI_COMMAND);

        nvmm_pci_host_write(s, PCI_COMMAND, 2,
                            (host & ~mask) | (guest & mask));
    }
    nvmm_pci_update_bars(s);
}

/*
 * The capability list as the device has it, minus MSI and MSI-X: the
 * guest must not program them before nvmm delivers interrupts (P4).
 */
static void
nvmm_pci_hide_caps(NvmmPciState *s)
{
    uint8_t *config = PCI_DEVICE(s)->config;
    uint8_t prev = PCI_CAPABILITY_LIST, pos;
    int guard = 0;

    if (!(pci_get_word(config + PCI_STATUS) & PCI_STATUS_CAP_LIST)) {
        return;
    }
    pos = config[PCI_CAPABILITY_LIST] & ~3;
    while (pos >= PCI_CONFIG_HEADER_SIZE && guard++ < 48) {
        uint8_t id = config[pos + PCI_CAP_LIST_ID];
        uint8_t next = config[pos + PCI_CAP_LIST_NEXT] & ~3;

        if (id == PCI_CAP_ID_MSI || id == PCI_CAP_ID_MSIX) {
            config[prev] = next;
            s->emulated[prev] = 1;
            memset(s->emulated + pos, 1,
                   MIN(id == PCI_CAP_ID_MSIX ? PCI_CAP_MSIX_SIZEOF : 24,
                       PCI_CONFIG_SPACE_SIZE - pos));
        } else {
            prev = pos + PCI_CAP_LIST_NEXT;
        }
        pos = next;
    }
}

static void
nvmm_pci_register_bars(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    int i;

    /* The host's addresses never reach the guest; empty BARs read 0. */
    memset(pdev->config + PCI_BASE_ADDRESS_0, 0, 4 * PCI_ROM_SLOT);
    for (i = 0; i < PCI_ROM_SLOT; i++) {
        NvmmPciBar *bar = &s->bars[i];
        int reg = PCI_BASE_ADDRESS_0 + 4 * i;
        struct pci_bar_io bio = { .pbi_sel = nvmm_pci_sel(s), .pbi_reg = reg };
        uint32_t lo = nvmm_pci_host_read(s, reg, 4);
        uint8_t type;
        char *name;

        bar->s = s;
        bar->nr = i;
        bar->mapped = PCI_BAR_UNMAPPED;
        bar->failed = PCI_BAR_UNMAPPED;
        if (ioctl(s->fd, PCIOCGETBAR, &bio) == -1 || bio.pbi_length == 0) {
            continue;
        }
        bar->present = true;
        bar->io = lo & PCI_BASE_ADDRESS_SPACE_IO;
        bar->size = bio.pbi_length;
        if (bar->io) {
            type = PCI_BASE_ADDRESS_SPACE_IO;
        } else {
            type = lo & (PCI_BASE_ADDRESS_MEM_TYPE_MASK |
                         PCI_BASE_ADDRESS_MEM_PREFETCH);
            bar->hpa = bio.pbi_base & PCI_BASE_ADDRESS_MEM_MASK;
        }
        name = g_strdup_printf("%s-bar%d", TYPE_NVMM_PCI, i);
        memory_region_init_io(&bar->mr, OBJECT(s), &nvmm_pci_bar_ops, bar,
                              name, bar->size);
        g_free(name);
        pci_register_bar(pdev, i, type, &bar->mr);
        if (type & PCI_BASE_ADDRESS_MEM_TYPE_64) {
            i++;
        }
    }
}

static void
nvmm_pci_realize(PCIDevice *pdev, Error **errp)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    int off;

    s->fd = -1;
    if (!nvmm_enabled()) {
        error_setg(errp, "%s needs -accel nvmm", TYPE_NVMM_PCI);
        return;
    }
    if (s->host == NULL ||
        sscanf(s->host, "%x:%x.%x", &s->bus, &s->slot, &s->func) != 3 ||
        s->bus > 255 || s->slot > 31 || s->func > 7) {
        error_setg(errp, "%s: host=bus:slot.function (hex), like 01:00.0",
                   TYPE_NVMM_PCI);
        return;
    }
    s->fd = open("/dev/pci", O_RDWR | O_CLOEXEC);
    if (s->fd == -1) {
        error_setg_errno(errp, errno, "%s: open /dev/pci", TYPE_NVMM_PCI);
        return;
    }
    if ((nvmm_pci_host_read(s, PCI_VENDOR_ID, 2) & 0xffff) == 0xffff) {
        error_setg(errp, "%s: no device at %s", TYPE_NVMM_PCI, s->host);
        goto fail;
    }
    if (nvmm_assign_device(nvmm_pt_machine(), s->bus, s->slot,
                           s->func) == -1) {
        error_setg_errno(errp, errno, "%s: assign %s (is it in pptdevs?)",
                         TYPE_NVMM_PCI, s->host);
        goto fail;
    }
    s->assigned = true;

    for (off = 0; off < PCI_CONFIG_SPACE_SIZE; off += 4) {
        pci_set_long(pdev->config + off, nvmm_pci_host_read(s, off, 4));
    }
    memset(s->emulated, 0, sizeof(s->emulated));
    memset(s->emulated, 1, PCI_CONFIG_HEADER_SIZE);
    pci_set_long(pdev->config + PCI_ROM_ADDRESS, 0);
    nvmm_pci_hide_caps(s);
    nvmm_pci_register_bars(s);
    return;

fail:
    close(s->fd);
    s->fd = -1;
}

static void
nvmm_pci_exit(PCIDevice *pdev)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    int i;

    for (i = 0; i < PCI_ROM_SLOT; i++) {
        NvmmPciBar *bar = &s->bars[i];

        if (bar->present && bar->mapped != PCI_BAR_UNMAPPED) {
            nvmm_unmap_bar(nvmm_pt_machine(), s->bus, s->slot, s->func,
                           bar->mapped, bar->size);
            bar->mapped = PCI_BAR_UNMAPPED;
        }
    }
    if (s->assigned) {
        nvmm_unassign_device(nvmm_pt_machine(), s->bus, s->slot, s->func);
        s->assigned = false;
    }
    if (s->fd != -1) {
        close(s->fd);
        s->fd = -1;
    }
}

static const Property nvmm_pci_properties[] = {
    DEFINE_PROP_STRING("host", NvmmPciState, host),
};

static void
nvmm_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = nvmm_pci_realize;
    k->exit = nvmm_pci_exit;
    k->config_read = nvmm_pci_config_read;
    k->config_write = nvmm_pci_config_write;
    dc->desc = "PCI passthrough of a ppt device with NVMM (FreeBSD)";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, nvmm_pci_properties);
}

static const TypeInfo nvmm_pci_info = {
    .name          = TYPE_NVMM_PCI,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NvmmPciState),
    .class_init    = nvmm_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void
nvmm_pci_register_types(void)
{
    type_register_static(&nvmm_pci_info);
}

type_init(nvmm_pci_register_types)
