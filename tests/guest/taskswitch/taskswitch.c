/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2027 Sarah Chiandotto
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

/*
 * A multiboot guest that does hardware task switches in every way and
 * prints what the CPU did on the first serial port. See README.md.
 */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define NULL ((void *)0)
asm(".section .multiboot,\"a\"\n	.long 0x1badb002, 0, -0x1badb002\n.text\n"
".globl _start\n_start:\n	cli\n	movl $boot_stack+16384, %esp\n	call main\n"
".bss\n	.balign 16\nboot_stack:\n	.skip 16384\n.text\n");

#define ALIGNED(n) __attribute__((aligned(n)))

struct tss {
	u32 link, esp0, ss0, esp1, ss1, esp2, ss2, cr3, eip, eflags;
	u32 eax, ecx, edx, ebx, esp, ebp, esi, edi;
	u32 es, cs, ss, ds, fs, gs, ldt;
	u16 trap, iomap;
};
struct tss16 {
	u16 link, sp0, ss0, sp1, ss1, sp2, ss2, ip, flags;
	u16 ax, cx, dx, bx, sp, bp, si, di, es, cs, ss, ds, ldt;
};

enum {
	S_CODE = 0x08, S_DATA = 0x10, S_MAIN = 0x18, S_A = 0x20, S_T16 = 0x28,
	S_UCODE = 0x33, S_UDATA = 0x3b, S_LDT = 0x40, S_GATE = 0x48,
	S_CODE16 = 0x50, S_NP = 0x58, S_SHORT = 0x60, S_FRESH = 0x68,
	S_LAST = 0x70
};

static u64 gdt[S_LAST / 8] ALIGNED(8);
static u64 idt[256] ALIGNED(8);
static u64 ldt[2] ALIGNED(8);
struct tss tmain ALIGNED(128);
static struct tss ta ALIGNED(128);
static struct tss16 t16 ALIGNED(128);
static u32 pd1[1024] ALIGNED(4096), pd2[1024] ALIGNED(4096);
static u64 pdpt1[4] ALIGNED(32), pdpt2[4] ALIGNED(32);
static u64 pae0[512] ALIGNED(4096), pae1[512] ALIGNED(4096);
static u8 stack_a[8192] ALIGNED(16), stack_0[8192] ALIGNED(16);

/* What a task sees when it starts. */
struct snap {
	u32 eax, ecx, edx, ebx, esp, ebp, esi, edi, flags;
	u32 es, cs, ss, ds, fs, gs, tr, ldtr, cr0, cr3, stack0;
};
volatile struct snap snap;
volatile u32 ticks, fvec, ferr, fcs, ftr, fflags, fdr6, fvm, resume, fixup, hits, mapped;

void *memset(void *p, int c, unsigned long n)
{
	u8 *b = p;

	while (n--)
		*b++ = c;
	return p;
}

static void outb(u16 p, u8 v) { asm volatile("outb %0,%1" : : "a"(v), "Nd"(p)); }
static u8 inb(u16 p) { u8 v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }

static void putc(char c)
{
	while (!(inb(0x3fd) & 0x20))
		;
	outb(0x3f8, c);
}
static void puts(const char *s) { while (*s) putc(*s++); }
static void hex(const char *name, u32 v)
{
	int i;

	putc(' ');
	puts(name);
	putc('=');
	for (i = 28; i > 0 && !(v >> i); i -= 4)
		;
	for (; i >= 0; i -= 4)
		putc("0123456789abcdef"[(v >> i) & 15]);
}

static u64 desc(u32 base, u32 limit, u8 access, u8 flags)
{
	return (u64)(limit & 0xffff) | (u64)(base & 0xffffff) << 16 |
	    (u64)access << 40 | (u64)((limit >> 16) & 15) << 48 |
	    (u64)flags << 52 | (u64)(base >> 24) << 56;
}
static u64 gate(u32 sel, u32 off, u8 access)
{
	return (u64)(off & 0xffff) | (u64)sel << 16 | (u64)access << 40 |
	    (u64)(off >> 16) << 48;
}
static u32 type(u32 sel) { return (gdt[sel / 8] >> 40) & 0x1f; }

