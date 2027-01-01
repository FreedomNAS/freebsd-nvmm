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
 * QEMU's: the guest programs emulated capabilities and table, nvmm sets
 * the host vectors up, and each host interrupt signals an eventfd that
 * becomes the guest's MSI here. With both off the device's legacy line
 * (INTx) is used: nvmm masks it at each interrupt, and the guest's EOI,
 * which the interrupt controllers report, opens it again. (FreeBSD NVMM
 * port, PORTING.md section 16.)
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
#include "hw/pci/pci_bus.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "qemu/event_notifier.h"
#include "qemu/main-loop.h"
#include "hw/core/qdev-properties.h"
#include "hw/intc/i8259.h"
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
    uint64_t hole_lo;       /* MSI-X table and PBA pages: always trapped */
    uint64_t hole_hi;
    MemoryRegion mr;
} NvmmPciBar;

typedef struct NvmmPciVector {
    NvmmPciState *s;
    unsigned nr;
    bool msix;
    bool ready;             /* notifier initialized, fd handler set */
    bool seen;              /* x-debug: first interrupt reported */
    EventNotifier ev;
} NvmmPciVector;

struct NvmmPciState {
    PCIDevice parent_obj;

    char *host;             /* "bus:slot.function", hex, like vfio-pci */
    bool debug;             /* x-debug: report interrupt set-up */
    unsigned bus, slot, func;
    int fd;                 /* /dev/pci */
    bool assigned;
    /* 1: the guest sees QEMU's copy of this config byte, not the device */
    uint8_t emulated[PCIE_CONFIG_SPACE_SIZE];
    NvmmPciBar bars[PCI_ROM_SLOT];

    uint8_t msi_cap;        /* config offsets, 0 when absent */
    uint8_t msix_cap;
    unsigned msi_on;        /* MSI vectors nvmm has set up */
    bool msix_on;
    NvmmPciVector msi[NVMM_PT_MAX_MSI];
    unsigned msix_entries;
    NvmmPciVector *msix;
    int msix_table_bar, msix_pba_bar;
    uint32_t msix_table_off, msix_pba_off;

    bool intx_on;           /* nvmm has the host's line set up */
    bool intx_pending;      /* guest's line up, host's masked */
    bool intx_seen;         /* x-debug: first interrupt reported */
    EventNotifier intx_ev;
    Notifier intx_resample;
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
 * A BAR is mapped in at most two pieces, around the pages of the MSI-X
 * table and PBA, which stay trapped so that QEMU emulates them.
 */
static bool
nvmm_pci_bar_pieces(NvmmPciState *s, NvmmPciBar *bar, pcibus_t addr,
                    bool map)
{
    struct nvmm_machine *mach = nvmm_pt_machine();
    uint64_t off[2] = { 0, bar->hole_hi };
    uint64_t len[2] = { bar->hole_lo, bar->size - bar->hole_hi };
    int i, done = 0;

    if (bar->hole_hi == 0) {
        len[0] = bar->size;
        len[1] = 0;
    }
    for (i = 0; i < 2; i++) {
        if (len[i] == 0) {
            continue;
        }
        if (map) {
            if (nvmm_map_bar(mach, s->bus, s->slot, s->func, addr + off[i],
                             bar->hpa + off[i], len[i]) == -1) {
                int saved = errno;

                if (done) {
                    nvmm_unmap_bar(mach, s->bus, s->slot, s->func, addr,
                                   len[0]);
                }
                errno = saved;
                return false;
            }
            done++;
        } else if (nvmm_unmap_bar(mach, s->bus, s->slot, s->func,
                                  addr + off[i], len[i]) == -1) {
            warn_report("%s: unmap BAR %d: %s", TYPE_NVMM_PCI, bar->nr,
                        strerror(errno));
        }
    }
    return true;
}

/*
 * Fast path: a page-aligned memory BAR is mapped by nvmm where the guest
 * placed it, so the guest reaches the device without exits. Called after
 * every config write, as the guest moves or enables BARs.
 */
static void
nvmm_pci_update_bars(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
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
            nvmm_pci_bar_pieces(s, bar, bar->mapped, false);
            bar->mapped = PCI_BAR_UNMAPPED;
        }
        if (addr == PCI_BAR_UNMAPPED || addr == bar->failed) {
            continue;
        }
        if (!nvmm_pci_bar_pieces(s, bar, addr, true)) {
            warn_report("%s: map BAR %d at 0x%" PRIx64 ": %s, trapping it",
                        TYPE_NVMM_PCI, i, (uint64_t)addr, strerror(errno));
            bar->failed = addr;
            continue;
        }
        bar->mapped = addr;
    }
}

