# freebsd-nvmm

NVMM, the NetBSD Virtual Machine Monitor, ported to FreeBSD 15.1 (amd64) as a
loadable kernel module. With the patched QEMU in this repository it runs
hardware-accelerated virtual machines on Intel (VMX with EPT) and AMD (SVM with
nested paging) processors, and it can hand PCI devices to a guest through the
IOMMU (Intel VT-d, AMD-Vi).

It is developed for [FreedomNAS](https://github.com/FreedomNAS), whose virtual
machines module uses QEMU on every edition: KVM on Linux, NVMM on FreeBSD.

## Status

| Area | State |
|---|---|
| Intel VMX backend | Works. Verified on an i5-4440 (Haswell). |
| AMD SVM backend | Works. Verified on a Ryzen 7 3700U (Zen+). |
| libnvmm, `nvmmctl(8)`, NetBSD's libnvmm tests | Built and passing on FreeBSD. |
| QEMU with NVMM acceleration | Alpine Linux and Debian guests boot, with several vCPUs and UEFI (OVMF). |
| PCI passthrough | Works on Intel VT-d and AMD-Vi, `pc` and `q35` machines, MSI and MSI-X. |

All testing is done on real hardware, never in nested virtual machines.
The module refuses to load when bhyve's `vmm.ko` is loaded, and the other way
round: only one hypervisor can own the CPU's virtualization extensions.

## Layout

| Path | Contents |
|---|---|
| `sys/dev/nvmm`, `sys/modules/nvmm` | The kernel module: NetBSD's frontend and x86 backends on top of a FreeBSD `os_*` layer |
| `lib/libnvmm` | The userland library QEMU links against, with the instruction emulator for I/O and MMIO |
| `usr.sbin/nvmmctl` | `nvmmctl(8)`: shows the capabilities and the running machines |
| `tests/lib/libnvmm` | NetBSD's libnvmm tests, run with Kyua |
| `qemu` | The PCI passthrough device for QEMU and the script that applies it |
| `ports/emulators/qemu` | The patches that enable NVMM in the QEMU port on FreeBSD |
| `tools` | Development helpers: test-disk builder, guest boot and test programs |
| `PORTING.md` | The full porting log: design decisions, kernel API mapping, every phase and its results |

## Build

On FreeBSD 15.1 with the sources of the running release in `/usr/src`:

```sh
make -C sys/modules/nvmm
sudo kldload ./sys/modules/nvmm/nvmm.ko
dmesg | tail -1        # nvmm: attached, using backend x86-vmx (or x86-svm)

make && sudo make install
nvmmctl identify
kyua test -k /usr/tests/lib/libnvmm/Kyuafile
```

`/dev/nvmm` belongs to the `nvmm` group (GID 402) with mode 0660: add the
users who run virtual machines to that group.

FreedomNAS installs all of this as the `freedomnas-nvmm` package, together with
the patched `qemu-nox11`. To load the module at boot, add `nvmm_load="YES"` to
`/boot/loader.conf`. For passthrough, reserve the devices with `pptdevs` as for
bhyve, for example `pptdevs="0/25/0"`; on AMD also set
`hw.nvmm.amdvi.enable=1` there.

## Credits and license

NVMM was written by Maxime Villard for NetBSD. This port starts from the NetBSD
code and reuses the operating-system abstraction layer of the DragonFly BSD port
by Aaron LI. The PCI passthrough follows the approach of bhyve's IOMMU code.

The code is under the BSD 2-Clause license, as stated at the top of each file.
