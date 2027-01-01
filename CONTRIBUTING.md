# Contributing

Reports, tests on other hardware and patches are all welcome. Questions too:
open an [issue](https://github.com/FreedomNAS/freebsd-nvmm/issues).

## What would help most

- **Other processors.** Only three have been tested. Run `nvmmctl identify`, boot
  a guest and say how it went, also when everything works.
- **Other guests**, FreeBSD first.
- **Suspend to RAM** of the host with the module loaded.
- **Legacy INTx** for passthrough devices without MSI.
- **Passthrough of more devices**: network cards, disk controllers, GPUs.
- **bhyve's AMD-Vi unload order.** Reading the code, `vmm.ko` detaches `ivhd`
  while the IOMMU is still on, as this module did before its fix (PORTING.md,
  section 16). It has to be reproduced with `vmm.ko`, then reported to FreeBSD.

## Reporting a problem

Please include:

- the processor, and the output of `freebsd-version -kru` and `nvmmctl identify`;
- the version of `freedomnas-nvmm`, or the commit you built;
- the full QEMU command line and the guest;
- the lines about `nvmm` in `dmesg`, and the backtrace after a panic.

## Testing a change

Kernel code is tested on real hardware, not in nested virtual machines: they
show bugs that do not exist and hide some that do. Use a machine you can afford
to crash, with a dump device configured.

1. Build the module and the userland (README, "Build from source"). The module
   builds with `-Werror`.
2. Load it and run NetBSD's libnvmm tests with Kyua.
3. Run `tools/nvmmtest`, which starts small guests of its own. Some of its tests
   need the module built with `make -DNVMM_DEBUG`.
4. Boot a real guest with `tools/guestboot/guestboot.sh`.
5. For a change to the exits or to libnvmm, run `tests/guest/taskswitch/run.sh`.
6. Shut the guests down: `sysctl hw.nvmm` must show no machines and no vCPUs,
   and `kldunload nvmm` must succeed.

Say in the pull request which processor you used. A change to shared code should
be tested on both Intel and AMD; if you only have one, say so and we will test
the other.

## Code

- `PORTING.md` explains why things are the way they are. Read the section on the
  part you are changing, and update it when a decision changes.
- Stay close to NetBSD's code where the two are the same, so that its fixes can
  still be applied. What is specific to FreeBSD belongs in `nvmm_freebsd.c` and
  the `os_*` layer.
- FreeBSD's `style(9)`, comments in English, small commits with one purpose.
- Keep the existing copyright lines. A contribution is under the license of the
  file it changes.