/* A host interrupt came through nvmm: the guest's MSI or MSI-X message. */
static void
nvmm_pci_vector_event(void *opaque)
{
    NvmmPciVector *v = opaque;
    PCIDevice *pdev = PCI_DEVICE(v->s);

    if (!event_notifier_test_and_clear(&v->ev)) {
        return;
    }
    if (v->s->debug && !v->seen) {
        v->seen = true;
        info_report("%s: first %s interrupt on vector %u%s", TYPE_NVMM_PCI,
                    v->msix ? "MSI-X" : "MSI", v->nr,
                    v->msix && msix_is_masked(pdev, v->nr) ? " (masked)" : "");
    }
    if (v->msix) {
        msix_notify(pdev, v->nr);
    } else {
        msi_notify(pdev, v->nr);
    }
}

static int
nvmm_pci_vector_ready(NvmmPciState *s, NvmmPciVector *v)
{
    int ret;

    if (v->ready) {
        return 0;
    }
    ret = event_notifier_init(&v->ev, 0);
    if (ret < 0) {
        return ret;
    }
    qemu_set_fd_handler(event_notifier_get_fd(&v->ev), nvmm_pci_vector_event,
                        NULL, v);
    v->ready = true;
    return 0;
}

static void
nvmm_pci_vector_free(NvmmPciVector *v)
{
    if (!v->ready) {
        return;
    }
    qemu_set_fd_handler(event_notifier_get_fd(&v->ev), NULL, NULL, NULL);
    event_notifier_cleanup(&v->ev);
    v->ready = false;
}

/* The device pulled its line: it is masked now, raise the guest's. */
static void
nvmm_pci_intx_event(void *opaque)
{
    NvmmPciState *s = opaque;

    if (!event_notifier_test_and_clear(&s->intx_ev) || !s->intx_on) {
        return;
    }
    if (s->debug && !s->intx_seen) {
        s->intx_seen = true;
        info_report("%s: first INTx interrupt", TYPE_NVMM_PCI);
    }
    s->intx_pending = true;
    pci_irq_assert(PCI_DEVICE(s));
}

/*
 * The guest ended a level-triggered interrupt or opened a line: lower ours
 * and let the device raise it again if it still has something. It may have
 * been another device's, which costs an extra round and nothing else.
 */
static void
nvmm_pci_intx_resample(Notifier *n, void *data)
{
    NvmmPciState *s = container_of(n, NvmmPciState, intx_resample);

    if (!s->intx_pending) {
        return;
    }
    s->intx_pending = false;
    pci_irq_deassert(PCI_DEVICE(s));
    if (nvmm_unmask_intx(nvmm_pt_machine(), s->bus, s->slot,
                         s->func) == -1) {
        warn_report_once("%s: unmask INTx: %s", TYPE_NVMM_PCI,
                         strerror(errno));
    }
}

static int
nvmm_pci_intx_start(NvmmPciState *s)
{
    if (s->intx_on || PCI_DEVICE(s)->config[PCI_INTERRUPT_PIN] == 0) {
        return 0;
    }
    if (nvmm_setup_intx(nvmm_pt_machine(), s->bus, s->slot, s->func,
                        event_notifier_get_fd(&s->intx_ev)) == -1) {
        return -errno;
    }
    s->intx_on = true;
    if (s->debug) {
        info_report("%s: INTx on", TYPE_NVMM_PCI);
    }
    return 0;
}

static void
nvmm_pci_intx_stop(NvmmPciState *s)
{
    if (!s->intx_on) {
        return;
    }
    nvmm_setup_intx(nvmm_pt_machine(), s->bus, s->slot, s->func, -1);
    s->intx_on = false;
    event_notifier_test_and_clear(&s->intx_ev);
    if (s->intx_pending) {
        s->intx_pending = false;
        pci_irq_deassert(PCI_DEVICE(s));
    }
    if (s->debug) {
        info_report("%s: INTx off", TYPE_NVMM_PCI);
    }
}

