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
 * Hardware task switches: Intel CPUs exit on them unconditionally and leave
 * the whole switch to the hypervisor (SDM volume 3, "Task Management").
 * AMD CPUs do them in the guest. Included by libnvmm.c.
 */

#define TS_VEC_DB	1
#define TS_VEC_TS	10
#define TS_VEC_NP	11
#define TS_VEC_SS	12
#define TS_VEC_GP	13
#define TS_VEC_PF	14

#define TS_TYPE_TSS16	1
#define TS_TYPE_LDT	2
#define TS_TYPE_TSS32	9
#define TS_TYPE_BUSY	2

#define TS_EFLAGS_MASK	0x003f7fd5
#define TS_DR6_BT	0x8000
#define TS_DR7_LOCAL	0x0155

struct ts_tss32 {
	uint16_t link, rsvd0;
	uint32_t stacks[6];
	uint32_t cr3;
	uint32_t eip;
	uint32_t eflags;
	uint32_t gprs[8];
	struct {
		uint16_t sel, rsvd;
	} segs[6];
	uint16_t ldt, rsvd1;
	uint16_t trap, iomap;
};
_Static_assert(sizeof(struct ts_tss32) == 104, "tss32");

struct ts_tss16 {
	uint16_t link;
	uint16_t stacks[6];
	uint16_t ip;
	uint16_t flags;
	uint16_t gprs[8];
	uint16_t segs[4];
	uint16_t ldt;
};
_Static_assert(sizeof(struct ts_tss16) == 44, "tss16");

/* The registers in TSS order. */
static const int ts_gprs[8] = {
	NVMM_X64_GPR_RAX, NVMM_X64_GPR_RCX, NVMM_X64_GPR_RDX, NVMM_X64_GPR_RBX,
	NVMM_X64_GPR_RSP, NVMM_X64_GPR_RBP, NVMM_X64_GPR_RSI, NVMM_X64_GPR_RDI
};
static const int ts_segs[6] = {
	NVMM_X64_SEG_ES, NVMM_X64_SEG_CS, NVMM_X64_SEG_SS,
	NVMM_X64_SEG_DS, NVMM_X64_SEG_FS, NVMM_X64_SEG_GS
};

struct ts_ctx {
	struct nvmm_machine *mach;
	struct nvmm_vcpu *vcpu;
	struct nvmm_x64_state *state;
	bool ext;
	int vector;		/* fault to inject, or -1 */
	uint64_t error;
};

enum ts_op { TS_READ, TS_WRITE, TS_PROBE_READ, TS_PROBE_WRITE };

static int
ts_fault(struct ts_ctx *ctx, int vector, uint64_t error)
{
	ctx->vector = vector;
	ctx->error = error;
	return 1;
}

static int
ts_sel_fault(struct ts_ctx *ctx, int vector, uint16_t sel)
{
	return ts_fault(ctx, vector, (sel & ~3) | (ctx->ext ? 1 : 0));
}

/*
 * Access to the guest's memory at a linear address. Returns 0, 1 if the
 * guest must get a fault, -1 if the access cannot be done.
 */
static int
ts_mem(struct ts_ctx *ctx, gvaddr_t gva, void *buf, size_t size, enum ts_op op,
    bool user)
{
	struct nvmm_x64_state *state = ctx->state;
	const bool write = (op == TS_WRITE || op == TS_PROBE_WRITE);
	uint8_t *data = buf;
	nvmm_prot_t prot, hprot;
	gpaddr_t gpa;
	uintptr_t hva;
	size_t len;
	bool present, denied;

	while (size > 0) {
		gva &= 0xffffffff;
		len = MIN(size, PAGE_SIZE - (gva & PAGE_MASK));

		present = x86_gva_to_gpa(ctx->mach, state, gva, &gpa,
		    &prot) == 0;
		denied = false;
		if (present) {
			if (user && !(prot & NVMM_PROT_USER))
				denied = true;
			if (write && !(prot & NVMM_PROT_WRITE) && (user ||
			    (state->crs[NVMM_X64_CR_CR0] & CR0_WP)))
				denied = true;
		}
		if (!present || denied) {
			state->crs[NVMM_X64_CR_CR2] = gva;
			return ts_fault(ctx, TS_VEC_PF, (present ? 1 : 0) |
			    (write ? 2 : 0) | (user ? 4 : 0));
		}

		if (nvmm_gpa_to_hva(ctx->mach, gpa, &hva, &hprot) == -1)
			return -1;
		if (op == TS_READ)
			memcpy(data, (void *)hva, len);
		else if (op == TS_WRITE && (hprot & NVMM_PROT_WRITE))
			memcpy((void *)hva, data, len);

		if (data != NULL)
			data += len;
		gva += len;
		size -= len;
	}

	return 0;
}

