# Out-of-tree build of nvmm.ko against the kernel sources in SYSDIR
# (default /usr/src/sys, which must match the running kernel).

.PATH: ${.CURDIR}/../../dev/nvmm ${.CURDIR}/../../dev/nvmm/x86
.PATH: ${.CURDIR}/../../dev/nvmm/x86/iommu

KMOD=	nvmm
SRCS=	nvmm.c nvmm_freebsd.c
SRCS+=	nvmm_x86.c nvmm_x86_vmx.c nvmm_x86_vmxfunc.S
SRCS+=	nvmm_x86_svm.c nvmm_x86_svmfunc.S
# <x86/apicvar.h> pulls in <sys/bus.h>, which wants the generated headers.
SRCS+=	bus_if.h device_if.h

# PCI passthrough (PORTING.md section 16): bhyve's IOMMU drivers and ppt,
# imported from FreeBSD 15.1, and their glue.
SRCS+=	iommu.c vtd.c amdvi_hw.c amdviiommu.c ivrs_drv.c ppt.c nvmm_pt.c
SRCS+=	ivhd_if.c ivhd_if.h
SRCS+=	acpi_if.h pci_if.h pcib_if.h opt_acpi.h

# Test build only (PORTING.md, decision P4-1): make -DNVMM_DEBUG adds the
# NVMM_IOC_DEBUG_GPA request used by tools/nvmmtest.
.if defined(NVMM_DEBUG)
CFLAGS+=	-DNVMM_DEBUG
.endif

# <dev/nvmm/...> must resolve to this tree, not to SYSDIR.
CFLAGS+=	-I${.CURDIR}/../..

.include <bsd.kmod.mk>