/* After a config write: the line is on when MSI and MSI-X are not. */
static void
nvmm_pci_update_intx(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    int ret;

    if (msi_enabled(pdev) || msix_enabled(pdev)) {
        return;
    }
    ret = nvmm_pci_intx_start(s);
    if (ret < 0) {
        warn_report_once("%s: INTx: %s", TYPE_NVMM_PCI, strerror(-ret));
    }
}

/*
 * MSI: the guest enables it, or changes how many vectors it uses; nvmm
 * takes them all at once. The address and data stay in QEMU's copy.
 */
static void
nvmm_pci_update_msi(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    unsigned want = msi_enabled(pdev) ? msi_nr_vectors_allocated(pdev) : 0;
    int fds[NVMM_PT_MAX_MSI];
    unsigned i;

    want = MIN(want, NVMM_PT_MAX_MSI);
    if (want == s->msi_on) {
        return;
    }
    if (s->msi_on) {
        nvmm_setup_msi(nvmm_pt_machine(), s->bus, s->slot, s->func, 0, NULL);
        s->msi_on = 0;
    }
    if (want == 0) {
        return;
    }
    for (i = 0; i < want; i++) {
        if (nvmm_pci_vector_ready(s, &s->msi[i]) < 0) {
            warn_report("%s: no eventfd for MSI %u", TYPE_NVMM_PCI, i);
            return;
        }
        fds[i] = event_notifier_get_fd(&s->msi[i].ev);
    }
    nvmm_pci_intx_stop(s);
    if (nvmm_setup_msi(nvmm_pt_machine(), s->bus, s->slot, s->func, want,
                       fds) == -1) {
        warn_report("%s: MSI with %u vectors: %s", TYPE_NVMM_PCI, want,
                    strerror(errno));
        return;
    }
    s->msi_on = want;
    if (s->debug) {
        info_report("%s: MSI with %u vectors on", TYPE_NVMM_PCI, want);
    }
}

static int
nvmm_pci_msix_use(PCIDevice *pdev, unsigned int vector, MSIMessage msg)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    NvmmPciVector *v = &s->msix[vector];
    int ret;

    ret = nvmm_pci_vector_ready(s, v);
    if (ret < 0) {
        return ret;
    }
    if (nvmm_setup_msix(nvmm_pt_machine(), s->bus, s->slot, s->func, vector,
                        event_notifier_get_fd(&v->ev), false) == -1) {
        warn_report("%s: MSI-X vector %u: %s", TYPE_NVMM_PCI, vector,
                    strerror(errno));
        return -errno;
    }
    if (s->debug) {
        info_report("%s: MSI-X vector %u on, address 0x%" PRIx64
                    " data 0x%x", TYPE_NVMM_PCI, vector, msg.address,
                    msg.data);
    }
    return 0;
}

static void
nvmm_pci_msix_release(PCIDevice *pdev, unsigned int vector)
{
    NvmmPciState *s = NVMM_PCI(pdev);

    nvmm_setup_msix(nvmm_pt_machine(), s->bus, s->slot, s->func, vector, -1,
                    true);
    if (s->debug) {
        info_report("%s: MSI-X vector %u off", TYPE_NVMM_PCI, vector);
    }
}

/*
 * MSI-X: on enable QEMU calls back for every unmasked vector, and again as
 * the guest masks and unmasks them; nvmm sets each host vector up.
 */
static void
nvmm_pci_update_msix(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    bool want = msix_enabled(pdev);

    if (want == s->msix_on) {
        return;
    }
    if (s->debug) {
        info_report("%s: MSI-X %s", TYPE_NVMM_PCI, want ? "enabled" : "disabled");
    }
    if (want) {
        nvmm_pci_intx_stop(s);
        s->msix_on = true;
        if (msix_set_vector_notifiers(pdev, nvmm_pci_msix_use,
                                      nvmm_pci_msix_release, NULL) < 0) {
            warn_report("%s: MSI-X vectors not set up", TYPE_NVMM_PCI);
        }
    } else {
        msix_unset_vector_notifiers(pdev);
        nvmm_disable_msix(nvmm_pt_machine(), s->bus, s->slot, s->func);
        s->msix_on = false;
    }
}

