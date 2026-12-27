/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

/*
 * Driver-side PCI BAR assignment over ECAM. [Ticket e6cded59ef]
 *
 * UEFI firmware on Nitro v4 and newer boots through the legacy
 * port-I/O alias view. It assigns BARs only there and leaves the
 * native fabric unassigned, so the bound ENA has BARs with no
 * address. The ECAM enumeration path runs the pipeline below before
 * the normal probe: size each BAR, pick a free MMIO aperture from
 * the boot memory map, open the bridge chain to it, write the BARs,
 * and verify the readback. A device with BAR0 already assigned
 * returns at once, so port-I/O guests never touch a BAR.
 *
 * The sizing and placement helpers take a config access vector and
 * plain range tables. Host tests in tests/test_bar_assign.c build
 * them against a mocked fabric. [Ticket e6cded59ef]
 */

#include <errno.h>

#include "ena.h"
#include "ena_pci_bar.h"

/* Bridge registers, PCI type-1 header. Bus numbers at 0x18:
 * byte 0 primary, byte 1 secondary, byte 2 subordinate,
 * byte 3 latency timer. [Ticket 43fddb4065] */
#define ENA_BRIDGE_REG_BUS_NUMS 0x18u
#define ENA_BRIDGE_REG_PREF_BASE 0x24u /* prefetch base|limit halves */
#define ENA_BRIDGE_REG_PREF_BASE_HI 0x28u
#define ENA_BRIDGE_REG_PREF_LIMIT_HI 0x2Cu
#define ENA_BRIDGE_REG_MEM_BASE 0x20u /* memory base|limit halves */

/* Device registers, PCI type-0 header. */
#define ENA_DEV_REG_BAR0 0x10u
#define ENA_DEV_REG_HDR_TYPE 0x0Cu

/* COMMAND bit 1: Memory Space Enable. Same bit in both header
 * types. */
#define ENA_DEV_REG_COMMAND 0x04u
#define ENA_PCI_CMD_MEM 0x2u

/* Bridge windows decode at 1 MiB granularity. */
#define ENA_PCI_BAR_WIN_GRAN 0x100000u

/* A BAR never lands below this alignment. */
#define ENA_PCI_BAR_MIN_ALIGN 0x1000u

/* The aperture is never smaller than a bridge window. */
#define ENA_PCI_BAR_MIN_APERTURE 0x100000u

/* The top of the 32-bit address space. */
#define ENA_PCI_BAR_4G 0x100000000ULL

/* Search guard against a broken bus walk. */
#define ENA_PCI_BAR_MAX_HOPS 8

static uint64_t next_pow2(uint64_t v)
{
	uint64_t p = 1;

	while (p < v && p != 0)
		p <<= 1;
	return p;
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
	return (v + a - 1) & ~(a - 1);
}

void ena_pci_bridge_read_regs(const struct ena_pci_cfg_io *io,
			      const struct ena_pci_bdf *br,
			      struct ena_pci_bridge_regs *regs)
{
	regs->command = io->read32(io->ctx, br->bus, br->dev, br->func,
				   ENA_DEV_REG_COMMAND) &
			0xFFFFu;
	regs->mem = io->read32(io->ctx, br->bus, br->dev, br->func,
			       ENA_BRIDGE_REG_MEM_BASE);
	regs->pref = io->read32(io->ctx, br->bus, br->dev, br->func,
				ENA_BRIDGE_REG_PREF_BASE);
}

int ena_pci_bar_type(uint32_t bar_lo)
{
	if (bar_lo & 0x1u)
		return ENA_PCI_BAR_IO;
	if ((bar_lo & 0x6u) == 0x4u)
		return ENA_PCI_BAR_MEM64;
	return ENA_PCI_BAR_MEM32;
}

uint64_t ena_pci_bar_get(const struct ena_pci_cfg_io *io,
			 const struct ena_pci_bdf *b, uint32_t reg)
{
	uint32_t lo = io->read32(io->ctx, b->bus, b->dev, b->func, reg);
	uint64_t addr = (uint64_t)(lo & ~0x0Fu);

	if (ena_pci_bar_type(lo) == ENA_PCI_BAR_MEM64 &&
	    reg <= ENA_DEV_REG_BAR0 + 16u)
		addr |= (uint64_t)io->read32(io->ctx, b->bus, b->dev, b->func,
					     reg + 4u)
			<< 32;
	return addr;
}

uint64_t ena_pci_bar_size_of(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *b, uint32_t reg)
{
	uint32_t lo_orig = io->read32(io->ctx, b->bus, b->dev, b->func, reg);
	uint32_t hi_orig = 0;
	uint32_t mask_lo, mask_hi = 0;
	int bar64 = (ena_pci_bar_type(lo_orig) == ENA_PCI_BAR_MEM64);

	if (bar64 && reg > ENA_DEV_REG_BAR0 + 16u)
		return 0;

	/* The all-ones write makes the device report its decode mask.
	 * It is safe before Memory Space is enabled, same rule as the
	 * size probe in src/ena_pci.c. [Ticket 6be168f7ea] */
	if (bar64)
		hi_orig =
		    io->read32(io->ctx, b->bus, b->dev, b->func, reg + 4u);

	io->write32(io->ctx, b->bus, b->dev, b->func, reg, 0xFFFFFFFFu);
	if (bar64)
		io->write32(io->ctx, b->bus, b->dev, b->func, reg + 4u,
			    0xFFFFFFFFu);

	mask_lo = io->read32(io->ctx, b->bus, b->dev, b->func, reg);
	if (bar64)
		mask_hi =
		    io->read32(io->ctx, b->bus, b->dev, b->func, reg + 4u);

	io->write32(io->ctx, b->bus, b->dev, b->func, reg, lo_orig);
	if (bar64)
		io->write32(io->ctx, b->bus, b->dev, b->func, reg + 4u,
			    hi_orig);

	return ena_pci_bar_size_from_mask(mask_lo, mask_hi, bar64);
}

int ena_pci_bar_needs_assign(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *b)
{
	uint32_t lo =
	    io->read32(io->ctx, b->bus, b->dev, b->func, ENA_DEV_REG_BAR0);

	if (ena_pci_bar_type(lo) == ENA_PCI_BAR_IO)
		return 0;
	return ena_pci_bar_get(io, b, ENA_DEV_REG_BAR0) == 0;
}