/* Task bodies: record the state, then run what the test asked for. */
asm(
".globl task_a\n"
"task_a:\n"
"	movl %eax, snap+0\n	movl %ecx, snap+4\n	movl %edx, snap+8\n"
"	movl %ebx, snap+12\n	movl %esp, snap+16\n	movl %ebp, snap+20\n"
"	movl %esi, snap+24\n	movl %edi, snap+28\n"
"	pushfl\n	popl snap+32\n"
"	xorl %eax, %eax\n"
"	movw %es, %ax\n	movl %eax, snap+36\n"
"	movw %cs, %ax\n	movl %eax, snap+40\n"
"	movw %ss, %ax\n	movl %eax, snap+44\n"
"	movw %ds, %ax\n	movl %eax, snap+48\n"
"	movw %fs, %ax\n	movl %eax, snap+52\n"
"	movw %gs, %ax\n	movl %eax, snap+56\n"
"	str %ax\n	movl %eax, snap+60\n"
"	sldt %ax\n	movl %eax, snap+64\n"
"	movw %cs, %ax\n	testb $3, %al\n	jnz 1f\n"
"	movl %cr0, %eax\n	movl %eax, snap+68\n"
"	movl %cr3, %eax\n	movl %eax, snap+72\n"
"	clts\n"
"1:	movl (%esp), %eax\n	movl %eax, snap+76\n"
"	incl hits\n"
"	movl $0xaaaa5555, %ebx\n"
"	jmp *resume\n"
".globl r_iret, r_map, r_fix, r_fix_err, r_jmp, r_loop\n"
"r_iret:\n	iret\n	jmp task_a\n"
/* Read what only the new CR3 maps. */
"r_map:\n	movl 0x40000000, %eax\n	movl %eax, mapped\n	iret\n	jmp task_a\n"
"r_fix_err:\n	addl $4, %esp\n"
"r_fix:\n	movl fixup, %eax\n	movl %eax, tmain+32\n	iret\n	jmp task_a\n"
"r_jmp:\n	ljmp $0x18, $0\n	jmp task_a\n"
/* The same task again and again, by IRET, with interrupts on. */
"r_loop:\n	sti\n	nop\n	iret\n	incl hits\n	jmp r_loop\n"
".globl task_irq\n"
"task_irq:\n	incl ticks\n	movb $0x20, %al\n	outb %al, $0x20\n"
"	iret\n	jmp task_irq\n"
".code16\n"
".globl task_16, v86_code, v86_end\n"
"task_16:\n"
"	incw %ax\n	iretw\n	jmp task_16\n"
"v86_code:\n"
"	movw %cs, %ax\n	movw %ax, %ds:0x600\n	movw %ds, %ax\n"
"	movw %ax, %ds:0x602\n	movw %ss, %ax\n	movw %ax, %ds:0x604\n"
"	movw %sp, %ds:0x606\n	hlt\n"
"v86_end:\n"
".code32\n"
/* Exception stubs: record and go on from "resume" in the main task. */
".macro fault v e\n"
".globl f_\\v\n"
"f_\\v:\n"
"	.if \\e == 0\n	pushl $0xffffffff\n	.endif\n"
"	pushl $\\v\n	jmp f_common\n"
".endm\n"
"fault 1 0\nfault 6 0\nfault 10 1\nfault 11 1\nfault 12 1\nfault 13 1\n"
"fault 14 1\n"
"f_common:\n"
"	pushl %eax\n	pushl %ds\n"
"	movw $0x10, %ax\n	movw %ax, %ds\n	movw %ax, %es\n"
"	movl 8(%esp), %eax\n	movl %eax, fvec\n"
"	movl 12(%esp), %eax\n	movl %eax, ferr\n"
"	movl 20(%esp), %eax\n	movl %eax, fcs\n"
"	movl 24(%esp), %eax\n	movl %eax, fflags\n"
"	xorl %eax, %eax\n	str %ax\n	movl %eax, ftr\n"
"	movl %dr6, %eax\n	movl %eax, fdr6\n"
"	clts\n"
"	cmpl $0x18, ftr\n	je 1f\n"
"	ljmp $0x18, $0\n"
"1:	movl resume, %eax\n	movl %eax, 16(%esp)\n"
"	popl %ds\n	popl %eax\n	addl $8, %esp\n	iret\n"
".globl f_irq\n"
"f_irq:\n	pushl %eax\n	incl ticks\n	movb $0x20, %al\n"
"	outb %al, $0x20\n	popl %eax\n	iret\n"
);
extern char task_a[], task_irq[], task_16[], v86_code[], v86_end[];
extern char r_iret[], r_map[], r_fix[], r_fix_err[], r_jmp[], r_loop[];
extern char f_1[], f_6[], f_10[], f_11[], f_12[], f_13[], f_14[], f_irq[];

