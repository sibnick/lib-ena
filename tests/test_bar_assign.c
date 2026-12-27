/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

/*
 * Host tests for driver-side BAR assignment. [Ticket e6cded59ef]
 *
 * The tests build a mock fabric in host memory: fake bridge and
 * endpoint functions with BAR decode masks, sized after the c7a
 * evidence (ENA at bus 39, BAR0 and BAR1 32-bit, BAR2 64-bit
 * prefetchable, BARs read zero or type bits only). One BAR slot is
 * one config dword. A 64-bit BAR sets a pair of slots: the low slot
 * keeps the type bits, the high slot carries the address bits. The
 * tests check the sizing math for 32-bit and 64-bit BARs, type-bit
 * preservation, aperture placement against synthetic memory maps,
 * bridge chain discovery, bridge window programming values, the
 * readback verify paths, and the assigned-BAR pass-through.
 */

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ena.h"
#include "ena_pci_bar.h"

#define MOCK_MAX_FN 48

/* One mock config function. Endpoints (hdr type 0) carry a BAR
 * model per slot. Reads apply the decode mask and the fixed type
 * bits, so the sizing probe and the readback verify behave like
 * real silicon. Bridges carry plain dwords. */
struct mfn {
	int used;
	uint8_t bus, dev, func;
	uint32_t vd; /* vendor | device<<16 */
	int multifn;
	uint8_t hdr_type;  /* 0 endpoint, 1 bridge */
	uint32_t regs[16]; /* dwords outside the BAR area, 0x00..0x3C */

	uint32_t bar_fixed[6]; /* read-only bits of the slot (type bits) */
	uint32_t bar_mask[6];  /* decode mask of the slot */
	uint32_t bar_st[6];    /* stored raw write */
	int bar_vf[6];	       /* fault inject: reads return zero */
};

struct mock_fabric {
	struct mfn fn[MOCK_MAX_FN];
	uint64_t reads, writes, bar_writes;
	int mem_win_byte_only; /* Drop dword writes to 0x20, take byte
				* writes: byte-only window model for
				* the fallback path. [Ticket 43fddb4065] */
};

static struct mock_fabric g_fab;

static struct mfn *fab_find(uint8_t bus, uint8_t dev, uint8_t func)
{
	int i;

	for (i = 0; i < MOCK_MAX_FN; i++)
		if (g_fab.fn[i].used && g_fab.fn[i].bus == bus &&
		    g_fab.fn[i].dev == dev && g_fab.fn[i].func == func)
			return &g_fab.fn[i];
	return NULL;
}

static struct mfn *fab_add(uint8_t bus, uint8_t dev, uint8_t func,
			   uint16_t vendor, uint16_t device, uint8_t hdr_type)
{
	int i;
	struct mfn *f;

	for (i = 0; i < MOCK_MAX_FN; i++) {
		if (!g_fab.fn[i].used) {
			f = &g_fab.fn[i];
			memset(f, 0, sizeof(*f));
			f->used = 1;
			f->bus = bus;
			f->dev = dev;
			f->func = func;
			f->vd = (uint32_t)vendor | ((uint32_t)device << 16);
			f->hdr_type = hdr_type;
			return f;
		}
	}
	assert(0 && "mock fabric full");
	return NULL;
}

/* One 32-bit BAR slot: fixed type bits, a size that must be a
 * power of two, and the stored address. */
static void fab_set_bar(struct mfn *f, int slot, uint32_t fixed, uint64_t size,
			uint64_t init_addr)
{
	uint64_t mask = ~(size - 1);

	f->bar_fixed[slot] = fixed;
	f->bar_mask[slot] = (uint32_t)(mask & 0xFFFFFFFFu);
	f->bar_st[slot] = (uint32_t)init_addr;
}

/* A 64-bit BAR: the low slot holds the type bits, the next slot
 * holds the high address bits. */
static void fab_set_bar64(struct mfn *f, int slot, uint32_t fixed,
			  uint64_t size, uint64_t init_addr)
{
	fab_set_bar(f, slot, fixed, size, init_addr);
	assert(slot + 1 < 6);
	f->bar_fixed[slot + 1] = 0;
	f->bar_mask[slot + 1] = (uint32_t)((~(size - 1)) >> 32);
	f->bar_st[slot + 1] = (uint32_t)(init_addr >> 32);
}

static uint32_t fab_read(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			 uint32_t reg)
{
	struct mfn *f;

	(void)ctx;
	g_fab.reads++;
	f = fab_find(bus, dev, func);
	if (!f)
		return 0xFFFFFFFFu;

	reg &= ~3u;
	if (reg == 0x00)
		return f->vd;
	if (reg == 0x0C)
		return ((uint32_t)(f->hdr_type & 0x7Fu) |
			(f->multifn ? 0x80u : 0u))
		       << 16;
	if (reg >= 0x10 && reg <= 0x24 && f->hdr_type == 0) {
		int slot = (int)((reg - 0x10u) / 4u);

		if (f->bar_vf[slot])
			return 0;
		return (f->bar_st[slot] & f->bar_mask[slot]) |
		       f->bar_fixed[slot];
	}
	if (reg >= 0x40u)
		return 0;
	return f->regs[reg / 4u];
}

