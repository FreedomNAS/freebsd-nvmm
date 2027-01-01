# taskswitch

A small 32-bit multiboot kernel that does hardware task switches: CALL, JMP,
IRET, INT n, exceptions and a timer interrupt through a task gate, to ring 3,
to virtual-8086 mode, to a 16-bit TSS, with another CR3 (two-level and PAE),
the faults of the switch, and 50000 switches with the timer running. It prints
on the first serial port what the processor did.

```sh
make
./run.sh
```

On Intel it tests `nvmm_assist_task_switch()` and the PDPTEs the module loads.
`expected.txt` is the output on an i5-3330, checked against Intel's manual and
compared with QEMU's TCG and with KVM. Neither is a reference: both emulate the
switch, TCG gets some of the faults and RFLAGS.RF wrong, and KVM (Linux 7.3)
loses the faults raised by the switch and mixes up TSSs of different sizes.
AMD processors do the switches themselves; the guest has not run there yet.