#define CLOBBER "ecx", "edx", "esi", "edi", "memory", "cc"

static void reset(void)
{
	memset((void *)&snap, 0, sizeof(snap));
	memset(&ta, 0, sizeof(ta));
	memset(stack_a, 0x5a, sizeof(stack_a));
	ta.cr3 = (u32)pd1;
	ta.eip = (u32)task_a;
	ta.eflags = 2;
	ta.esp = (u32)stack_a + 4096;
	ta.esp0 = (u32)stack_0 + 8192;
	ta.ss0 = S_DATA;
	ta.cs = S_CODE;
	ta.es = ta.ss = ta.ds = ta.fs = ta.gs = S_DATA;
	ta.eax = 0x11111111; ta.ecx = 0x22222222; ta.edx = 0x33333333;
	ta.ebx = 0x44444444; ta.ebp = 0x55555555; ta.esi = 0x66666666;
	ta.edi = 0x77777777;
	ta.iomap = 104;
	gdt[S_A / 8] = desc((u32)&ta, 103, 0x89, 0);
	gdt[S_MAIN / 8] = (gdt[S_MAIN / 8] & ~(2ULL << 40)) | 2ULL << 40;
	resume = (u32)r_iret;
	fvec = ferr = fcs = ftr = fflags = fdr6 = 0xffff;
	hits = 0;
	tmain.link = 0;
	asm volatile("clts");
}

static void show(const char *name)
{
	u32 cr0, tr = 0;

	asm volatile("movl %%cr0,%0; str %w1" : "=r"(cr0), "+r"(tr));
	puts(name);
	puts(":");
	hex("ax", snap.eax); hex("cx", snap.ecx); hex("dx", snap.edx);
	hex("bx", snap.ebx); hex("sp", snap.esp - (u32)stack_a);
	hex("bp", snap.ebp); hex("si", snap.esi); hex("di", snap.edi);
	hex("fl", snap.flags);
	puts("\r\n  seg");
	hex("es", snap.es); hex("cs", snap.cs); hex("ss", snap.ss);
	hex("ds", snap.ds); hex("fs", snap.fs); hex("gs", snap.gs);
	hex("tr", snap.tr); hex("ldt", snap.ldtr);
	hex("ts", (snap.cr0 >> 3) & 1); hex("pd2", snap.cr3 == (u32)pd2);
	hex("top", snap.stack0);
	puts("\r\n  after");
	hex("hits", hits); hex("tr", tr); hex("ts", (cr0 >> 3) & 1);
	hex("main", type(S_MAIN)); hex("a", type(S_A));
	hex("link", ta.link & 0xffff); hex("a.fl", ta.eflags);
	hex("a.bx", ta.ebx); hex("a.cs", ta.cs & 0xffff);
	hex("m.fl", tmain.eflags & ~0x8d5); hex("m.ss", tmain.ss & 0xffff);
	hex("m.cr3", tmain.cr3 == (u32)pd1);
	puts("\r\n");
	asm volatile("clts");
}
static void show_fault(const char *name)
{
	puts(name);
	puts(":");
	hex("vec", fvec); hex("err", ferr); hex("cs", fcs & 0xffff);
	hex("tr", ftr); hex("fl", fflags & ~0x8d5);
	hex("bt", (fdr6 >> 15) & 1);
	hex("main", type(S_MAIN)); hex("a", type(S_A));
	hex("hits", hits);
	puts("\r\n");
	asm volatile("movl %0,%%dr6" : : "r"(0xffff0ff0));
}