/* Device reset or exit: no host vectors, whatever QEMU's copy says. */
static void
nvmm_pci_stop_interrupts(NvmmPciState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);

    if (s->msix_on) {
        msix_unset_vector_notifiers(pdev);
        nvmm_disable_msix(nvmm_pt_machine(), s->bus, s->slot, s->func);
        s->msix_on = false;
    }
    if (s->msi_on) {
        nvmm_setup_msi(nvmm_pt_machine(), s->bus, s->slot, s->func, 0, NULL);
        s->msi_on = 0;
    }
    nvmm_pci_intx_stop(s);
}

static uint32_t
nvmm_pci_config_read(PCIDevice *pdev, uint32_t addr, int len)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    uint32_t val = 0;
    int i, emul = 0;

    for (i = 0; i < len; i++) {
        emul += addr + i >= PCIE_CONFIG_SPACE_SIZE || s->emulated[addr + i];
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
        emul += addr + i >= PCIE_CONFIG_SPACE_SIZE || s->emulated[addr + i];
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
    if (s->msi_cap && ranges_overlap(addr, len, s->msi_cap, 24)) {
        nvmm_pci_update_msi(s);
    }
    if (s->msix_cap && ranges_overlap(addr, len, s->msix_cap,
                                      PCI_CAP_MSIX_SIZEOF)) {
        nvmm_pci_update_msix(s);
    }
    nvmm_pci_update_intx(s);
}

static unsigned
nvmm_pci_msi_size(uint16_t flags)
{
    return PCI_MSI_DATA_32 + 2 + (flags & PCI_MSI_FLAGS_64BIT ? 4 : 0) +
        (flags & PCI_MSI_FLAGS_MASKBIT ? 10 : 0);
}

/*
 * The capability list as the device has it, minus MSI and MSI-X, whose
 * places are kept: QEMU's emulated ones go back there (msi_init,
 * msix_init), so the guest never writes the device's own.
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
            unsigned size = id == PCI_CAP_ID_MSIX ? PCI_CAP_MSIX_SIZEOF :
                nvmm_pci_msi_size(pci_get_word(config + pos + PCI_MSI_FLAGS));

            if (id == PCI_CAP_ID_MSI) {
                s->msi_cap = pos;
            } else {
                s->msix_cap = pos;
            }
            config[prev] = next;
            s->emulated[prev] = 1;
            memset(s->emulated + pos, 1,
                   MIN(size, PCI_CONFIG_SPACE_SIZE - pos));
        } else {
            prev = pos + PCI_CAP_LIST_NEXT;
        }
        pos = next;
    }
}

static bool
nvmm_pci_ext_hidden(uint16_t id)
{
    /*
     * SR-IOV: virtual functions the guest cannot own. ARI: function
     * numbers past the one function the guest has. Resizable BAR: a size
     * change under QEMU's mapping.
     */
    return id == PCI_EXT_CAP_ID_SRIOV || id == PCI_EXT_CAP_ID_ARI ||
        id == PCI_EXT_CAP_ID_REBAR;
}

/*
 * The extended capabilities of a PCIe device: read and written on the
 * device, their headers QEMU's so the chain skips the hidden ones. The
 * chain must start at 0x100; when its first capability is hidden, a null
 * header there points to the first one kept.
 */