static bool
ts_desc_addr(struct ts_ctx *ctx, uint16_t sel, gvaddr_t *gva)
{
	struct nvmm_x64_state_seg *table;

	if (sel & 4) {
		table = &ctx->state->segs[NVMM_X64_SEG_LDT];
		if (!table->attrib.p)
			return false;
	} else {
		table = &ctx->state->segs[NVMM_X64_SEG_GDT];
	}
	if ((uint32_t)(sel | 7) > table->limit)
		return false;
	*gva = table->base + (sel & ~7);
	return true;
}

static void
ts_desc_to_seg(uint64_t desc, uint16_t sel, struct nvmm_x64_state_seg *seg)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
	seg->base = ((desc >> 16) & 0xffffff) | ((desc >> 32) & 0xff000000);
	seg->limit = (desc & 0xffff) | ((desc >> 32) & 0xf0000);
	seg->attrib.type = (desc >> 40) & 0xf;
	seg->attrib.s = (desc >> 44) & 1;
	seg->attrib.dpl = (desc >> 45) & 3;
	seg->attrib.p = (desc >> 47) & 1;
	seg->attrib.avl = (desc >> 52) & 1;
	seg->attrib.l = (desc >> 53) & 1;
	seg->attrib.def = (desc >> 54) & 1;
	seg->attrib.g = (desc >> 55) & 1;
	if (seg->attrib.g)
		seg->limit = (seg->limit << 12) | 0xfff;
}

static void
ts_seg_null(struct nvmm_x64_state_seg *seg, uint16_t sel)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
}

static void
ts_seg_v86(struct nvmm_x64_state_seg *seg, uint16_t sel)
{
	memset(seg, 0, sizeof(*seg));
	seg->selector = sel;
	seg->base = (uint32_t)sel << 4;
	seg->limit = 0xffff;
	seg->attrib.type = 3;
	seg->attrib.s = 1;
	seg->attrib.dpl = 3;
	seg->attrib.p = 1;
}

/* Check and load a segment of the new task. */
static int
ts_load_seg(struct ts_ctx *ctx, int idx, uint16_t sel, int cpl,
    struct nvmm_x64_state_seg *seg)
{
	const int rpl = sel & 3;
	gvaddr_t gva;
	uint64_t desc;
	uint8_t access;
	bool code, ok;
	int ret, dpl, type;

	if ((sel & ~3) == 0) {
		if (idx == NVMM_X64_SEG_CS || idx == NVMM_X64_SEG_SS)
			return ts_sel_fault(ctx, TS_VEC_TS, sel);
		ts_seg_null(seg, sel);
		return 0;
	}
	if (idx == NVMM_X64_SEG_LDT && (sel & 4))
		return ts_sel_fault(ctx, TS_VEC_TS, sel);
	if (!ts_desc_addr(ctx, sel, &gva))
		return ts_sel_fault(ctx, TS_VEC_TS, sel);
	ret = ts_mem(ctx, gva, &desc, sizeof(desc), TS_READ, false);
	if (ret != 0)
		return ret;
	ts_desc_to_seg(desc, sel, seg);

	type = seg->attrib.type;
	dpl = seg->attrib.dpl;
	code = (type & 8) != 0;