static void fab_write(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
		      uint32_t reg, uint32_t val)
{
	struct mfn *f;

	(void)ctx;
	g_fab.writes++;
	f = fab_find(bus, dev, func);
	if (!f)
		return;

	reg &= ~3u;
	if (reg == 0x00 || reg == 0x0C)
		return;
	if (g_fab.mem_win_byte_only && reg == 0x20)
		return; /* Byte-only model drops the dword write. */
	if (reg >= 0x10 && reg <= 0x24 && f->hdr_type == 0) {
		g_fab.bar_writes++;
		f->bar_st[(int)((reg - 0x10u) / 4u)] = val;
		return;
	}
	if (reg >= 0x40u)
		return;
	f->regs[reg / 4u] = val;
}

/* Byte lanes of the same register file. [Ticket 43fddb4065] */
static uint8_t fab_read8(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			 uint32_t reg)
{
	uint32_t d = fab_read(ctx, bus, dev, func, reg & ~3u);

	return (uint8_t)(d >> ((reg & 3u) * 8u));
}

static void fab_write8(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
		       uint32_t reg, uint8_t val)
{
	struct mfn *f;
	uint32_t d, mask;

	(void)ctx;
	f = fab_find(bus, dev, func);
	if (!f)
		return;
	g_fab.writes++;
	if (reg >= 0x10 && reg < 0x28 && f->hdr_type == 0)
		return; /* BAR bytes are not modelled. */
	if (reg >= 0x40u)
		return;
	d = f->regs[(reg & ~3u) / 4u];
	mask = 0xFFu << ((reg & 3u) * 8u);
	f->regs[(reg & ~3u) / 4u] =
	    (d & ~mask) | ((uint32_t)val << ((reg & 3u) * 8u));
}

static const struct ena_pci_cfg_io fab_io = {fab_read, fab_write, NULL,
					     fab_read8, fab_write8};

static struct ena_pci_bdf fab_bdf(uint8_t bus, uint8_t dev, uint8_t func)
{
	struct ena_pci_bdf b = {bus, dev, func};

	return b;
}

static void fab_reset(void)
{
	memset(&g_fab, 0, sizeof(g_fab));
}

/* Write the bridge bus-number register the way firmware writes it:
 * byte 0 primary, byte 1 secondary, byte 2 subordinate, byte 3
 * latency timer. An earlier mock encoded these one byte high, the
 * same wrong byte order as the first walk, so the host tests hid the
 * decode defect. [Ticket 43fddb4065] */
static void fab_set_buses(struct mfn *f, uint8_t prim, uint8_t sec, uint8_t sub)
{
	f->regs[0x18 / 4] =
	    (uint32_t)prim | ((uint32_t)sec << 8) | ((uint32_t)sub << 16);
}

/*
 * The c7a-shaped fabric from reports/ecam_c7a_probe3_binding: a host
 * on bus 0, a bridge chain 01:00.0 -> 02:00.0 -> 03:00.x, and the
 * ENA at bus 39 (0x27) with BAR0 and BAR1 32-bit, BAR2 and BAR4
 * 64-bit prefetchable pairs, and no addresses. Returns the ENA
 * function model.
 */
static struct mfn *fab_build_c7a(void)
{
	struct mfn *ena, *f;
	int i;

	fab_reset();
	fab_add(0, 0, 0, 0x8086, 0x1237, 0); /* host, no BARs */

	f = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 1, 2, 42); /* primary 1, sec 2, sub 42 */
	f = fab_add(2, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 2, 3, 42); /* primary 2, sec 3, sub 42 */

	for (i = 0; i < 8; i++) {
		f = fab_add(3, 0, (uint8_t)i, 0x1D0F, 0x0200, 1);
		f->multifn = (i == 0);
		fab_set_buses(f, 3, (uint8_t)(36 + i), 42);
	}

	ena = fab_add(39, 0, 0, 0x1D0F, 0xEC20, 0);
	fab_set_bar(ena, 0, 0x00000000u, 0x10000u, 0);	  /* BAR0 64 KiB */
	fab_set_bar(ena, 1, 0x00000000u, 0x1000u, 0);	  /* BAR1 4 KiB  */
	fab_set_bar64(ena, 2, 0x0000000Cu, 0x100000u, 0); /* BAR2 1 MiB */
	fab_set_bar64(ena, 4, 0x0000000Cu, 0x4000u, 0);	  /* BAR4 16 KiB */
	return ena;
}

/* ---- Tests ---- */

static void test_sizing_32bit(void)
{
	struct mfn *ena = fab_build_c7a();
	struct ena_pci_bdf b = fab_bdf(39, 0, 0);
	uint64_t before = g_fab.writes;

	assert(ena_pci_bar_type(0x00000000u) == ENA_PCI_BAR_MEM32);
	assert(ena_pci_bar_size_of(&fab_io, &b, 0x10) == 0x10000u);
	assert(g_fab.writes > before); /* the probe wrote all ones */
	/* The probe restores the original value. */
	assert(ena->bar_st[0] == 0);
	printf("[PASS] test_sizing_32bit passed\n");
}