uint64_t ena_mem_top(const struct ena_mem_range *regs, int n, int ram_only)
{
	uint64_t top = 0;
	int i;

	for (i = 0; i < n; i++) {
		if (ram_only && !regs[i].is_ram)
			continue;
		if (regs[i].end > top)
			top = regs[i].end;
	}
	return top;
}

uint64_t ena_mem_first_free(const struct ena_mem_range *occ, int n,
			    uint64_t size, uint64_t min_start, uint64_t max_end,
			    uint64_t align, uint64_t *align_out)
{
	uint64_t cand;
	int i, iter;

	if (size == 0)
		return 0;
	if (align == 0) {
		align = next_pow2(size > ENA_PCI_BAR_MIN_APERTURE
				      ? size
				      : ENA_PCI_BAR_MIN_APERTURE);
	}
	cand = align_up(min_start, align);
	if (cand < min_start)
		return 0; /* wrapped: no address room */

	/* Walk forward over every occupied range the candidate still
	 * touches. max_end bounds the search, 0 means no bound. */
	for (iter = 0; iter <= n; iter++) {
		int moved = 0;

		if (cand > UINT64_MAX - size)
			return 0;
		if (max_end != 0 && cand + size > max_end)
			return 0;

		for (i = 0; i < n; i++) {
			if (occ[i].start < cand + size && occ[i].end > cand) {
				cand = align_up(occ[i].end, align);
				if (cand < occ[i].end)
					return 0; /* wrapped */
				moved = 1;
				break;
			}
		}
		if (!moved) {
			if (align_out)
				*align_out = align;
			return cand;
		}
	}
	return 0;
}

/* True when one config function answers. Sets *hdr_type to the
 * header type field (bits 23:16 of the header-type register). */
static int fn_present(const struct ena_pci_cfg_io *io, uint8_t bus, uint8_t dev,
		      uint8_t func, uint32_t *hdr_type)
{
	uint32_t vd = io->read32(io->ctx, bus, dev, func, 0x00);
	uint32_t ht;

	if ((vd & 0xFFFFu) == 0xFFFFu || (vd & 0xFFFFu) == 0)
		return 0;
	ht = io->read32(io->ctx, bus, dev, func, ENA_DEV_REG_HDR_TYPE);
	*hdr_type = (ht >> 16) & 0xFFu;
	return 1;
}

static int chain_walk(const struct ena_pci_cfg_io *io, uint8_t bus,
		      uint8_t target, struct ena_pci_bdf *chain, int max,
		      int idx)
{
	uint8_t dev, func, nfunc;

	if (idx >= max || idx > ENA_PCI_BAR_MAX_HOPS)
		return -1;

	for (dev = 0; dev < 32; dev++) {
		uint32_t htype;

		if (!fn_present(io, bus, dev, 0, &htype))
			continue;
		nfunc = (htype & 0x80u) ? 8 : 1;

		for (func = 0; func < nfunc; func++) {
			uint32_t buses, sec, sub;
			int ret;

			if (func > 0 && !fn_present(io, bus, dev, func, &htype))
				continue;
			if ((htype & 0x7Fu) != 0x01u)
				continue;

			buses = io->read32(io->ctx, bus, dev, func,
					   ENA_BRIDGE_REG_BUS_NUMS);
			/* Little-endian dword: secondary sits at byte
			 * 1, subordinate at byte 2. An earlier shift
			 * read the subordinate byte and the latency
			 * timer byte, so every real bridge decoded
			 * as subordinate 0 and the walk found no
			 * chain. [Ticket 43fddb4065] */
			sec = (buses >> 8) & 0xFFu;
			sub = (buses >> 16) & 0xFFu;
			if (sec == 0 || sub == 0 || sec > sub)
				continue;
			if (sec > target || target > sub)
				continue;

			chain[idx].bus = bus;
			chain[idx].dev = dev;
			chain[idx].func = func;

			if (sec == target)
				return idx + 1;
			ret = chain_walk(io, (uint8_t)sec, target, chain, max,
					 idx + 1);
			if (ret > 0)
				return ret;
		}
	}
	return -1;
}

int ena_pci_bridge_chain(const struct ena_pci_cfg_io *io, uint8_t root_bus,
			 uint8_t target_bus, struct ena_pci_bdf *chain, int max)
{
	if (!io || !chain || max <= 0 || target_bus <= root_bus)
		return -1;
	return chain_walk(io, root_bus, target_bus, chain, max, 0);
}

/*
 * Find the bridge chain above a bus by walking upstream from it.
 * The launch-1 forensic line proved the c7a fabric hides one hop:
 * the ENA sits on bus 39 behind bridges 38, 37, and 36, but no
 * visible bridge names secondary 36. The parent of bus 36 is a root
 * port the ECAM view does not hold, so a walk that starts at the
 * root and follows secondary and subordinate ranges can never reach
 * the fabric. The upstream walk needs no root: take the bridge with
 * secondary equal to the device bus, then the bridge with secondary
 * equal to that bridge's primary, and stop when no bridge claims
 * that bus. Return the chain root-first, or -1 when no bridge
 * claims the target. [Ticket 43fddb4065]
 */
int ena_pci_bridge_chain_up(const struct ena_pci_cfg_io *io, uint8_t first_bus,
			    uint8_t last_bus, uint8_t target,
			    struct ena_pci_bdf *chain, int max)
{
	struct ena_pci_bdf found[ENA_PCI_BAR_MAX_HOPS + 1];
	uint8_t pris[ENA_PCI_BAR_MAX_HOPS + 1];
	uint8_t cur = target;
	int n = 0, i;

	if (!io || !chain || max <= 0)
		return -1;