	switch (idx) {
	case NVMM_X64_SEG_LDT:
		if (seg->attrib.s || type != TS_TYPE_LDT || !seg->attrib.p)
			return ts_sel_fault(ctx, TS_VEC_TS, sel);
		return 0;
	case NVMM_X64_SEG_CS:
		ok = seg->attrib.s && code &&
		    ((type & 4) ? dpl <= rpl : dpl == rpl);
		break;
	case NVMM_X64_SEG_SS:
		ok = seg->attrib.s && !code && (type & 2) &&
		    rpl == cpl && dpl == cpl;
		break;
	default:
		ok = seg->attrib.s && (!code || (type & 2));
		if (ok && (!code || !(type & 4)))
			ok = rpl <= dpl && cpl <= dpl;
		break;
	}
	if (!ok)
		return ts_sel_fault(ctx, TS_VEC_TS, sel);
	if (!seg->attrib.p) {
		return ts_sel_fault(ctx, idx == NVMM_X64_SEG_SS ?
		    TS_VEC_SS : TS_VEC_NP, sel);
	}

	/* The accessed bit: VM entry wants it in the loaded segment. */
	if (!(type & 1)) {
		access = (desc >> 40) | 1;
		ret = ts_mem(ctx, gva + 5, &access, 1, TS_WRITE, false);
		if (ret != 0)
			return ret;
		seg->attrib.type |= 1;
	}

	return 0;
}

static int
ts_load_segs(struct ts_ctx *ctx, const uint16_t *sels, uint16_t ldt)
{
	struct nvmm_x64_state_seg *segs = ctx->state->segs;
	struct nvmm_x64_state_seg cs, ss;
	const int cpl = sels[1] & 3;
	int i, ret;

	ret = ts_load_seg(ctx, NVMM_X64_SEG_LDT, ldt, cpl,
	    &segs[NVMM_X64_SEG_LDT]);
	if (ret != 0) {
		ts_seg_null(&segs[NVMM_X64_SEG_LDT], ldt);
		return ret;
	}

	/* CS and SS go together, the CPU checks one against the other. */
	ret = ts_load_seg(ctx, NVMM_X64_SEG_CS, sels[1], cpl, &cs);
	if (ret != 0)
		return ret;
	ret = ts_load_seg(ctx, NVMM_X64_SEG_SS, sels[2], cpl, &ss);
	if (ret != 0)
		return ret;
	segs[NVMM_X64_SEG_CS] = cs;
	segs[NVMM_X64_SEG_SS] = ss;

	for (i = 0; i < 6; i++) {
		if (i == 1 || i == 2)
			continue;
		ret = ts_load_seg(ctx, ts_segs[i], sels[i], cpl,
		    &segs[ts_segs[i]]);
		if (ret != 0) {
			ts_seg_null(&segs[ts_segs[i]], sels[i]);
			return ret;
		}
	}

	return 0;
}

static int
ts_push_error(struct ts_ctx *ctx, uint32_t error, size_t size)
{
	struct nvmm_x64_state *state = ctx->state;
	struct nvmm_x64_state_seg *ss = &state->segs[NVMM_X64_SEG_SS];
	const uint32_t mask = ss->attrib.def ? 0xffffffff : 0xffff;
	uint64_t *rsp = &state->gprs[NVMM_X64_GPR_RSP];
	uint64_t first, last;
	uint32_t sp;
	bool ok, user;
	int ret;

	sp = (*rsp - size) & mask;
	first = sp;
	last = first + size - 1;
	if (ss->attrib.type & 4)
		ok = first > ss->limit && last <= mask;
	else
		ok = last <= ss->limit;
	if (!ok)
		return ts_fault(ctx, TS_VEC_SS, 1);

	user = ss->attrib.dpl == 3;
	ret = ts_mem(ctx, ss->base + sp, &error, size, TS_WRITE, user);
	if (ret != 0)
		return ret;
	*rsp = (*rsp & ~(uint64_t)mask) | sp;
	return 0;
}