static void test_sizing_64bit_pair(void)
{
	struct mfn *ena = fab_build_c7a();
	struct ena_pci_bdf b = fab_bdf(39, 0, 0);

	/* BAR2: 64-bit prefetchable type bits survive the probe. */
	assert(ena_pci_bar_type(0x0000000Cu) == ENA_PCI_BAR_MEM64);
	assert(ena_pci_bar_size_of(&fab_io, &b, 0x18) == 0x100000u);
	assert(fab_read(NULL, 39, 0, 0, 0x18) == 0x0000000Cu);
	assert(fab_read(NULL, 39, 0, 0, 0x1C) == 0x00000000u);

	/* A pair larger than 4 GiB: the high mask decides the
	 * size. */
	fab_set_bar64(ena, 2, 0x0000000Cu, 0x10000000000ULL, 0);
	assert(ena_pci_bar_size_of(&fab_io, &b, 0x18) == 0x10000000000ULL);
	printf("[PASS] test_sizing_64bit_pair passed\n");
}

static void test_size_from_mask(void)
{
	/* The shared math, 32-bit and 64-bit, type bits inside the
	 * low mask removed. [Ticket 0f4a3ffebd] */
	assert(ena_pci_bar_size_from_mask(0xFFFF000Cu, 0, 0) == 0x10000u);
	assert(ena_pci_bar_size_from_mask(0xFFF0000Cu, 0xFFFFFFFFu, 1) ==
	       0x100000u);
	assert(ena_pci_bar_size_from_mask(0x0000000Cu, 0xFFFFFF00u, 1) ==
	       0x10000000000ULL);
	assert(ena_pci_bar_size_from_mask(0, 0, 0) == 0);
	printf("[PASS] test_size_from_mask passed\n");
}

static void test_needs_assign_passthrough(void)
{
	struct mfn *ena;
	struct ena_pci_bdf b = fab_bdf(39, 0, 0);
	uint64_t w_before;

	/* Unassigned ENA: BAR0 has no address, BAR2 has type bits
	 * only. */
	fab_build_c7a();
	assert(ena_pci_bar_needs_assign(&fab_io, &b) == 1);

	/* Assigned BARs: needs_assign says no, and the check itself
	 * writes nothing. The glue stops on this answer, so the
	 * device keeps its firmware addresses. */
	ena = fab_find(39, 0, 0);
	ena->bar_st[0] = 0xC0446000u;
	w_before = g_fab.writes;
	assert(ena_pci_bar_needs_assign(&fab_io, &b) == 0);
	assert(g_fab.writes == w_before);
	assert(g_fab.bar_writes == 0);
	printf("[PASS] test_needs_assign_passthrough passed\n");
}

static void test_aperture_pick(void)
{
	struct ena_mem_range occ[6];
	uint64_t align = 0, r;

	memset(occ, 0, sizeof(occ));

	/* Map: RAM to 0xA0000000, nothing else. A 64-bit ask with
	 * natural alignment lands at 4 GiB. */
	occ[0] = (struct ena_mem_range){0, 0xA0000000ULL, 1};
	r = ena_mem_first_free(occ, 1, 0x400000, 0x100000000ULL, 0, 0, &align);
	assert(r == 0x100000000ULL);
	assert(align == 0x400000);

	/* Fixed 1 MiB alignment, as the glue asks for it. */
	r = ena_mem_first_free(occ, 1, 0x300000, 0x100000000ULL, 0, 0x100000,
			       &align);
	assert(r == 0x100000000ULL);
	assert(align == 0x100000);

	/* The ECAM window above 4 GiB is occupied: a search that
	 * starts inside it skips past and keeps the alignment. */
	occ[1] = (struct ena_mem_range){0x140000000ULL,
					0x140000000ULL + (43ULL << 20), 0};
	r = ena_mem_first_free(occ, 2, 0x300000, 0x140000000ULL, 0, 0x100000,
			       &align);
	assert(r == 0x140000000ULL + (43ULL << 20));

	/* The 32-bit path starts at 1 MiB and the RAM ranges walk
	 * the candidate to the top of RAM. */
	r = ena_mem_first_free(occ, 2, 0x300000, 0x100000, 0x100000000ULL,
			       0x100000, &align);
	assert(r == 0xA0000000ULL);

	/* An occupied hole is skipped, alignment is kept. */
	occ[2] = (struct ena_mem_range){0xA0000000ULL, 0xB0000000ULL, 0};
	r = ena_mem_first_free(occ, 3, 0x300000, 0xA0000000ULL, 0x100000000ULL,
			       0x100000, &align);
	assert(r == 0xB0000000ULL);

	/* No aligned span fits below the bound: the search would have
	 * to start at 4 GiB exactly. */
	assert(ena_mem_first_free(occ, 3, 0x40000000, 0xC0000001ULL,
				  0x100000000ULL, 0x100000, &align) == 0);
	printf("[PASS] test_aperture_pick passed\n");
}

/* The c7a.large shape: 4 GiB RAM reaches the top of the low window,
 * the fixed blocks sit above it, and only the gaps between them can
 * hold the aperture. */