	while (n < max && n <= ENA_PCI_BAR_MAX_HOPS) {
		unsigned int bus;
		uint8_t dev, func, nfunc;
		int hit = 0;

		for (bus = first_bus; bus <= (unsigned int)last_bus && !hit;
		     bus++) {
			for (dev = 0; dev < 32 && !hit; dev++) {
				uint32_t htype;

				if (!fn_present(io, (uint8_t)bus, dev, 0,
						&htype))
					continue;
				nfunc = (htype & 0x80u) ? 8 : 1;

				for (func = 0; func < nfunc; func++) {
					uint32_t buses, pri, sec;
					struct ena_pci_bdf br = {(uint8_t)bus,
								 dev, func};

					if (func > 0 &&
					    !fn_present(io, (uint8_t)bus, dev,
							func, &htype))
						continue;
					if ((htype & 0x7Fu) != 0x01u)
						continue;
					buses = io->read32(
					    io->ctx, (uint8_t)bus, dev, func,
					    ENA_BRIDGE_REG_BUS_NUMS);
					pri = buses & 0xFFu;
					sec = (buses >> 8) & 0xFFu;
					if (sec != cur || sec == 0 ||
					    pri == sec)
						continue;
					found[n] = br;
					pris[n] = pri;
					hit = 1;
					break;
				}
			}
			if (bus == last_bus)
				break; /* last_bus is uint8_t; stop before wrap
					*/
		}
		if (!hit)
			break;
		cur = pris[n];
		n++;
	}

	if (n == 0)
		return -1;
	for (i = 0; i < n; i++)
		chain[i] = found[n - 1 - i];
	return n;
}

/* Decode one bridge prefetch window. end is exclusive. */
static void bridge_win_decode(const struct ena_pci_cfg_io *io,
			      const struct ena_pci_bdf *br, uint64_t *start,
			      uint64_t *end)
{
	uint32_t bl = io->read32(io->ctx, br->bus, br->dev, br->func,
				 ENA_BRIDGE_REG_PREF_BASE);
	uint32_t base_hi = io->read32(io->ctx, br->bus, br->dev, br->func,
				      ENA_BRIDGE_REG_PREF_BASE_HI);
	uint32_t limit_hi = io->read32(io->ctx, br->bus, br->dev, br->func,
				       ENA_BRIDGE_REG_PREF_LIMIT_HI);
	uint32_t base16 = bl & 0xFFFFu;
	uint32_t limit16 = bl >> 16;
	uint64_t s = ((uint64_t)base16 & 0xFFF0u) << 16;
	uint64_t e =
	    (((uint64_t)limit16 & 0xFFF0u) << 16) | (ENA_PCI_BAR_WIN_GRAN - 1);

	if (base16 & 0x1u) { /* 64-bit prefetch window */
		s |= (uint64_t)base_hi << 32;
		e |= ((uint64_t)limit_hi) << 32;
	}
	/* Base above limit is a disabled window. All-zero base and limit
	 * is the reset default. [Ticket f37cf5d2ff] */
	if (s > e || ((base16 & 0xFFF0u) == 0 && (limit16 & 0xFFF0u) == 0 &&
		      (!(base16 & 0x1u) || (base_hi == 0 && limit_hi == 0)))) {
		*start = 0;
		*end = 0;
		return;
	}
	*start = s;
	*end = (e == UINT64_MAX) ? UINT64_MAX : (e + 1);
}

/* Decode one bridge memory (non-prefetchable) window at 0x20. The
 * halves hold address bits 31:20, so the window is 32-bit and
 * decodes at the 1 MiB bridge granularity. end is exclusive. A
 * window with base above limit decodes nothing. [Ticket 43fddb4065] */
static void bridge_mem_win_decode(const struct ena_pci_cfg_io *io,
				  const struct ena_pci_bdf *br, uint64_t *start,
				  uint64_t *end)
{
	/* Spec layout, matching Linux pci_setup_bridge_mmio(): the
	 * base half sits at bits 15:4, the limit half at bits 31:20,
	 * both holding address bits 31:20. An earlier read took the
	 * limit from bits 27:16, four bits low, and the matching
	 * write then landed the limit nibble in reserved bits.
	 * [Ticket 43fddb4065] */
	uint32_t bl = io->read32(io->ctx, br->bus, br->dev, br->func,
				 ENA_BRIDGE_REG_MEM_BASE);
	uint32_t base12 = (bl >> 4) & 0xFFFu;
	uint32_t limit12 = (bl >> 20) & 0xFFFu;

	/* Base above limit is closed. Base and limit both zero is
	 * the reset default: no firmware leaves a real window
	 * there, and treating it as open would widen the new
	 * window down to address 0. */
	if (base12 > limit12 || (base12 == 0 && limit12 == 0)) {
		*start = 0;
		*end = 0;
		return;
	}
	*start = (uint64_t)base12 << 20;
	*end = ((uint64_t)limit12 << 20) + ENA_PCI_BAR_WIN_GRAN;
}

int ena_pci_bridge_win_covers(const struct ena_pci_cfg_io *io,
			      const struct ena_pci_bdf *br, uint64_t start,
			      uint64_t end)
{
	uint64_t s, e;

	bridge_win_decode(io, br, &s, &e);
	return (s <= start && e >= end);
}