#define SWITCH(insn) do {						\
	u32 b_ = 0x12345678;						\
	asm volatile("pushl %%ebp\n" insn "\n popl %%ebp"		\
	    : "+b"(b_) : : "eax", CLOBBER);				\
	if (b_ != 0x12345678)						\
		puts("EBX LOST\r\n");					\
} while (0)
#define CALL_A	"lcall $0x20, $0"
#define JMP_A	"ljmp $0x20, $0"
#define FAULTING(insn) do {						\
	u32 b_ = 0x12345678;						\
	asm volatile("pushl %%ebp\n movl $1f, resume\n" insn		\
	    "\n1: pushl $2\n popfl\n popl %%ebp" : "+b"(b_) : : "eax", CLOBBER);		\
	if (b_ != 0x12345678)						\
		puts("EBX LOST\r\n");					\
} while (0)

static void set_idt(int v, void *f) { idt[v] = gate(S_CODE, (u32)f, 0x8e); }

static void faults(void)
{
	set_idt(1, f_1); set_idt(6, f_6); set_idt(10, f_10);
	set_idt(11, f_11); set_idt(12, f_12); set_idt(13, f_13);
	set_idt(14, f_14);
}

void main(void)
{
	struct { u16 limit; u32 base; } __attribute__((packed)) dt;
	volatile u16 *low = (u16 *)0x8600;
	u32 i, v;

	outb(0x3fb, 3);
	puts("TASKSWITCH START\r\n");

	gdt[S_CODE / 8] = desc(0, 0xfffff, 0x9a, 0xc);
	gdt[S_DATA / 8] = desc(0, 0xfffff, 0x92, 0xc);
	gdt[S_UCODE / 8] = desc(0, 0xfffff, 0xfa, 0xc);
	gdt[S_UDATA / 8] = desc(0, 0xfffff, 0xf2, 0xc);
	gdt[S_MAIN / 8] = desc((u32)&tmain, 103, 0x89, 0);
	gdt[S_T16 / 8] = desc((u32)&t16, 43, 0x81, 0);
	gdt[S_LDT / 8] = desc((u32)ldt, 15, 0x82, 0);
	gdt[S_GATE / 8] = gate(S_A, 0, 0x85);
	gdt[S_CODE16 / 8] = desc((u32)task_16, 0xffff, 0x9a, 0);
	gdt[S_NP / 8] = desc((u32)&ta, 103, 0x09, 0);
	gdt[S_SHORT / 8] = desc((u32)&ta, 102, 0x89, 0);
	gdt[S_FRESH / 8] = desc(0, 0xfffff, 0x92, 0xc);
	ldt[1] = desc(0, 0xfffff, 0x92, 0xc);
	dt.limit = sizeof(gdt) - 1;
	dt.base = (u32)gdt;
	asm volatile("lgdt %0; ljmp $0x08,$1f; 1: movw %w1,%%ds; movw %w1,%%es;"
	    "movw %w1,%%ss; movw %w1,%%fs; movw %w1,%%gs" : : "m"(dt),
	    "r"(S_DATA));
	faults();
	dt.limit = sizeof(idt) - 1;
	dt.base = (u32)idt;
	asm volatile("lidt %0" : : "m"(dt));

	/* Identity map; the second directory maps 1 GB to 4 MB instead. */
	for (i = 0; i < 1024; i++)
		pd1[i] = pd2[i] = i << 22 | 0x87;
	pd1[256] = 0;
	pd2[256] = 1 << 22 | 0x87;
	tmain.iomap = 104;
	tmain.cr3 = (u32)pd1;
	tmain.esp0 = (u32)stack_0 + 4096;
	tmain.ss0 = S_DATA;
	asm volatile("movl %%cr4,%0; orl $0x10,%0; movl %0,%%cr4;"
	    "movl %1,%%cr3; movl %%cr0,%0; orl $0x80010000,%0;"
	    "andl $~8,%0; movl %0,%%cr0; ltr %w2" : "=&r"(v) :
	    "r"(pd1), "r"(S_MAIN));

	reset(); SWITCH(CALL_A); show("call");
	SWITCH(CALL_A); show("call again");
	reset(); SWITCH("lcall $0x48, $0"); show("call gate");
	reset(); resume = (u32)r_jmp; SWITCH(JMP_A); show("jmp");

	reset(); idt[0x40] = gate(S_A, 0, 0x85); SWITCH("int $0x40");
	show("int n");
	reset(); ta.cr3 = (u32)pd2; ta.fs = S_FRESH;
	ta.gs = 0; resume = (u32)r_map; *(volatile u32 *)0x400000 = 0xc0dec0de;
	SWITCH(CALL_A); show("cr3, fresh fs, null gs");
	hex("fresh", type(S_FRESH)); hex("mapped", mapped); puts("\r\n");
	reset(); ta.ldt = S_LDT; ta.fs = 0xc; SWITCH(CALL_A); show("ldt");
	reset(); ta.cs = S_UCODE; ta.ss = ta.ds = ta.es = ta.fs = ta.gs = S_UDATA;
	ta.eflags = 0x3002; SWITCH(CALL_A); show("ring 3");

	for (i = 0; &v86_code[i] < v86_end; i++)
		((u8 *)0x8000)[i] = v86_code[i];
	reset(); ta.eip = 0; ta.eflags = 0x23002; ta.cs = ta.ds = 0x800;
	ta.ss = 0x900; ta.esp = 0x100; SWITCH(JMP_A); show_fault("v86");
	puts("  low:"); hex("cs", low[0]); hex("ds", low[1]);
	hex("ss", low[2]); hex("sp", low[3]); puts("\r\n");

	/* Exceptions through a task gate: the task moves the old EIP on. */
	reset(); idt[13] = gate(S_A, 0, 0x85); resume = (u32)r_fix_err;
	SWITCH("movl $1f, fixup; movl $0x1230, %%eax; movw %%ax, %%fs; 1:");
	show("#GP task");
	faults();
	reset(); idt[14] = gate(S_A, 0, 0x85); resume = (u32)r_fix_err;
	SWITCH("movl $1f, fixup; movl $1, 0x40001234; 1:");
	asm volatile("movl %%cr2,%0" : "=r"(v));
	show("#PF task"); hex("cr2", v); puts("\r\n");
	faults();
	reset(); idt[6] = gate(S_A, 0, 0x85); resume = (u32)r_fix;
	SWITCH("movl $1f, fixup; ud2; 1:"); show("#UD task");
	faults();

	/* Faults of the switch in the old task... */
	reset(); gdt[S_A / 8] |= 2ULL << 40;
	FAULTING(CALL_A); show_fault("busy");
	reset(); FAULTING("lcall $0x58, $0"); show_fault("not present");
	reset(); FAULTING("lcall $0x60, $0"); show_fault("short");
	reset(); tmain.link = S_A;
	FAULTING("pushfl; orl $0x4000, (%%esp); popfl; iret");
	show_fault("iret, not busy");
	reset(); gdt[S_A / 8] = desc(0x40000000, 103, 0x89, 0);
	FAULTING(CALL_A); asm volatile("movl %%cr2,%0" : "=r"(v));
	show_fault("unmapped"); hex("cr2", v); puts("\r\n");

	/* ...and in the new one. */
	reset(); ta.ds = S_LAST; SWITCH(JMP_A); show_fault("bad ds");
	reset(); ta.ldt = S_DATA; SWITCH(JMP_A); show_fault("bad ldt");
	reset(); ta.cs = S_UCODE; ta.ss = S_DATA; SWITCH(JMP_A);
	show_fault("bad ss");
	reset(); ta.trap = 1; SWITCH(JMP_A); show_fault("T bit");

	/* The timer at 1 kHz on vector 0x50. */
	outb(0x20, 0x11); outb(0xa0, 0x11); outb(0x21, 0x50); outb(0xa1, 0x58);
	outb(0x21, 4); outb(0xa1, 2); outb(0x21, 1); outb(0xa1, 1);
	outb(0x21, 0xfe); outb(0xa1, 0xff);
	outb(0x43, 0x34); outb(0x40, 1193 & 0xff); outb(0x40, 1193 >> 8);

	reset(); ta.eip = (u32)task_irq; idt[0x50] = gate(S_A, 0, 0x85);
	ticks = 0;
	asm volatile("sti");
	while (ticks < 100)
		asm volatile("hlt");
	while (ticks < 200)
		;
	asm volatile("cli");
	puts("timer task:"); hex("ok", ticks >= 200); hex("a", type(S_A));
	hex("main", type(S_MAIN)); puts("\r\n");

	set_idt(0x50, f_irq);
	reset(); resume = (u32)r_loop; ticks = 0;
	asm volatile("sti");
	for (i = 0; i < 50000; i++)
		SWITCH(CALL_A);
	asm volatile("cli");
	puts("stress:"); hex("hits", hits); hex("irq", ticks > 0);
	hex("a", type(S_A)); hex("main", type(S_MAIN)); puts("\r\n");

	/*
	 * PAE. Paging goes on together with a change of CR0.CD, which makes
	 * NVMM handle the write. The task's CR3 has one more PDPTE.
	 */
	for (i = 0; i < 512; i++)
		pae0[i] = (u64)i << 21 | 0x87;
	pae1[0] = 0x400000 | 0x87;
	pdpt1[0] = pdpt2[0] = (u32)pae0 | 1;
	pdpt2[1] = (u32)pae1 | 1;
	asm volatile("movl %%cr0,%0; andl $0x7fffffff,%0; orl $0x40000000,%0;"
	    "movl %0,%%cr0; movl %1,%%cr3; movl %%cr4,%0; orl $0x20,%0;"
	    "movl %0,%%cr4; movl %%cr0,%0; andl $0xbfffffff,%0;"
	    "orl $0x80000000,%0; movl %0,%%cr0" : "=&r"(v) : "r"(pdpt1));
	puts("PAE on\r\n");
	tmain.cr3 = (u32)pdpt1; mapped = 0;
	reset(); ta.cr3 = (u32)pdpt2; resume = (u32)r_map;
	SWITCH(CALL_A); show("PAE cr3"); hex("mapped", mapped); puts("\r\n");
	FAULTING("movl 0x40000000, %%eax"); show_fault("PAE back");
	reset(); ta.cr3 = (u32)pdpt1; SWITCH(CALL_A); show("PAE same cr3");
	pdpt2[2] = 7;
	reset(); ta.cr3 = (u32)pdpt2; SWITCH(JMP_A); show_fault("PAE bad");
	tmain.cr3 = (u32)pdpt1;

	/* Last: KVM saves a 32-bit task in the new TSS's 16-bit format. */
	reset(); memset(&t16, 0, sizeof(t16));
	t16.cs = S_CODE16; t16.ss = t16.ds = t16.es = S_DATA; t16.sp = 0x7000;
	t16.ax = 0x1234; t16.flags = 2;
	SWITCH("lcall $0x28, $0");
	puts("16-bit:"); hex("ax", t16.ax); hex("ip", t16.ip);
	hex("link", t16.link); hex("fl", t16.flags & ~0x8d5);
	hex("sp", t16.sp); hex("type", type(S_T16)); hex("main", type(S_MAIN));
	puts("\r\n");

	puts("TASKSWITCH DONE\r\n");
	outb(0xf4, 0);
	for (;;)
		asm volatile("cli; hlt");
}