static void test_aperture_c7a_hole(void)
{
	struct ena_mem_range occ[7];
	uint64_t align = 0, r;

	occ[0] = (struct ena_mem_range){0, 0xA0000, 1};
	occ[1] = (struct ena_mem_range){0x100000, 0xFEBE0000ULL, 1};
	occ[2] = (struct ena_mem_range){0xFEC00000, 0xFEC01000, 0};
	occ[3] = (struct ena_mem_range){0xFED00000, 0xFED01000, 0};
	occ[4] = (struct ena_mem_range){0xFED40000, 0xFED80000, 0};
	occ[5] = (struct ena_mem_range){0xFEE00000, 0xFEE01000, 0};
	occ[6] = (struct ena_mem_range){0xFFF00000, 0x100000000ULL, 0};

	r = ena_mem_first_free(occ, 7, 0x300000, 0x100000, 0x100000000ULL,
			       0x100000, &align);
	assert(r == 0xFEF00000ULL);
	assert(r + 0x300000 <= 0xFFF00000ULL);

	/* RAM pressed up to the BIOS shadow leaves no room below
	 * the bound. */
	occ[1].end = 0xFFE00000ULL;
	assert(ena_mem_first_free(occ, 7, 0x300000, 0x100000, 0x100000000ULL,
				  0x100000, &align) == 0);
	printf("[PASS] test_aperture_c7a_hole passed\n");
}

static void test_mem_top(void)
{
	struct ena_mem_range occ[3];

	occ[0] = (struct ena_mem_range){0, 0xA0000000ULL, 1};
	occ[1] = (struct ena_mem_range){0x140000000ULL, 0x142B00000ULL, 0};
	occ[2] = (struct ena_mem_range){0xC0000000ULL, 0xC1000000ULL, 0};
	assert(ena_mem_top(occ, 3, 1) == 0xA0000000ULL);
	assert(ena_mem_top(occ, 3, 0) == 0x142B00000ULL);
	assert(ena_mem_top(occ, 0, 1) == 0);
	printf("[PASS] test_mem_top passed\n");
}

static void test_bridge_chain(void)
{
	struct ena_pci_bdf chain[8];
	int n;

	fab_build_c7a();
	n = ena_pci_bridge_chain(&fab_io, 1, 39, chain, 8);
	assert(n == 3);
	assert(chain[0].bus == 1 && chain[0].dev == 0 && chain[0].func == 0);
	assert(chain[1].bus == 2 && chain[1].dev == 0 && chain[1].func == 0);
	assert(chain[2].bus == 3 && chain[2].dev == 0 && chain[2].func == 3);

	/* The bus 3 hop picks the function whose secondary bus is
	 * the target. */
	n = ena_pci_bridge_chain(&fab_io, 1, 36, chain, 8);
	assert(n == 3 && chain[2].func == 0);

	/* No chain reaches bus 44: the fabric stops at 42. */
	assert(ena_pci_bridge_chain(&fab_io, 1, 44, chain, 8) == -1);
	assert(ena_pci_bridge_chain(&fab_io, 39, 1, chain, 8) == -1);
	printf("[PASS] test_bridge_chain passed\n");
}

/*
 * Regression for [Ticket 43fddb4065]. The first walk decoded the
 * bus-number dword one byte high, so it took the subordinate from
 * the latency timer byte. Firmware leaves that byte at a nonzero
 * timer or at zero; both made the walk skip every bridge on the
 * c7a, and the console showed "no bridge chain to bus 39". Build
 * the register exactly as firmware writes it, timer byte included,
 * and check the walk again.
 */
static void test_bridge_chain_hw_bytes(void)
{
	struct mfn *f;
	struct ena_pci_bdf chain[8];
	int n;

	fab_reset();
	fab_add(0, 0, 0, 0x8086, 0x1237, 0);

	f = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 0, 2, 42);
	f->regs[0x18 / 4] |= 0x16u << 24; /* secondary latency timer */
	f = fab_add(2, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 2, 3, 42);
	f->regs[0x18 / 4] |= 0x16u << 24;
	f = fab_add(3, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 3, 39, 39);

	n = ena_pci_bridge_chain(&fab_io, 1, 39, chain, 8);
	assert(n == 3);
	assert(chain[0].bus == 1 && chain[1].bus == 2 && chain[2].bus == 3);
	printf("[PASS] test_bridge_chain_hw_bytes passed\n");
}

/*
 * A fabric deeper than the flat c7a mock: a six-level chain of
 * root-port and switch ports above the ENA bus. The walk must
 * recurse through every level and stop at the bridge whose
 * secondary is the target. [Ticket 43fddb4065]
 */
static void test_bridge_chain_deep(void)
{
	struct mfn *f;
	struct ena_pci_bdf chain[8];
	int n, i;
	uint8_t bus;

	fab_reset();
	fab_add(0, 0, 0, 0x8086, 0x1237, 0);
	for (bus = 1; bus <= 6; bus++) {
		f = fab_add(bus, 0, 0, 0x1D0F, 0x0200, 1);
		fab_set_buses(f, bus, (uint8_t)(bus + 1), 39);
	}
	f = fab_add(7, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 7, 39, 39);
	fab_add(39, 0, 0, 0x1D0F, 0xEC20, 0);

	n = ena_pci_bridge_chain(&fab_io, 1, 39, chain, 8);
	assert(n == 7);
	for (i = 0; i < 7; i++)
		assert(chain[i].bus == (uint8_t)(1 + i));
	printf("[PASS] test_bridge_chain_deep passed\n");
}