void ena_pci_bridge_open_win(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *br, uint64_t start,
			     uint64_t end)
{
	uint64_t s, e, base, limit;
	uint32_t base16, limit16, cmd;

	if (end <= start)
		return;

	bridge_win_decode(io, br, &s, &e);
	if (e != 0 && s <= start && e >= end) {
		cmd = io->read32(io->ctx, br->bus, br->dev, br->func,
				 ENA_DEV_REG_COMMAND);
		if (!(cmd & ENA_PCI_CMD_MEM))
			io->write32(io->ctx, br->bus, br->dev, br->func,
				    ENA_DEV_REG_COMMAND,
				    (cmd & 0xFFFFu) | ENA_PCI_CMD_MEM);
		return;
	}

	/* Widen over anything already open. [Ticket 43fddb4065] */
	base = start;
	limit = align_up(end, ENA_PCI_BAR_WIN_GRAN) - 1;
	if (e != 0 && !(s == 0 && e <= ENA_PCI_BAR_WIN_GRAN)) {
		if (s < base)
			base = s;
		if (e > limit + 1)
			limit = e - 1;
	}

	/* Mask address bits 31:20 (register bits 15:4) so reserved RO
	 * bits 3:1 stay zero. Write high dwords before low base/limit.
	 * [Ticket f37cf5d2ff] */
	base16 = (uint32_t)(((base >> 16) & 0xFFF0u) | 0x1u);
	limit16 = (uint32_t)(((limit >> 16) & 0xFFF0u) | 0x1u);

	io->write32(io->ctx, br->bus, br->dev, br->func,
		    ENA_BRIDGE_REG_PREF_BASE_HI, (uint32_t)(base >> 32));
	io->write32(io->ctx, br->bus, br->dev, br->func,
		    ENA_BRIDGE_REG_PREF_LIMIT_HI, (uint32_t)(limit >> 32));
	io->write32(io->ctx, br->bus, br->dev, br->func,
		    ENA_BRIDGE_REG_PREF_BASE,
		    (base16 & 0xFFFFu) | ((limit16 & 0xFFFFu) << 16));

	cmd = io->read32(io->ctx, br->bus, br->dev, br->func,
			 ENA_DEV_REG_COMMAND);
	io->write32(io->ctx, br->bus, br->dev, br->func, ENA_DEV_REG_COMMAND,
		    (cmd & 0xFFFFu) | ENA_PCI_CMD_MEM);
}

int ena_pci_bridge_mem_win_covers(const struct ena_pci_cfg_io *io,
				  const struct ena_pci_bdf *br, uint64_t start,
				  uint64_t end)
{
	uint64_t s, e;

	bridge_mem_win_decode(io, br, &s, &e);
	return (e != 0 && s <= start && e >= end);
}

int ena_pci_bridge_mem_win_open(const struct ena_pci_cfg_io *io,
				const struct ena_pci_bdf *br, uint64_t start,
				uint64_t end)
{
	uint64_t s, e, base, limit;
	uint32_t cmd, val, base12, limit12;

	if (end <= start)
		return 0;

	bridge_mem_win_decode(io, br, &s, &e);
	if (e != 0 && s <= start && e >= end) {
		cmd = io->read32(io->ctx, br->bus, br->dev, br->func,
				 ENA_DEV_REG_COMMAND);
		if (!(cmd & ENA_PCI_CMD_MEM))
			io->write32(io->ctx, br->bus, br->dev, br->func,
				    ENA_DEV_REG_COMMAND,
				    (cmd & 0xFFFFu) | ENA_PCI_CMD_MEM);
		return 1;
	}

	/* Widen over anything already open. The aperture must
	 * decode, and a range firmware left for a device below the
	 * bridge must keep decoding. start is 1 MiB aligned; the
	 * limit rounds up to a 1 MiB bound, capped at the top of
	 * the 32-bit window this register holds. */
	base = start;
	limit = align_up(end, ENA_PCI_BAR_WIN_GRAN) - 1;
	if (e != 0) {
		if (s < base)
			base = s;
		if (e > limit + 1)
			limit = e - 1;
	}
	if (limit >= ENA_PCI_BAR_4G)
		limit = ENA_PCI_BAR_4G - 1;

	base12 = (uint32_t)((base >> 20) & 0xFFFu);
	limit12 = (uint32_t)((limit >> 20) & 0xFFFu);
	val = (base12 << 4) | (limit12 << 20);
	io->write32(io->ctx, br->bus, br->dev, br->func,
		    ENA_BRIDGE_REG_MEM_BASE, val);

	cmd = io->read32(io->ctx, br->bus, br->dev, br->func,
			 ENA_DEV_REG_COMMAND);
	io->write32(io->ctx, br->bus, br->dev, br->func, ENA_DEV_REG_COMMAND,
		    (cmd & 0xFFFFu) | ENA_PCI_CMD_MEM);

	if (ena_pci_bridge_mem_win_covers(io, br, start, end))
		return 1;

	/* The read back says the dword write did not take. Retry
	 * byte-wise over the same field: base12 at bits 15:4,
	 * limit12 at bits 31:20, one byte lane at a time. Return
	 * the final coverage state. [Ticket 43fddb4065] */
	if (!io->write8)
		return 0;
	io->write8(io->ctx, br->bus, br->dev, br->func, ENA_BRIDGE_REG_MEM_BASE,
		   (uint8_t)(base12 << 4));
	io->write8(io->ctx, br->bus, br->dev, br->func,
		   ENA_BRIDGE_REG_MEM_BASE + 1u, (uint8_t)(base12 >> 4));
	io->write8(io->ctx, br->bus, br->dev, br->func,
		   ENA_BRIDGE_REG_MEM_BASE + 2u, (uint8_t)(limit12 << 4));
	io->write8(io->ctx, br->bus, br->dev, br->func,
		   ENA_BRIDGE_REG_MEM_BASE + 3u, (uint8_t)(limit12 >> 4));
	return ena_pci_bridge_mem_win_covers(io, br, start, end);
}

uint64_t ena_pci_bar_place_span(const uint64_t size[6])
{
	uint64_t cur = 0;
	int i;

	for (i = 0; i < 6; i++) {
		uint64_t align;

		if (size[i] == 0)
			continue;
		align = next_pow2(size[i]);
		if (align < ENA_PCI_BAR_MIN_ALIGN)
			align = ENA_PCI_BAR_MIN_ALIGN;
		cur = align_up(cur, align) + size[i];
	}
	return cur;
}