/* PAE: loading CR3 loads the four PDPTEs, which must be valid. */
static bool
ts_check_pdptes(struct ts_ctx *ctx, uint32_t cr3)
{
	nvmm_prot_t prot;
	uintptr_t hva;
	uint64_t pdpte;
	int i;

	if (nvmm_gpa_to_hva(ctx->mach, cr3 & CR3_FRAME_32BIT_PAE, &hva,
	    &prot) == -1)
		return false;
	for (i = 0; i < 4; i++) {
		memcpy(&pdpte, (void *)(hva + i * sizeof(pdpte)),
		    sizeof(pdpte));
		if ((pdpte & PTE_P) && (pdpte & (0x1e6 | __BITS(63,52))))
			return false;
	}
	return true;
}

/*
 * Returns 0 if done, 1 if the guest must get the fault in ctx, -1 if the
 * switch cannot be emulated. Up to the commit only CR2 is changed.
 */
static int
ts_switch(struct ts_ctx *ctx, const struct nvmm_x86_exit_task_switch *ts)
{
	struct nvmm_x64_state *state = ctx->state;
	struct nvmm_x64_state_seg *segs = state->segs;
	struct nvmm_x64_state_seg nseg, *tr = &segs[NVMM_X64_SEG_TR];
	union {
		struct ts_tss32 t32;
		struct ts_tss16 t16;
	} ntss, otss;
	const bool iret = ts->reason == NVMM_X86_TASK_SWITCH_IRET;
	const bool jmp = ts->reason == NVMM_X86_TASK_SWITCH_JMP;
	const bool nested = !iret && !jmp;
	const int selvec = iret ? TS_VEC_TS : TS_VEC_GP;
	const uint16_t osel = tr->selector, nsel = ts->selector;
	uint16_t sels[6] = { 0 }, ldt;
	gvaddr_t ngva, ogva;
	uint64_t ndesc, odesc;
	uint32_t eflags, oflags, ncr3;
	size_t nsize, osize, off, len;
	bool n32, o32, trap, badcr3;
	int i, ret, type;

	/* The new TSS. */
	if ((nsel & 4) || (nsel & ~3) == 0 || !ts_desc_addr(ctx, nsel, &ngva))
		return ts_sel_fault(ctx, selvec, nsel);
	ret = ts_mem(ctx, ngva, &ndesc, sizeof(ndesc), TS_READ, false);
	if (ret != 0)
		return ret;
	ts_desc_to_seg(ndesc, nsel, &nseg);
	type = nseg.attrib.type & ~TS_TYPE_BUSY;
	if (nseg.attrib.s || (type != TS_TYPE_TSS32 && type != TS_TYPE_TSS16))
		return ts_sel_fault(ctx, selvec, nsel);
	if (((nseg.attrib.type & TS_TYPE_BUSY) != 0) != iret)
		return ts_sel_fault(ctx, selvec, nsel);
	if (!nseg.attrib.p)
		return ts_sel_fault(ctx, TS_VEC_NP, nsel);
	n32 = type == TS_TYPE_TSS32;
	nsize = n32 ? sizeof(ntss.t32) : sizeof(ntss.t16);
	if (nseg.limit < nsize - 1)
		return ts_sel_fault(ctx, TS_VEC_TS, nsel);
	ret = ts_mem(ctx, nseg.base, &ntss, nsize, TS_READ, false);
	if (ret == 0 && nested) {
		ret = ts_mem(ctx, nseg.base, NULL, sizeof(uint16_t),
		    TS_PROBE_WRITE, false);
	}
	if (ret == 0 && !iret)
		ret = ts_mem(ctx, ngva, NULL, 8, TS_PROBE_WRITE, false);
	if (ret != 0)
		return ret;

	/* The old one: its dynamic fields, from EIP to the last selector. */
	if ((osel & 4) || (osel & ~3) == 0 || !tr->attrib.p ||
	    !ts_desc_addr(ctx, osel, &ogva))
		return ts_sel_fault(ctx, TS_VEC_TS, osel);
	o32 = (tr->attrib.type & ~TS_TYPE_BUSY) == TS_TYPE_TSS32;
	osize = o32 ? sizeof(otss.t32) : sizeof(otss.t16);
	if (tr->limit < osize - 1)
		return ts_sel_fault(ctx, TS_VEC_TS, osel);
	if (o32) {
		off = offsetof(struct ts_tss32, eip);
		len = offsetof(struct ts_tss32, ldt) - off;
	} else {
		off = offsetof(struct ts_tss16, ip);
		len = offsetof(struct ts_tss16, ldt) - off;
	}
	ret = ts_mem(ctx, tr->base + off, NULL, len, TS_PROBE_WRITE, false);
	if (ret == 0 && !nested) {
		ret = ts_mem(ctx, ogva, &odesc, sizeof(odesc), TS_READ, false);
		if (ret == 0) {
			ret = ts_mem(ctx, ogva, NULL, 8, TS_PROBE_WRITE,
			    false);
		}
	}
	if (ret != 0)
		return ret;

	badcr3 = false;
	ncr3 = state->crs[NVMM_X64_CR_CR3];
	if (n32 && (state->crs[NVMM_X64_CR_CR0] & CR0_PG) &&
	    ntss.t32.cr3 != ncr3) {
		if ((state->crs[NVMM_X64_CR_CR4] & CR4_PAE) &&
		    !ts_check_pdptes(ctx, ntss.t32.cr3))
			badcr3 = true;
		else
			ncr3 = ntss.t32.cr3;
	}

	/* Commit: save the old task. */
	memset(&otss, 0, sizeof(otss));
	oflags = state->gprs[NVMM_X64_GPR_RFLAGS];
	if (iret)
		oflags &= ~PSL_NT;
	if (o32) {
		otss.t32.eip = ts->npc;
		otss.t32.eflags = oflags;
		for (i = 0; i < 8; i++)
			otss.t32.gprs[i] = state->gprs[ts_gprs[i]];
		for (i = 0; i < 6; i++)
			otss.t32.segs[i].sel = segs[ts_segs[i]].selector;
	} else {
		otss.t16.ip = ts->npc;
		otss.t16.flags = oflags;
		for (i = 0; i < 8; i++)
			otss.t16.gprs[i] = state->gprs[ts_gprs[i]];
		for (i = 0; i < 4; i++)
			otss.t16.segs[i] = segs[ts_segs[i]].selector;
	}
	ret = ts_mem(ctx, tr->base + off, (uint8_t *)&otss + off, len,
	    TS_WRITE, false);
	if (ret != 0)
		return -1;
	if (!nested) {
		odesc &= ~((uint64_t)TS_TYPE_BUSY << 40);
		if (ts_mem(ctx, ogva, &odesc, 8, TS_WRITE, false) != 0)
			return -1;
	}
	if (nested) {
		uint16_t link = osel;

		if (ts_mem(ctx, nseg.base, &link, sizeof(link), TS_WRITE,
		    false) != 0)
			return -1;
	}
	if (!iret) {
		ndesc |= (uint64_t)TS_TYPE_BUSY << 40;
		if (ts_mem(ctx, ngva, &ndesc, 8, TS_WRITE, false) != 0)
			return -1;
	}

	/* Load the new one. */
	*tr = nseg;
	tr->attrib.type |= TS_TYPE_BUSY;
	state->crs[NVMM_X64_CR_CR0] |= CR0_TS;
	state->crs[NVMM_X64_CR_CR3] = ncr3;
	state->drs[NVMM_X64_DR_DR7] &= ~(uint64_t)TS_DR7_LOCAL;
	state->intr.int_shadow = 0;
	if (n32) {
		state->gprs[NVMM_X64_GPR_RIP] = ntss.t32.eip;
		eflags = ntss.t32.eflags;
		for (i = 0; i < 8; i++)
			state->gprs[ts_gprs[i]] = ntss.t32.gprs[i];
		for (i = 0; i < 6; i++)
			sels[i] = ntss.t32.segs[i].sel;
		ldt = ntss.t32.ldt;
		trap = (ntss.t32.trap & 1) != 0;
	} else {
		state->gprs[NVMM_X64_GPR_RIP] = ntss.t16.ip;
		eflags = ntss.t16.flags;
		for (i = 0; i < 8; i++)
			state->gprs[ts_gprs[i]] = ntss.t16.gprs[i];
		for (i = 0; i < 4; i++)
			sels[i] = ntss.t16.segs[i];
		ldt = ntss.t16.ldt;
		trap = false;
	}
	eflags = (eflags & TS_EFLAGS_MASK) | PSL_MBO;
	if (nested)
		eflags |= PSL_NT;
	state->gprs[NVMM_X64_GPR_RFLAGS] = eflags;

	/* From here on a fault belongs to the new task. */
	if (badcr3) {
		for (i = 0; i < 6; i++)
			segs[ts_segs[i]].selector = sels[i];
		return ts_fault(ctx, TS_VEC_GP, 0);
	}
	if (eflags & PSL_VM) {
		ret = ts_load_seg(ctx, NVMM_X64_SEG_LDT, ldt, 3,
		    &segs[NVMM_X64_SEG_LDT]);
		if (ret != 0)
			ts_seg_null(&segs[NVMM_X64_SEG_LDT], ldt);
		for (i = 0; i < 6; i++)
			ts_seg_v86(&segs[ts_segs[i]], sels[i]);
	} else {
		for (i = 0; i < 6; i++) {
			if (i == 1 || i == 2)
				segs[ts_segs[i]].selector = sels[i];
			else
				ts_seg_null(&segs[ts_segs[i]], sels[i]);
		}
		ret = ts_load_segs(ctx, sels, ldt);
	}
	if (ret != 0)
		return ret;

	if (ts->has_error) {
		ret = ts_push_error(ctx, ts->error, n32 ? 4 : 2);
		if (ret != 0)
			return ret;
	}

	if (trap) {
		state->drs[NVMM_X64_DR_DR6] |= TS_DR6_BT;
		return ts_fault(ctx, TS_VEC_DB, 0);
	}

	return 0;
}