static void test_bridge_regs_read_only(void)
{
	struct mfn *br;
	struct ena_pci_bdf b = fab_bdf(1, 0, 0);
	struct ena_pci_bridge_regs regs;
	uint64_t writes;

	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	br->regs[0x04 / 4] = 0xA5A50006u;
	br->regs[0x20 / 4] = 0xBBE0BBE0u;
	br->regs[0x24 / 4] = 0x12345671u;
	writes = g_fab.writes;
	ena_pci_bridge_read_regs(&fab_io, &b, &regs);
	assert(regs.command == 0x0006u);
	assert(regs.mem == 0xBBE0BBE0u);
	assert(regs.pref == 0x12345671u);
	assert(g_fab.writes == writes);
	printf("[PASS] test_bridge_regs_read_only passed\n");
}

static void test_bridge_window(void)
{
	struct mfn *br;
	struct ena_pci_bdf b = fab_bdf(1, 0, 0);
	uint64_t w_before;

	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(br, 1, 2, 42);

	/* Nothing covers an unset window. */
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0xB0000000ULL,
					 0xB0400000ULL) == 0);

	/* Program a window below 4 GiB with the 64-bit form. Reserved
	 * bits 3:1 stay zero (0xB031, not 0xB03F). [Ticket f37cf5d2ff] */
	ena_pci_bridge_open_win(&fab_io, &b, 0xB0000000ULL, 0xB0400000ULL);
	assert(br->regs[0x24 / 4] == (0xB001u | (0xB031u << 16)));
	assert(br->regs[0x28 / 4] == 0);
	assert(br->regs[0x2C / 4] == 0);
	assert((br->regs[0x04 / 4] & 0x2u) != 0); /* Memory Space Enable */
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0xB0000000ULL,
					 0xB0400000ULL) == 1);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0xB0400000ULL,
					 0xB0800000ULL) == 0);

	/* Program a second window above 4 GiB: the opener widens over
	 * the first range, the upper halves carry the high address
	 * bits, and the limit rounds up to 1 MiB. */
	ena_pci_bridge_open_win(&fab_io, &b, 0x142800000ULL, 0x142B40000ULL);
	assert(br->regs[0x24 / 4] == (0xB001u | (0x42B1u << 16)));
	assert(br->regs[0x28 / 4] == 0);
	assert(br->regs[0x2C / 4] == 1);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0x142800000ULL,
					 0x142B40000ULL) == 1);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0xB0000000ULL,
					 0xB0400000ULL) == 1);

	/* An already-covered window takes no writes. */
	w_before = g_fab.writes;
	ena_pci_bridge_open_win(&fab_io, &b, 0x142800000ULL, 0x142B40000ULL);
	assert(g_fab.writes == w_before);

	/* Widening: a firmware prefetch range below the bridge
	 * keeps decoding when the aperture is added. [Ticket
	 * 43fddb4065] */
	fab_reset();
	(void)fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(fab_find(1, 0, 0), 1, 39, 39);
	ena_pci_bridge_open_win(&fab_io, &b, 0x1A2000000ULL, 0x1A6000000ULL);
	ena_pci_bridge_open_win(&fab_io, &b, 0xBBE00000ULL, 0xBBF00000ULL);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0xBBE00000ULL,
					 0xBBF00000ULL) == 1);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0x1A2000000ULL,
					 0x1A6000000ULL) == 1);
	printf("[PASS] test_bridge_window passed\n");
}

/*
 * The hidden-hop fabric of the launch-1 c7a. [Ticket 43fddb4065]
 * The ENA sits on bus 39 behind bridges 38, 37, and 36, but no
 * visible bridge names secondary 36: the root port above the fabric
 * is not in the ECAM view. A walk from the root can never reach the
 * fabric, so the upstream walk must build the chain from the device
 * bus.
 */