int ena_pci_bar_place(const struct ena_pci_cfg_io *io,
		      const struct ena_pci_bdf *b, uint64_t aperture,
		      uint64_t ap_size, const uint64_t size[6],
		      uint64_t addr[6])
{
	uint64_t cur = aperture;
	uint64_t ap_end;
	uint32_t saved_lo[6] = {0}, saved_hi[6] = {0};
	int saved_type[6] = {0};
	int i, j, placed = 0, err = 0;

	if (aperture > UINT64_MAX - ap_size)
		return -ENOSPC;
	ap_end = aperture + ap_size;

	for (i = 0; i < 6; i++)
		addr[i] = 0;

	for (i = 0; i < 6; i++) {
		uint32_t reg = ENA_DEV_REG_BAR0 + (uint32_t)i * 4u;
		uint32_t orig =
		    io->read32(io->ctx, b->bus, b->dev, b->func, reg);
		int type = ena_pci_bar_type(orig);
		uint64_t align, a, rb;

		if (size[i] == 0)
			continue;
		if (type != ENA_PCI_BAR_MEM32 && type != ENA_PCI_BAR_MEM64)
			continue;
		if (type == ENA_PCI_BAR_MEM64 && i >= 5) {
			err = -EINVAL;
			goto rollback;
		}

		align = next_pow2(size[i]);
		if (align < ENA_PCI_BAR_MIN_ALIGN)
			align = ENA_PCI_BAR_MIN_ALIGN;
		a = align_up(cur, align);
		if (a < cur || a > UINT64_MAX - size[i] ||
		    a + size[i] > ap_end) {
			err = -ENOSPC;
			goto rollback;
		}
		if (type == ENA_PCI_BAR_MEM32 && a + size[i] > ENA_PCI_BAR_4G) {
			err = -ENOSPC;
			goto rollback;
		}

		saved_lo[i] = orig;
		if (type == ENA_PCI_BAR_MEM64)
			saved_hi[i] = io->read32(io->ctx, b->bus, b->dev,
						 b->func, reg + 4u);
		saved_type[i] = type;

		/* Keep the type bits the device reports. The
		 * hardware ignores writes to them, but keeping them
		 * makes the readback compare clean. */
		io->write32(io->ctx, b->bus, b->dev, b->func, reg,
			    (uint32_t)a | (orig & 0x0Fu));
		if (type == ENA_PCI_BAR_MEM64)
			io->write32(io->ctx, b->bus, b->dev, b->func, reg + 4u,
				    (uint32_t)(a >> 32));

		rb = ena_pci_bar_get(io, b, reg);
		if (rb != a) {
			err = -EIO;
			goto rollback;
		}

		addr[i] = a;
		cur = a + size[i];
		placed++;
		if (type == ENA_PCI_BAR_MEM64)
			i++;
	}
	return placed;

rollback:
	/* Restore any BARs already modified before returning the error.
	 * [Ticket f37cf5d2ff] */
	for (j = 0; j < 6; j++) {
		uint32_t reg = ENA_DEV_REG_BAR0 + (uint32_t)j * 4u;

		addr[j] = 0;
		if (saved_type[j] == 0)
			continue;
		io->write32(io->ctx, b->bus, b->dev, b->func, reg, saved_lo[j]);
		if (saved_type[j] == ENA_PCI_BAR_MEM64)
			io->write32(io->ctx, b->bus, b->dev, b->func, reg + 4u,
				    saved_hi[j]);
	}
	return err;
}

#ifdef __Unikraft__

#include <stdarg.h>
#include <stdio.h>

#include <uk/plat/common/bootinfo.h>
#include <uk/plat/memory.h>

#include "ena_pci_ecam.h"

/* Memory map plus the extra ranges we must not collide with. The
 * UEFI build raises the boot-info capacity to 512. [Ticket
 * 4c93afcdfc] */
#define ENA_BAR_AVOID_MAX 640

/* ECAM region table helpers, src/ena_pci_ecam.c. */
uint8_t ena_pci_ecam_root_bus(void);
uint8_t ena_pci_ecam_max_bus(void);
int ena_pci_ecam_window_spans(struct ena_mem_range *out, int max);

static uint32_t glue_read32(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			    uint32_t reg)
{
	(void)ctx;
	return ena_pci_conf_read32(bus, dev, func, reg);
}

static void glue_write32(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			 uint32_t reg, uint32_t val)
{
	(void)ctx;
	ena_pci_conf_write32(bus, dev, func, reg, val);
}
static uint8_t glue_read8(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			  uint32_t reg)
{
	(void)ctx;
	return ena_pci_conf_read8(bus, dev, func, reg);
}
static void glue_write8(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			uint32_t reg, uint8_t val)
{
	(void)ctx;
	ena_pci_conf_write8(bus, dev, func, reg, val);
}

/* Verdict line. The boot print and the probe-halt re-print share
 * it, like the config-path snapshot. [Ticket da09e89ac1] */
static char s_bar_line[256];
static char s_bridge_regs_line[1024];

const char *ena_pci_bridge_regs_snapshot(void)
{
	return s_bridge_regs_line;
}

const char *ena_pci_bar_assign_snapshot(void)
{
	return s_bar_line;
}

static void bar_fail(const char *reason)
{
	snprintf(s_bar_line, sizeof(s_bar_line), "pci: bar assign failed: %s",
		 reason);
	ena_err("%s", s_bar_line);
}

/*
 * Bridge-tree forensic line. [Ticket 43fddb4065] The launch-3
 * console proved the chain walk can fail with no view of the fabric
 * behind it. This line lists every bridge the ECAM view holds: its
 * secondary and subordinate buses, and its non-prefetchable memory
 * window. The chain bridges come first, then the rest in scan
 * order. The boot print and the probe-halt re-print share it, like
 * the bar-assign verdict.
 */
#define ENA_BTREE_MAX 32
static char s_btree_line[384];
static int s_btree_done;

const char *ena_pci_bridge_tree_snapshot(void)
{
	return s_btree_line;
}

/* Append one formatted piece to the forensic buffer. */
static void btree_append(char **p, int *room, const char *fmt, ...)
{
	va_list ap;
	int len;

	if (*room < 2)
		return;
	va_start(ap, fmt);
	len = vsnprintf(*p, (size_t)*room, fmt, ap);
	va_end(ap);
	if (len < 0)
		return;
	if (len >= *room)
		len = *room - 1;
	*p += len;
	*room -= len;
}

/* One bridge record: "bb:dd.f>sec-sub mbase-mlim", 1 MiB units. */
static void btree_record(const struct ena_pci_cfg_io *io, char **p, int *room,
			 const struct ena_pci_bdf *br)
{
	uint32_t buses = io->read32(io->ctx, br->bus, br->dev, br->func,
				    ENA_BRIDGE_REG_BUS_NUMS);
	uint64_t ms, me;

	bridge_mem_win_decode(io, br, &ms, &me);
	btree_append(p, room, " %02x:%02x.%u>%02x-%02x m%03x-%03x",
		     (unsigned)br->bus, (unsigned)br->dev, (unsigned)br->func,
		     (unsigned)((buses >> 8) & 0xFFu),
		     (unsigned)((buses >> 16) & 0xFFu), (unsigned)(ms >> 20),
		     me ? (unsigned)((me - 1) >> 20) : 0u);
}