static void
nvmm_pci_ext_caps(NvmmPciState *s)
{
    uint8_t *config = PCI_DEVICE(s)->config;
    uint16_t all[(PCIE_CONFIG_SPACE_SIZE - PCI_CONFIG_SPACE_SIZE) / 4];
    uint16_t kept[ARRAY_SIZE(all)];
    unsigned nall = 0, nkept = 0, i, j;
    uint16_t pos = PCI_CONFIG_SPACE_SIZE;
    int off;

    memset(s->emulated + PCI_CONFIG_SPACE_SIZE, 1,
           PCIE_CONFIG_SPACE_SIZE - PCI_CONFIG_SPACE_SIZE);
    memset(config + PCI_CONFIG_SPACE_SIZE, 0,
           PCIE_CONFIG_SPACE_SIZE - PCI_CONFIG_SPACE_SIZE);
    if (!pci_is_express(PCI_DEVICE(s))) {
        return;
    }
    for (off = PCI_CONFIG_SPACE_SIZE; off < PCIE_CONFIG_SPACE_SIZE; off += 4) {
        pci_set_long(config + off, nvmm_pci_host_read(s, off, 4));
    }
    while (pos >= PCI_CONFIG_SPACE_SIZE && pos < PCIE_CONFIG_SPACE_SIZE &&
           nall < ARRAY_SIZE(all)) {
        uint32_t header = pci_get_long(config + pos);

        if (header == 0 || header == 0xffffffff) {
            break;
        }
        for (i = 0; i < nall && all[i] != pos; i++) {
        }
        if (i < nall) {
            break;
        }
        all[nall++] = pos;
        if (!nvmm_pci_ext_hidden(PCI_EXT_CAP_ID(header))) {
            kept[nkept++] = pos;
        }
        pos = PCI_EXT_CAP_NEXT(header) & ~3;
    }

    for (i = 0; i < nall; i++) {
        uint16_t end = PCIE_CONFIG_SPACE_SIZE;
        bool hidden = true;

        for (j = 0; j < nall; j++) {
            if (all[j] > all[i] && all[j] < end) {
                end = all[j];
            }
        }
        for (j = 0; j < nkept; j++) {
            hidden &= kept[j] != all[i];
        }
        if (hidden) {
            memset(config + all[i], 0, end - all[i]);
        } else {
            memset(s->emulated + all[i] + 4, 0, end - all[i] - 4);
        }
    }
    for (i = 0; i < nkept; i++) {
        uint32_t header = pci_get_long(config + kept[i]) & 0xfffff;
        uint16_t next = i + 1 < nkept ? kept[i + 1] : 0;

        pci_set_long(config + kept[i], header | (uint32_t)next << 20);
    }
    if (nkept && kept[0] != PCI_CONFIG_SPACE_SIZE) {
        pci_set_long(config + PCI_CONFIG_SPACE_SIZE, (uint32_t)kept[0] << 20);
    }
    if (s->debug) {
        info_report("%s: %u extended capabilities, %u kept", TYPE_NVMM_PCI,
                    nall, nkept);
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

/* Whether the device's own capability list has id. */
static bool
pci_find_capability_host(const uint8_t *config, uint8_t id)
{
    uint8_t pos;
    int guard = 0;

    if (!(pci_get_word(config + PCI_STATUS) & PCI_STATUS_CAP_LIST)) {
        return false;
    }
    pos = config[PCI_CAPABILITY_LIST] & ~3;
    while (pos >= PCI_CONFIG_HEADER_SIZE && guard++ < 48) {
        if (config[pos + PCI_CAP_LIST_ID] == id) {
            return true;
        }
        pos = config[pos + PCI_CAP_LIST_NEXT] & ~3;
    }
    return false;
}

static void
nvmm_pci_hole(NvmmPciBar *bar, uint64_t start, uint64_t len)
{
    uint64_t page = qemu_real_host_page_size();
    uint64_t lo = QEMU_ALIGN_DOWN(start, page);
    uint64_t hi = MIN(QEMU_ALIGN_UP(start + len, page), bar->size);

    if (bar->hole_hi == 0) {
        bar->hole_lo = lo;
        bar->hole_hi = hi;
    } else {
        bar->hole_lo = MIN(bar->hole_lo, lo);
        bar->hole_hi = MAX(bar->hole_hi, hi);
    }
}

/*
 * QEMU's MSI and MSI-X where the device has them, sized as the device's:
 * host holds the config space as read from the device.
 */
static void
nvmm_pci_setup_interrupts(NvmmPciState *s, const uint8_t *host)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    Error *err = NULL;

    if (s->msi_cap) {
        uint8_t pos = s->msi_cap;
        uint16_t flags = pci_get_word(host + pos + PCI_MSI_FLAGS);
        unsigned nr = 1u << ((flags & PCI_MSI_FLAGS_QMASK) >> 1);
        unsigned i;

        memset(pdev->config + pos, 0, nvmm_pci_msi_size(flags));
        if (msi_init(pdev, pos, MIN(nr, NVMM_PT_MAX_MSI),
                     flags & PCI_MSI_FLAGS_64BIT,
                     flags & PCI_MSI_FLAGS_MASKBIT, &err) < 0) {
            warn_reportf_err(err, "%s: no MSI: ", TYPE_NVMM_PCI);
            err = NULL;
            s->msi_cap = 0;
        }
        for (i = 0; i < NVMM_PT_MAX_MSI; i++) {
            s->msi[i].s = s;
            s->msi[i].nr = i;
        }
    }
    if (s->msix_cap) {
        uint8_t pos = s->msix_cap;
        uint16_t ctrl = pci_get_word(host + pos + PCI_MSIX_FLAGS);
        uint32_t table = pci_get_long(host + pos + PCI_MSIX_TABLE);
        uint32_t pba = pci_get_long(host + pos + PCI_MSIX_PBA);
        NvmmPciBar *tbar, *pbar;
        unsigned i;

        s->msix_entries = (ctrl & PCI_MSIX_FLAGS_QSIZE) + 1;
        s->msix_table_bar = table & PCI_MSIX_FLAGS_BIRMASK;
        s->msix_table_off = table & ~PCI_MSIX_FLAGS_BIRMASK;
        s->msix_pba_bar = pba & PCI_MSIX_FLAGS_BIRMASK;
        s->msix_pba_off = pba & ~PCI_MSIX_FLAGS_BIRMASK;
        tbar = &s->bars[s->msix_table_bar];
        pbar = &s->bars[s->msix_pba_bar];
        memset(pdev->config + pos, 0, PCI_CAP_MSIX_SIZEOF);
        if (s->msix_table_bar >= PCI_ROM_SLOT ||
            s->msix_pba_bar >= PCI_ROM_SLOT || !tbar->present || tbar->io ||
            !pbar->present || pbar->io ||
            msix_init(pdev, s->msix_entries, &tbar->mr, s->msix_table_bar,
                      s->msix_table_off, &pbar->mr, s->msix_pba_bar,
                      s->msix_pba_off, pos, &err) < 0) {
            if (err) {
                warn_reportf_err(err, "%s: no MSI-X: ", TYPE_NVMM_PCI);
            } else {
                warn_report("%s: no MSI-X: table or PBA not in a memory BAR",
                            TYPE_NVMM_PCI);
            }
            s->msix_cap = 0;
            return;
        }
        nvmm_pci_hole(tbar, s->msix_table_off,
                      s->msix_entries * PCI_MSIX_ENTRY_SIZE);
        nvmm_pci_hole(pbar, s->msix_pba_off,
                      QEMU_ALIGN_UP(s->msix_entries, 64) / 8);
        s->msix = g_new0(NvmmPciVector, s->msix_entries);
        for (i = 0; i < s->msix_entries; i++) {
            s->msix[i].s = s;
            s->msix[i].nr = i;
            s->msix[i].msix = true;
            /* msix_notify() drops vectors nobody declared in use. */
            msix_vector_use(pdev, i);
        }
    }
}

/* The guest's pin is the device's, when nvmm can take its line. */
static void
nvmm_pci_setup_intx(NvmmPciState *s, uint8_t pin)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    int ret;

    pdev->config[PCI_INTERRUPT_PIN] = 0;
    pdev->config[PCI_INTERRUPT_LINE] = 0;
    if (pin == 0 || pin > PCI_NUM_PINS) {
        return;
    }
    ret = event_notifier_init(&s->intx_ev, 0);
    if (ret == 0) {
        pdev->config[PCI_INTERRUPT_PIN] = pin;
        ret = nvmm_pci_intx_start(s);
        if (ret < 0) {
            pdev->config[PCI_INTERRUPT_PIN] = 0;
            event_notifier_cleanup(&s->intx_ev);
        }
    }
    if (ret < 0) {
        warn_report("%s: no INTx: %s", TYPE_NVMM_PCI, strerror(-ret));
        return;
    }
    qemu_set_fd_handler(event_notifier_get_fd(&s->intx_ev),
                        nvmm_pci_intx_event, NULL, s);
    s->intx_resample.notify = nvmm_pci_intx_resample;
    pic_add_resample_notifier(&s->intx_resample);
}