static void test_bridge_chain_up(void)
{
	struct mfn *f;
	struct ena_pci_bdf chain[8];
	uint64_t ap = 0xBBE00000ULL, ap_size = 0x100000ULL;
	int n, i;

	fab_reset();
	(void)fab_add(0, 0, 0, 0x8086, 0x1237, 0);
	f = fab_add(0, 1, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 0, 1, 35);
	for (i = 1; i <= 3; i++) {
		f = fab_add((uint8_t)i, 0, 0, 0x1D0F, 0x0200, 1);
		fab_set_buses(f, (uint8_t)i, (uint8_t)(i + 1), 35);
	}
	/* Multi-function slot: the walk reaches func 7 only when
	 * func 0 carries the multifunction bit. */
	(void)fab_add(3, 2, 0, 0x1D0F, 0x0200, 0x01);
	(void)fab_add(3, 2, 7, 0x1D0F, 0x0200, 0x01);
	fab_find(3, 2, 0)->multifn = 1;
	fab_set_buses(fab_find(3, 2, 7), 3, 27, 27);
	(void)fab_add(39, 0, 0, 0x1D0F, 0xEC20, 0);
	/* Fabric B: nothing visible claims secondary 36. */
	f = fab_add(36, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 36, 37, 42);
	f = fab_add(37, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 37, 38, 42);
	f = fab_add(38, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(f, 38, 39, 39);

	/* The forward walk still misses the fabric, as on launch 1
	 * and launch 3. */
	assert(ena_pci_bridge_chain(&fab_io, 0, 39, chain, 8) == -1);

	n = ena_pci_bridge_chain_up(&fab_io, 0, 42, 39, chain, 8);
	assert(n == 3);
	assert(chain[0].bus == 36 && chain[0].dev == 0 && chain[0].func == 0);
	assert(chain[1].bus == 37);
	assert(chain[2].bus == 38);

	/* A visible fabric yields the same chain from both ends. */
	n = ena_pci_bridge_chain_up(&fab_io, 0, 42, 27, chain, 8);
	assert(n == 4);
	assert(chain[0].bus == 0 && chain[0].dev == 1);
	assert(chain[1].bus == 1);
	assert(chain[2].bus == 2);
	assert(chain[3].bus == 3 && chain[3].dev == 2 && chain[3].func == 7);

	/* No bridge claims bus 41: no chain. */
	assert(ena_pci_bridge_chain_up(&fab_io, 0, 42, 41, chain, 8) == -1);

	/* Both windows open across the upstream chain, so the
	 * aperture decodes to the device. */
	n = ena_pci_bridge_chain_up(&fab_io, 0, 42, 39, chain, 8);
	for (i = 0; i < n; i++) {
		ena_pci_bridge_open_win(&fab_io, &chain[i], ap, ap + ap_size);
		ena_pci_bridge_mem_win_open(&fab_io, &chain[i], ap,
					    ap + ap_size);
	}
	for (i = 0; i < n; i++) {
		assert(ena_pci_bridge_win_covers(&fab_io, &chain[i], ap,
						 ap + ap_size) == 1);
		assert(ena_pci_bridge_mem_win_covers(&fab_io, &chain[i], ap,
						     ap + ap_size) == 1);
	}
	printf("[PASS] test_bridge_chain_up passed\n");
}

/*
 * The non-prefetchable memory window at 0x20. The launch-3 aperture
 * is 32-bit and the ENA BAR0/BAR1 are not prefetchable, so they
 * route only through this window. The first opener programmed the
 * prefetch window alone, which leaves MMIO unrouted.
 * [Ticket 43fddb4065]
 */
static void test_bridge_mem_window(void)
{
	struct mfn *br;
	struct ena_pci_bdf b = fab_bdf(1, 0, 0);
	uint64_t w_before;

	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(br, 1, 39, 39);

	/* A zeroed window covers the launch-3 aperture not at all. */
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xBBE00000ULL,
					     0xBBF00000ULL) == 0);

	/* Program the aperture: base half at bits 15:4, limit half
	 * at bits 31:20, and Memory Space Enable. [Ticket
	 * 43fddb4065] */
	ena_pci_bridge_mem_win_open(&fab_io, &b, 0xBBE00000ULL, 0xBBF00000ULL);
	assert(br->regs[0x20 / 4] == ((0xBBEu << 4) | (0xBBEu << 20)));
	assert((br->regs[0x04 / 4] & 0x2u) != 0);
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xBBE00000ULL,
					     0xBBF00000ULL) == 1);
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xBBF00000ULL,
					     0xBC000000ULL) == 0);

	/* Re-opening a covered window writes nothing. */
	w_before = g_fab.writes;
	ena_pci_bridge_mem_win_open(&fab_io, &b, 0xBBE00000ULL, 0xBBF00000ULL);
	assert(g_fab.writes == w_before);

	/* Widening: a range firmware left open keeps decoding. */
	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(br, 1, 39, 39);
	br->regs[0x20 / 4] = (0xC00u << 4) | (0xC02u << 20);
	ena_pci_bridge_mem_win_open(&fab_io, &b, 0xBBE00000ULL, 0xBBF00000ULL);
	assert(br->regs[0x20 / 4] == ((0xBBEu << 4) | (0xC02u << 20)));
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xBBE00000ULL,
					     0xBBF00000ULL) == 1);
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xC0200000ULL,
					     0xC0300000ULL) == 1);

	/* A disabled window (base above limit) decodes nothing. */
	br->regs[0x20 / 4] = (0x001u << 4) | (0x000u << 20);
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0, 0x1000) == 0);

	/* Byte-only window model: dword writes to 0x20 are
	 * dropped, byte writes decode. The opener verifies the
	 * dword, retries bytes, and reports success. [Ticket
	 * 43fddb4065] */
	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(br, 1, 39, 39);
	g_fab.mem_win_byte_only = 1;
	assert(ena_pci_bridge_mem_win_open(&fab_io, &b, 0xBBE00000ULL,
					   0xBBF00000ULL) == 1);
	assert(br->regs[0x20 / 4] == ((0xBBEu << 4) | (0xBBEu << 20)));

	/* Without byte access the same drop shows as a failure,
	 * not a silent no-op. */
	fab_reset();
	(void)fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(fab_find(1, 0, 0), 1, 39, 39);
	g_fab.mem_win_byte_only = 1;
	{
		static const struct ena_pci_cfg_io no8 = {fab_read, fab_write,
							  NULL, NULL, NULL};

		assert(ena_pci_bridge_mem_win_open(&no8, &b, 0xBBE00000ULL,
						   0xBBF00000ULL) == 0);
	}
	assert(ena_pci_bridge_mem_win_covers(&fab_io, &b, 0xBBE00000ULL,
					     0xBBF00000ULL) == 0);
	printf("[PASS] test_bridge_mem_window passed\n");
}