/*
 * Walk every bus the ECAM view covers, print one detail line per
 * bridge, and build the compact forensic line. Run after the chain
 * bridges get their windows, so the record shows the programmed
 * state. Printed once per boot.
 */
static void bar_dump_bridge_tree(const struct ena_pci_cfg_io *io,
				 const struct ena_pci_bdf *chain, int nchain,
				 uint8_t target)
{
	struct ena_pci_bdf found[ENA_BTREE_MAX];
	char *p = s_btree_line;
	int room = (int)sizeof(s_btree_line);
	uint8_t max_bus, dev, func, nfunc;
	unsigned int bus;
	int i, j, nfound = 0, total = 0, dup;

	if (s_btree_done)
		return;
	s_btree_done = 1;

	max_bus = ena_pci_ecam_max_bus();
	for (bus = 0; bus <= (unsigned int)max_bus; bus++) {
		for (dev = 0; dev < 32; dev++) {
			uint32_t htype;

			if (!fn_present(io, (uint8_t)bus, dev, 0, &htype))
				continue;
			nfunc = (htype & 0x80u) ? 8 : 1;

			for (func = 0; func < nfunc; func++) {
				uint32_t buses;
				struct ena_pci_bdf br = {(uint8_t)bus, dev,
							 func};
				uint64_t ms, me, pw_s, pw_e;

				if (func > 0 && !fn_present(io, (uint8_t)bus,
							    dev, func, &htype))
					continue;
				if ((htype & 0x7Fu) != 0x01u)
					continue;
				buses =
				    io->read32(io->ctx, (uint8_t)bus, dev, func,
					       ENA_BRIDGE_REG_BUS_NUMS);
				bridge_mem_win_decode(io, &br, &ms, &me);
				bridge_win_decode(io, &br, &pw_s, &pw_e);
				ena_info(
				    "bar assign: br %02x:%02x.%u pri=%u "
				    "sec=%u sub=%u mem=0x%lx-0x%lx "
				    "pref=0x%lx-0x%lx",
				    (unsigned)bus, (unsigned)dev,
				    (unsigned)func, (unsigned)(buses & 0xFFu),
				    (unsigned)((buses >> 8) & 0xFFu),
				    (unsigned)((buses >> 16) & 0xFFu),
				    (unsigned long)ms,
				    me ? (unsigned long)(me - 1) : 0UL,
				    (unsigned long)pw_s,
				    pw_e ? (unsigned long)(pw_e - 1) : 0UL);
				if (nfound < ENA_BTREE_MAX)
					found[nfound++] = br;
				total++;
			}
		}
		if (bus == max_bus)
			break; /* max_bus is uint8_t; stop before wrap */
	}

	btree_append(&p, &room, "pci: brtree n=%d tgt=%02x path:", total,
		     (unsigned)target);
	if (nchain > 0) {
		btree_append(&p, &room, "%02x", (unsigned)chain[0].bus);
		for (i = 0; i < nchain; i++) {
			uint32_t buses =
			    io->read32(io->ctx, chain[i].bus, chain[i].dev,
				       chain[i].func, ENA_BRIDGE_REG_BUS_NUMS);
			btree_append(&p, &room, ">%02x",
				     (unsigned)((buses >> 8) & 0xFFu));
		}
	} else {
		btree_append(&p, &room, "none");
	}

	/* Chain bridges first: they carry the programmed windows. */
	for (i = 0; i < nchain; i++)
		btree_record(io, &p, &room, &chain[i]);
	for (j = 0; j < nfound; j++) {
		dup = 0;
		for (i = 0; i < nchain; i++)
			if (found[j].bus == chain[i].bus &&
			    found[j].dev == chain[i].dev &&
			    found[j].func == chain[i].func)
				dup = 1;
		if (!dup)
			btree_record(io, &p, &room, &found[j]);
	}
	ena_info("%s", s_btree_line);
}

/* Collect the RAM-backed boot memory map into the occupied table.
 * Only RAM is untouchable: the aperture must be MMIO, and the UEFI
 * map describes the whole 32-bit hole and the ACPI and runtime
 * blocks as reserved. Occupying only RAM lets the carve land in
 * non-RAM space, the same class of space firmware assigns BARs
 * from. RAM-backed types stay out, kernel image included. */
static int collect_memmap(struct ena_mem_range *occ, int max)
{
	const struct ukplat_bootinfo *bi = ukplat_bootinfo_get();
	int n = 0;
	uint32_t i;

	if (!bi)
		return 0;
	for (i = 0; i < bi->mrds.count && n < max; i++) {
		const struct ukplat_memregion_desc *m = &bi->mrds.mrds[i];
		uint16_t t = m->type;

		if (t != UKPLAT_MEMRT_FREE && t != UKPLAT_MEMRT_KERNEL &&
		    t != UKPLAT_MEMRT_INITRD && t != UKPLAT_MEMRT_DEVICETREE &&
		    t != UKPLAT_MEMRT_STACK)
			continue;
		occ[n].start = (uint64_t)m->pbase;
		occ[n].end = (uint64_t)m->pbase + (uint64_t)m->len;
		occ[n].is_ram = 1;
		n++;
	}
	return n;
}

/* Add the ranges RAM-carving still may not touch: the mapped ECAM
 * windows, the fixed legacy and local-APIC blocks with exact
 * extents, and the BARs the firmware already assigned on the host
 * buses 0 to 3. */
static int collect_avoids(const struct ena_pci_cfg_io *io,
			  const struct ena_pci_bdf *skip,
			  struct ena_mem_range *occ, int n, int max)
{
	static const uint64_t fixed[][2] = {
	    {0xA0000, 0x100000},       /* video BIOS window */
	    {0xFEC00000, 0xFEC01000},  /* I/O-APIC */
	    {0xFED00000, 0xFED01000},  /* HPET */
	    {0xFED40000, 0xFED80000},  /* PIIX4 and SMM */
	    {0xFEE00000, 0xFEE01000},  /* local APIC */
	    {0xFFF00000, 0x100000000}, /* BIOS shadow */
	};
	uint8_t bus, dev, func, nfunc;
	int i;

