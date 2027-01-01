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
| Intel VMX backend | Works. Verified on an i5-4440 (Haswell) and an i5-3330 (Ivy Bridge). |
| AMD SVM backend | Works. Verified on a Ryzen 7 3700U (Zen+). |
| libnvmm, `nvmmctl(8)`, NetBSD's libnvmm tests | Built and passing on FreeBSD. |
| QEMU with NVMM acceleration | Alpine Linux, Debian, Devuan, FreeBSD and Windows 11 guests verified, with several vCPUs, BIOS and UEFI (OVMF). |
| PCI passthrough | Works on Intel VT-d and AMD-Vi, `pc` and `q35` machines, MSI and MSI-X. |

All testing is done on real hardware, never in nested virtual machines.
The module refuses to load when bhyve's `vmm.ko` is loaded, and the other way
round: only one hypervisor can own the CPU's virtualization extensions.

## Install from packages

Signed packages for FreeBSD 15.1 and 15.2 (amd64) are in FreedomNAS's repository. They
work on a plain FreeBSD system: FreedomNAS itself is not needed.

```sh
fetch -o /tmp/freedomnas.pub https://raw.githubusercontent.com/FreedomNAS/freedomnas-freebsd/main/keys/freedomnas.pub
sha256 /tmp/freedomnas.pub
# 72828ec3daafa1c8d2a8b060196ed7de27dc56836b0fa6c4cf2d7ba7f6baf32a
sudo mkdir -p /usr/local/etc/ssl /usr/local/etc/pkg/repos
sudo install -m 0644 /tmp/freedomnas.pub /usr/local/etc/ssl/freedomnas.pub
```

`/usr/local/etc/pkg/repos/FreedomNAS.conf`:

```
FreedomNAS: {
  url: "https://github.com/FreedomNAS/freedomnas-freebsd/releases/download/pkg-${VERSION_MAJOR}-main",
  signature_type: "pubkey",
  pubkey: "/usr/local/etc/ssl/freedomnas.pub",
  priority: 10,
  enabled: yes
}
```

The priority matters: FreeBSD's own `qemu-nox11` has the same name and no NVMM.

```sh
sudo pkg update
sudo pkg install freedomnas-nvmm qemu-nox11
sudo pw groupmod nvmm -m "$USER"        # then log in again
sudo kldload nvmm
nvmmctl identify
```

If `nvmmctl` answers `nvmm_init failed: No such file or directory`, the module
loaded but found no usable processor: `dmesg | grep nvmm` says why. Most often
VT-x or SVM is disabled in the firmware. To load the module at every boot, add
`nvmm_load="YES"` to `/boot/loader.conf`.

Run a guest, here an installer image on the serial console:

```sh
qemu-system-x86_64 -accel nvmm -cpu host -smp 2 -m 1024 -nographic \
    -nic user,model=virtio-net-pci -cdrom alpine-virt.iso
```

## Known limits

- **FreeBSD 15.1 and 15.2 only.** The package is built for 15.1 and also works on
  15.2. Other releases are not tested: the module uses kernel interfaces that
  change between major versions.
- **amd64 only**, and on Intel only processors with EPT, VPID and unrestricted
  guest.
- **Not together with bhyve.** `nvmm.ko` and `vmm.ko` exclude each other.
- **Three processors tested**: the i5-4440, the i5-3330 and the Ryzen 7 3700U
  above. Reports from other processors are welcome, working or not.
- **Guests**: FreeBSD 14.5 and 15.2, Debian, Alpine and Windows 11 have been run.
  FreeBSD only on Intel so far.
- **Suspend to RAM (S3)** of the host is implemented, never tested.
- **Passthrough**: the guest's memory is wired. GPUs have not been tried. Up to
  QEMU package 11.1.2_3 the PCIe extended capabilities are hidden from the guest.
  Devices without MSI (legacy INTx) need 0.5.0 and QEMU package 11.1.2_6, and
  must be able to mask their interrupt (PCI 2.3 or later).
- **Hardware task switches** on Intel need 0.4.0 and QEMU package 11.1.2_5.
  Before, a 32-bit guest that used one stopped with
  `Unexpected VM exit code ... [hw=0x9]`.
- At most 128 machines, 256 vCPUs and 128 GiB of memory per machine.

## Layout

| Path | Contents |
|---|---|
| `sys/dev/nvmm`, `sys/modules/nvmm` | The kernel module: NetBSD's frontend and x86 backends on top of a FreeBSD `os_*` layer |
| `lib/libnvmm` | The userland library QEMU links against, with the instruction emulator for I/O and MMIO |
| `usr.sbin/nvmmctl` | `nvmmctl(8)`: shows the capabilities and the running machines |
| `tests/lib/libnvmm` | NetBSD's libnvmm tests, run with Kyua |
| `tests/guest/taskswitch` | A guest that tests hardware task switches |
| `qemu` | The PCI passthrough device for QEMU and the script that applies it |
| `ports/emulators/qemu` | The patches that enable NVMM in the QEMU port on FreeBSD |
| `tools` | Development helpers: test-disk builder, guest boot and test programs |
| `PORTING.md` | The full porting log: design decisions, kernel API mapping, every phase and its results |

## Build from source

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

This builds the module and its userland, not QEMU: the port with every patch is
[`ports/emulators/qemu`](https://github.com/FreedomNAS/freedomnas-freebsd/tree/main/ports/emulators/qemu)
in freedomnas-freebsd. To load the module at boot, add `nvmm_load="YES"` to
`/boot/loader.conf`. For passthrough, reserve the devices with `pptdevs` as for
bhyve, for example `pptdevs="0/25/0"`; on AMD also set
`hw.nvmm.amdvi.enable=1` there.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md): what would help most, how to report a
problem and how to test a change.

## Credits and license

NVMM was written by Maxime Villard for NetBSD. This port starts from the NetBSD
code and reuses the operating-system abstraction layer of the DragonFly BSD port
by Aaron LI. The PCI passthrough follows the approach of bhyve's IOMMU code.

The code is under the BSD 2-Clause license ([LICENSE](LICENSE)), except the QEMU
device, `qemu/nvmm-pt.c` and `qemu/nvmm-pt.h`: it becomes part of QEMU and is
under the GNU GPL, version 2 or later. The terms are at the top of each file.