static void test_bar_place(void)
{
	struct mfn *ena = fab_build_c7a();
	struct ena_pci_bdf b = fab_bdf(39, 0, 0);
	uint64_t size[6] = {0x10000, 0x1000, 0x100000, 0, 0x4000, 0};
	uint64_t addr[6];
	int n;

	n = ena_pci_bar_place(&fab_io, &b, 0xB0000000ULL, 0x800000, size, addr);
	assert(n == 4);
	assert(addr[0] == 0xB0000000ULL);
	assert(addr[1] == 0xB0010000ULL);
	assert(addr[2] == 0xB0100000ULL); /* 1 MiB alignment */
	assert(addr[4] == 0xB0200000ULL); /* 16 KiB alignment */
	/* The 64-bit pair keeps its type bits and carries the high
	 * half. */
	assert(fab_read(NULL, 39, 0, 0, 0x18) == (0xB0100000u | 0x0Cu));
	assert(fab_read(NULL, 39, 0, 0, 0x1C) == 0);
	assert(fab_read(NULL, 39, 0, 0, 0x20) == (0xB0200000u | 0x0Cu));
	assert(fab_read(NULL, 39, 0, 0, 0x10) == 0xB0000000u);

	/* Overflow: the BARs do not fit the small aperture. */
	assert(ena_pci_bar_place(&fab_io, &b, 0xC0000000ULL, 0x40000, size,
				 addr) == -ENOSPC);

	/* Readback mismatch: slot 0 reads zero after the write. */
	ena->bar_vf[0] = 1;
	assert(ena_pci_bar_place(&fab_io, &b, 0xB0000000ULL, 0x800000, size,
				 addr) == -EIO);
	printf("[PASS] test_bar_place passed\n");
}

/* Size the mock ENA the way the glue does: skip the high slot of a
 * 64-bit pair. */
static int fab_size_ena(struct ena_pci_bdf *b, uint64_t size[6], int *want64)
{
	int i, have = 0;

	memset(size, 0, sizeof(uint64_t) * 6);
	for (i = 0; i < 6; i++) {
		uint32_t reg = (uint32_t)(0x10 + i * 4);
		uint32_t lo = fab_read(NULL, b->bus, b->dev, b->func, reg);
		int type = ena_pci_bar_type(lo);
		uint64_t sz;

		size[i] = 0;
		if (type != ENA_PCI_BAR_MEM32 && type != ENA_PCI_BAR_MEM64)
			continue;
		sz = ena_pci_bar_size_of(&fab_io, b, reg);
		size[i] = sz;
		if (type == ENA_PCI_BAR_MEM64)
			i++; /* the high slot carries no BAR */
		if (sz == 0)
			continue;
		have = 1;
		if (type != ENA_PCI_BAR_MEM64)
			*want64 = 0;
	}
	return have;
}

static void test_pipeline_c7a(void)
{
	struct ena_pci_bdf b = fab_bdf(39, 0, 0);
	struct ena_mem_range occ[2];
	struct ena_pci_bdf chain[8];
	uint64_t size[6], addr[6], total = 0, ap_size, align = 0, ap;
	int want64 = 1, nchain, placed, i;

	fab_build_c7a();

	/* Mirror the glue: size, pick, chain, open, place. */
	assert(ena_pci_bar_needs_assign(&fab_io, &b) == 1);
	assert(fab_size_ena(&b, size, &want64) == 1);
	total = ena_pci_bar_place_span(size);
	assert(total > 0);
	assert(want64 == 0); /* BAR0 and BAR1 are 32-bit */
	/* 64K + 4K, gap to 1 MiB, 1 MiB pair, 16 KiB pair. */
	assert(total == 0x204000);

	/* The glue rounds the span to the 1 MiB bridge granularity. */
	ap_size = (total + 0xFFFFFU) & ~0xFFFFFULL;
	assert(ap_size == 0x300000);

	/* Map: RAM to 0xA0000000, ECAM at 5 GiB. */
	occ[0] = (struct ena_mem_range){0, 0xA0000000ULL, 1};
	occ[1] = (struct ena_mem_range){0x140000000ULL,
					0x140000000ULL + (43ULL << 20), 0};
	ap = ena_mem_first_free(occ, 2, ap_size, 0x100000, 0x100000000ULL,
				0x100000, &align);
	assert(ap == 0xA0000000ULL);
	assert(ap >= ena_mem_top(occ, 2, 1)); /* above all RAM */
	assert(ap + ap_size <= 0x100000000ULL);

	nchain = ena_pci_bridge_chain(&fab_io, 1, 39, chain, 8);
	assert(nchain == 3);
	for (i = 0; i < nchain; i++) {
		ena_pci_bridge_open_win(&fab_io, &chain[i], ap, ap + ap_size);
		ena_pci_bridge_mem_win_open(&fab_io, &chain[i], ap,
					    ap + ap_size);
	}

	placed = ena_pci_bar_place(&fab_io, &b, ap, ap_size, size, addr);
	assert(placed == 4);
	for (i = 0; i < 6; i++) {
		if (addr[i] == 0)
			continue;
		assert(addr[i] >= ap && addr[i] + size[i] <= ap + ap_size);
		assert(addr[i] + size[i] <= 0x100000000ULL);
		assert(ena_pci_bar_get(&fab_io, &b, (uint32_t)(0x10 + i * 4)) ==
		       addr[i]);
	}
	/* All three chain bridges decode the aperture in both memory
	 * windows: prefetch, and non-prefetchable for the 32-bit
	 * BARs. [Ticket 43fddb4065] */
	for (i = 0; i < nchain; i++) {
		struct ena_pci_bdf br = chain[i];

		assert(ena_pci_bridge_win_covers(&fab_io, &br, ap,
						 ap + ap_size) == 1);
		assert(ena_pci_bridge_mem_win_covers(&fab_io, &br, ap,
						     ap + ap_size) == 1);
	}
	/* BAR2's type bits survived the write. */
	assert(fab_read(NULL, 39, 0, 0, 0x18) ==
	       (0x0000000Cu | (uint32_t)addr[2]));
	printf("[PASS] test_pipeline_c7a passed\n");
}