static void
nvmm_pci_realize(PCIDevice *pdev, Error **errp)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    uint8_t host[PCI_CONFIG_SPACE_SIZE];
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
        pci_set_long(host + off, nvmm_pci_host_read(s, off, 4));
    }
    memcpy(pdev->config, host, PCI_CONFIG_SPACE_SIZE);

    /*
     * PCI Express only behind a port of an express bus (q35's
     * pcie-root-port), and only for a PCIe device; on the root bus or on
     * pc it is a conventional device that keeps its PCIe capability, as
     * the guest saw it on pc.
     */
    if (!pci_find_capability_host(host, PCI_CAP_ID_EXP) ||
        !pci_bus_is_express(pci_get_bus(pdev)) ||
        pci_bus_is_root(pci_get_bus(pdev))) {
        pdev->cap_present &= ~QEMU_PCI_CAP_EXPRESS;
    }
    memset(s->emulated, 0, sizeof(s->emulated));
    memset(s->emulated, 1, PCI_CONFIG_HEADER_SIZE);
    pci_set_long(pdev->config + PCI_ROM_ADDRESS, 0);
    nvmm_pci_hide_caps(s);
    nvmm_pci_ext_caps(s);
    nvmm_pci_register_bars(s);
    nvmm_pci_setup_interrupts(s, host);
    nvmm_pci_setup_intx(s, host[PCI_INTERRUPT_PIN]);
    return;