	n += ena_pci_ecam_window_spans(occ + n, max - n);

	for (i = 0; i < (int)(sizeof(fixed) / sizeof(fixed[0])) && n < max;
	     i++) {
		occ[n].start = fixed[i][0];
		occ[n].end = fixed[i][1];
		occ[n].is_ram = 0; /* avoid, but does not lift the start */
		n++;
	}

	/* Size assigned BARs across all ECAM buses with Memory Space
	 * cleared, skipping the target device itself. [Ticket f37cf5d2ff] */
	{
		unsigned int max_bus = (unsigned int)ena_pci_ecam_max_bus();
		unsigned int bus_u;

		for (bus_u = 0; bus_u <= max_bus && n < max; bus_u++) {
			bus = (uint8_t)bus_u;
			for (dev = 0; dev < 32 && n < max; dev++) {
				uint32_t htype;

				if (!fn_present(io, bus, dev, 0, &htype))
					continue;
				nfunc = (htype & 0x80u) ? 8 : 1;

				for (func = 0; func < nfunc && n < max;
				     func++) {
					struct ena_pci_bdf h = {bus, dev, func};
					uint32_t cmd;
					int k;

					if (skip && bus == skip->bus &&
					    dev == skip->dev &&
					    func == skip->func)
						continue;
					if (func > 0 &&
					    !fn_present(io, bus, dev, func,
							&htype))
						continue;
					if ((htype & 0x7Fu) != 0x00u)
						continue; /* skip bridges */

					cmd =
					    io->read32(io->ctx, bus, dev, func,
						       ENA_DEV_REG_COMMAND);
					io->write32(io->ctx, bus, dev, func,
						    ENA_DEV_REG_COMMAND,
						    (cmd & 0xFFFFu) &
							~ENA_PCI_CMD_MEM);
					for (k = 0; k < 6 && n < max; k++) {
						uint32_t reg =
						    ENA_DEV_REG_BAR0 +
						    (uint32_t)k * 4u;
						uint32_t lo =
						    io->read32(io->ctx, bus,
							       dev, func, reg);
						int type = ena_pci_bar_type(lo);
						uint64_t sz, a;

						if (type != ENA_PCI_BAR_MEM32 &&
						    type != ENA_PCI_BAR_MEM64)
							continue;
						if (type == ENA_PCI_BAR_MEM64 &&
						    k >= 5)
							break;
						a = ena_pci_bar_get(io, &h,
								    reg);
						sz = a ? ena_pci_bar_size_of(
							     io, &h, reg)
						       : 0;
						if (type == ENA_PCI_BAR_MEM64)
							k++;
						if (a == 0 || sz == 0)
							continue;
						occ[n].start = a;
						occ[n].end = a + sz;
						occ[n].is_ram = 0;
						n++;
					}
					io->write32(io->ctx, bus, dev, func,
						    ENA_DEV_REG_COMMAND,
						    cmd & 0xFFFFu);
				}
			}
		}
	}
	return n;
}