/* Verify disabled prefetchable window (Base > Limit), COMMAND.MEM enable
 * on pre-covered windows, multi-function bridge on func > 0, and partial
 * BAR placement rollback. [Ticket f37cf5d2ff] */
static void test_bridge_disabled_and_rollback(void)
{
	struct mfn *br, *ep;
	struct ena_pci_bdf b = fab_bdf(1, 0, 0);
	struct ena_pci_bdf chain[4];
	uint64_t size[6] = {0}, addr[6] = {0};

	fab_reset();
	br = fab_add(1, 0, 0, 0x1D0F, 0x0200, 1);
	fab_set_buses(br, 1, 2, 2);
	/* Disabled prefetchable window: Base=0xFFF1 > Limit=0x0001. */
	br->regs[0x24 / 4] = 0xFFF1u | (0x0001u << 16);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0x100000000ULL,
					 0x100400000ULL) == 0);
	ena_pci_bridge_open_win(&fab_io, &b, 0x100000000ULL, 0x100400000ULL);
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0x100000000ULL,
					 0x100400000ULL) == 1);
	/* Must not have widened down to 0x00100000 or 0xFFF00000. */
	assert(ena_pci_bridge_win_covers(&fab_io, &b, 0x00100000ULL,
					 0x00200000ULL) == 0);

	/* Pre-covered window with COMMAND.MEM cleared must enable MEM. */
	br->regs[0x04 / 4] = 0;
	ena_pci_bridge_open_win(&fab_io, &b, 0x100000000ULL, 0x100400000ULL);
	assert((br->regs[0x04 / 4] & 0x2u) != 0);

	/* Multi-function device: func 0 is Type 0 (0x80), func 1 is Type 1
	 * bridge to bus 5. */
	fab_reset();
	ep = fab_add(0, 3, 0, 0x8086, 0x1234, 0);
	ep->multifn = 1;
	br = fab_add(0, 3, 1, 0x8086, 0x5678, 1);
	fab_set_buses(br, 0, 5, 5);
	assert(ena_pci_bridge_chain(&fab_io, 0, 5, chain, 4) == 1);
	assert(chain[0].bus == 0 && chain[0].dev == 3 && chain[0].func == 1);

	/* Partial BAR placement failure must roll back BAR0. */
	fab_reset();
	ep = fab_add(5, 0, 0, 0x1D0F, 0xEC20, 0);
	fab_set_bar(ep, 0, 0, 0x4000, 0);
	fab_set_bar(ep, 2, 0, 0x200000, 0);
	size[0] = 0x4000;
	size[2] = 0x200000;
	b = fab_bdf(5, 0, 0);
	/* Aperture of 1 MiB fits BAR0 (16 KiB) but not BAR2 (2 MiB). */
	assert(ena_pci_bar_place(&fab_io, &b, 0xB0000000ULL, 0x100000ULL, size,
				 addr) == -ENOSPC);
	assert(ena_pci_bar_get(&fab_io, &b, 0x10) == 0);
	assert(addr[0] == 0 && addr[2] == 0);

	printf("[PASS] test_bridge_disabled_and_rollback passed\n");
}

int main(void)
{
	printf("=== BAR assign host tests ===\n");
	test_sizing_32bit();
	test_sizing_64bit_pair();
	test_size_from_mask();
	test_needs_assign_passthrough();
	test_aperture_pick();
	test_aperture_c7a_hole();
	test_mem_top();
	test_bridge_chain();
	test_bridge_chain_hw_bytes();
	test_bridge_chain_deep();
	test_bridge_regs_read_only();
	test_bridge_window();
	test_bridge_mem_window();
	test_bridge_chain_up();
	test_bar_place();
	test_pipeline_c7a();
	test_bridge_disabled_and_rollback();
	printf("=== All BAR assign tests passed ===\n");
	return 0;
}