fail:
    close(s->fd);
    s->fd = -1;
}

static void
nvmm_pci_exit(PCIDevice *pdev)
{
    NvmmPciState *s = NVMM_PCI(pdev);
    unsigned i;

    if (s->assigned) {
        nvmm_pci_stop_interrupts(s);
    }
    if (s->intx_resample.notify) {
        notifier_remove(&s->intx_resample);
        s->intx_resample.notify = NULL;
        qemu_set_fd_handler(event_notifier_get_fd(&s->intx_ev), NULL, NULL,
                            NULL);
        event_notifier_cleanup(&s->intx_ev);
    }
    if (s->msix_cap) {
        msix_unuse_all_vectors(pdev);
        msix_uninit(pdev, &s->bars[s->msix_table_bar].mr,
                    &s->bars[s->msix_pba_bar].mr);
        for (i = 0; i < s->msix_entries; i++) {
            nvmm_pci_vector_free(&s->msix[i]);
        }
        g_free(s->msix);
        s->msix = NULL;
    }
    if (s->msi_cap) {
        msi_uninit(pdev);
        for (i = 0; i < NVMM_PT_MAX_MSI; i++) {
            nvmm_pci_vector_free(&s->msi[i]);
        }
    }
    for (i = 0; i < PCI_ROM_SLOT; i++) {
        NvmmPciBar *bar = &s->bars[i];

        if (bar->present && bar->mapped != PCI_BAR_UNMAPPED) {
            nvmm_pci_bar_pieces(s, bar, bar->mapped, false);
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

static void
nvmm_pci_reset(DeviceState *dev)
{
    NvmmPciState *s = NVMM_PCI(dev);

    if (s->assigned) {
        nvmm_pci_stop_interrupts(s);
        nvmm_pci_intx_start(s);
    }
}

static const Property nvmm_pci_properties[] = {
    DEFINE_PROP_STRING("host", NvmmPciState, host),
    DEFINE_PROP_BOOL("x-debug", NvmmPciState, debug, false),
};

/* Sized as express before realize, like vfio-pci; realize may undo it. */
static void
nvmm_pci_instance_init(Object *obj)
{
    PCI_DEVICE(obj)->cap_present |= QEMU_PCI_CAP_EXPRESS;
}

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
    device_class_set_legacy_reset(dc, nvmm_pci_reset);
    device_class_set_props(dc, nvmm_pci_properties);
}

static const TypeInfo nvmm_pci_info = {
    .name          = TYPE_NVMM_PCI,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NvmmPciState),
    .instance_init = nvmm_pci_instance_init,
    .class_init    = nvmm_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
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