int
nvmm_assist_task_switch(struct nvmm_machine *mach, struct nvmm_vcpu *vcpu)
{
	struct nvmm_vcpu_exit *exit = vcpu->exit;
	struct ts_ctx ctx;
	int ret;

	if (__predict_false(exit->reason != NVMM_VCPU_EXIT_TASK_SWITCH)) {
		errno = EINVAL;
		return -1;
	}

	ret = nvmm_vcpu_getstate(mach, vcpu,
	    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS | NVMM_X64_STATE_CRS |
	    NVMM_X64_STATE_DRS | NVMM_X64_STATE_MSRS | NVMM_X64_STATE_INTR);
	if (ret == -1)
		return -1;

	ctx.mach = mach;
	ctx.vcpu = vcpu;
	ctx.state = vcpu->state;
	ctx.ext = exit->u.task_switch.external;
	ctx.vector = -1;
	ctx.error = 0;

	ret = ts_switch(&ctx, &exit->u.task_switch);
	if (ret == -1)
		return -1;

	ret = nvmm_vcpu_setstate(mach, vcpu,
	    NVMM_X64_STATE_GPRS | NVMM_X64_STATE_SEGS | NVMM_X64_STATE_CRS |
	    NVMM_X64_STATE_DRS | NVMM_X64_STATE_INTR);
	if (ret == -1)
		return -1;

	if (ctx.vector != -1) {
		vcpu->event->type = NVMM_VCPU_EVENT_EXCP;
		vcpu->event->vector = ctx.vector;
		vcpu->event->u.excp.error = ctx.error;
		ret = nvmm_vcpu_inject(mach, vcpu);
		if (ret == -1)
			return -1;
	}

	/* What the caller knows about the vCPU comes from here. */
	exit->exitstate.rflags = vcpu->state->gprs[NVMM_X64_GPR_RFLAGS];
	exit->exitstate.int_shadow = vcpu->state->intr.int_shadow;
	exit->exitstate.evt_pending = ctx.vector != -1;

	return 0;
}