int ena_pci_bar_try_assign(const struct ena_pci_bdf *b)
{
	static struct ena_mem_range occ[ENA_BAR_AVOID_MAX];
	const struct ena_pci_cfg_io io = {glue_read32, glue_write32, NULL,
					  glue_read8, glue_write8};
	uint64_t size[6] = {0}, addr[6] = {0};
	struct ena_pci_bdf chain[8];
	struct ena_pci_bridge_regs before[8], after[8], assigned[8];
	int nchain = -1, nocc, i, placed, want64 = 1, have = 0;
	int mem_ok = 0, mem_try = 0;
	uint64_t total = 0, ap = 0, ap_size, ap_align = ENA_PCI_BAR_WIN_GRAN;
	uint64_t align = 0, top_ram;
	uint8_t root;

	if (!ena_pci_bar_needs_assign(&io, b))
		return 0; /* assigned BARs: never touch them */

	/* 1. Size the BARs while Memory Space stays off. */
	for (i = 0; i < 6; i++) {
		uint32_t reg = ENA_DEV_REG_BAR0 + (uint32_t)i * 4u;
		uint32_t lo = io.read32(io.ctx, b->bus, b->dev, b->func, reg);
		int type = ena_pci_bar_type(lo);
		uint64_t sz;

		size[i] = 0;
		if (type != ENA_PCI_BAR_MEM32 && type != ENA_PCI_BAR_MEM64)
			continue;
		if (type == ENA_PCI_BAR_MEM64 && i >= 5)
			break;
		sz = ena_pci_bar_size_of(&io, b, reg);
		size[i] = sz;
		if (type == ENA_PCI_BAR_MEM64)
			i++; /* the high dword carries no BAR */
		if (sz == 0)
			continue;
		have = 1;
		if (next_pow2(sz) > ap_align)
			ap_align = next_pow2(sz);
		if (type != ENA_PCI_BAR_MEM64)
			want64 = 0;
	}
	if (!have) {
		bar_fail("no sized BAR");
		return -ENODEV;
	}
	total = ena_pci_bar_place_span(size);

	/* 2. Pick the aperture: never RAM, never ECAM, never a
	 * fixed legacy block, never a BAR the firmware assigned,
	 * and below 4 GiB when any BAR is 32-bit. Align to the
	 * larger of the 1 MiB bridge granularity and the largest
	 * BAR alignment. [Ticket f37cf5d2ff] */
	nocc = collect_memmap(occ, ENA_BAR_AVOID_MAX - 64);
	nocc = collect_avoids(&io, b, occ, nocc, ENA_BAR_AVOID_MAX);
	top_ram = ena_mem_top(occ, nocc, 1);

	if (total < ENA_PCI_BAR_MIN_APERTURE)
		total = ENA_PCI_BAR_MIN_APERTURE;
	ap_size = align_up(total, ENA_PCI_BAR_WIN_GRAN);
	if (want64) {
		uint64_t low =
		    top_ram > ENA_PCI_BAR_4G ? top_ram : ENA_PCI_BAR_4G;

		ap = ena_mem_first_free(occ, nocc, ap_size,
					align_up(low, ap_align), 0, ap_align,
					&align);
	}
	if (ap == 0)
		ap = ena_mem_first_free(occ, nocc, ap_size, ap_align,
					ENA_PCI_BAR_4G, ap_align, &align);
	if (ap == 0) {
		bar_fail("no free aperture in memory map");
		return -ENOSPC;
	}
	ena_info("bar assign: aperture=0x%lx size=0x%lx align=0x%lx "
		 "top_ram=0x%lx kind=%s",
		 (unsigned long)ap, (unsigned long)ap_size,
		 (unsigned long)align, (unsigned long)top_ram,
		 want64 ? "64bit" : "32bit");

	/* 3. Open the bridge chain to the device bus. The absolute
	 * fabric has buses at offset 0, so start at bus 0 there. */
	root = ena_pci_ecam_root_bus();
	nchain = ena_pci_bridge_chain(&io, root, b->bus, chain,
				      (int)(sizeof(chain) / sizeof(chain[0])));
	if (nchain < 0 && root != 1)
		nchain = ena_pci_bridge_chain(
		    &io, 1, b->bus, chain,
		    (int)(sizeof(chain) / sizeof(chain[0])));
	if (nchain < 0) {
		/* The c7a root port above the ENA fabric is not in
		 * the ECAM view, so the walk from the root cannot
		 * reach it. Build the chain upstream from the device
		 * bus instead. [Ticket 43fddb4065] */
		nchain = ena_pci_bridge_chain_up(
		    &io, 0, ena_pci_ecam_max_bus(), b->bus, chain,
		    (int)(sizeof(chain) / sizeof(chain[0])));
		if (nchain > 0)
			ena_info("bar assign: upstream chain to bus %u "
				 "holds %u bridge(s)",
				 (unsigned)b->bus, (unsigned)nchain);
	}
	if (nchain < 0) {
		ena_warn("bar assign: no bridge chain to bus %u",
			 (unsigned)b->bus);
	} else {
		for (i = 0; i < nchain; i++) {
			ena_pci_bridge_read_regs(&io, &chain[i], &before[i]);
			ena_info("bar assign: bridge %02x:%02x.%u win to "
				 "0x%lx+0x%lx",
				 (unsigned)chain[i].bus, (unsigned)chain[i].dev,
				 (unsigned)chain[i].func, (unsigned long)ap,
				 (unsigned long)ap_size);
			if (ap + ap_size <= ENA_PCI_BAR_4G) {
				/* 32-bit apertures route through the
				 * non-prefetchable memory window only.
				 * Do not open the prefetchable window
				 * over the same range. [Ticket f37cf5d2ff] */
				mem_try++;
				if (ena_pci_bridge_mem_win_open(
					&io, &chain[i], ap, ap + ap_size))
					mem_ok++;
				else
					ena_warn("bar assign: bridge "
						 "%02x:%02x.%u mem window "
						 "write did not take",
						 (unsigned)chain[i].bus,
						 (unsigned)chain[i].dev,
						 (unsigned)chain[i].func);
			} else {
				ena_pci_bridge_open_win(&io, &chain[i], ap,
							ap + ap_size);
			}
			ena_pci_bridge_read_regs(&io, &chain[i], &after[i]);
		}
	}
	bar_dump_bridge_tree(&io, nchain > 0 ? chain : NULL,
			     nchain > 0 ? nchain : 0, b->bus);

	/* 4. Write the BARs and verify the readback. */
	placed = ena_pci_bar_place(&io, b, ap, ap_size, size, addr);
	{
		char *p = s_bridge_regs_line;
		int room = (int)sizeof(s_bridge_regs_line);

		btree_append(&p, &room, "pci: brregs n=%d",
			     nchain > 0 ? nchain : 0);
		for (i = 0; i < nchain; i++) {
			ena_pci_bridge_read_regs(&io, &chain[i], &assigned[i]);
			btree_append(
			    &p, &room,
			    " %02x:%02x.%u c=%04x/%04x/%04x"
			    " m=%08x/%08x/%08x p=%08x/%08x/%08x",
			    (unsigned)chain[i].bus, (unsigned)chain[i].dev,
			    (unsigned)chain[i].func, before[i].command,
			    after[i].command, assigned[i].command,
			    before[i].mem, after[i].mem, assigned[i].mem,
			    before[i].pref, after[i].pref, assigned[i].pref);
		}
		ena_info("%s", s_bridge_regs_line);
	}
	if (placed == -EIO) {
		bar_fail("BAR readback mismatch");
		return placed;
	}
	if (placed == -ENOSPC) {
		bar_fail("BARs do not fit aperture");
		return placed;
	}
	if (placed == 0) {
		bar_fail("no BAR placed");
		return -ENODEV;
	}

	{
		char *p = s_bar_line;
		int room = (int)sizeof(s_bar_line);
		int len;

		len = snprintf(
		    p, (size_t)room,
		    "pci: bar assign aperture=0x%lx size=0x%lx bars=%d",
		    (unsigned long)ap, (unsigned long)ap_size, placed);
		if (len > 0 && len < room) {
			p += len;
			room -= len;
		}
		for (i = 0; i < 6 && room > 2; i++) {
			if (addr[i] == 0)
				continue;
			len = snprintf(p, (size_t)room, " b%d=0x%lx/0x%lx", i,
				       (unsigned long)addr[i],
				       (unsigned long)size[i]);
			if (len <= 0 || len >= room)
				break;
			p += len;
			room -= len;
		}
		/* Window programming verdict, ring-safe: memwin=ok/n
		 * counts the chain bridges whose memory window read
		 * back covering. [Ticket 43fddb4065] */
		if (mem_try > 0 && room > 2) {
			len = snprintf(p, (size_t)room, " memwin=%d/%d", mem_ok,
				       mem_try);
			if (len > 0 && len < room) {
				p += len;
				room -= len;
			}
		}
		ena_info("%s", s_bar_line);
	}
	return 0;
}

#endif /* __Unikraft__ */
