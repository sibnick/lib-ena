/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#ifndef LIBENA_ENA_PCI_BAR_H
#define LIBENA_ENA_PCI_BAR_H

#include <stdint.h>
#include <stddef.h>

/*
 * Driver-side PCI BAR assignment for UEFI boots that leave the BARs
 * unset. UEFI firmware on Nitro v4 and newer boots through the legacy
 * port-I/O alias view and assigns BARs only there. The ENA behind the
 * native fabric reads back BARs with no address, so the driver must
 * assign them itself over ECAM. [Ticket e6cded59ef]
 *
 * The helpers in the first half of this header are host-portable:
 * they take a config access vector and plain range tables. Host
 * tests in tests/test_bar_assign.c build them against a mocked
 * fabric. The second half is the Unikraft glue that runs the full
 * pipeline during ECAM enumeration.
 */

/* One config-space function, by address. */
struct ena_pci_bdf {
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
};

/*
 * Config dword access vector. The Unikraft glue routes it through
 * ena_pci_conf_read32/write32, so every access follows the ECAM
 * region that owns the bus. Host tests route it through a mock
 * fabric model.
 */
struct ena_pci_cfg_io {
	uint32_t (*read32)(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			   uint32_t reg);
	void (*write32)(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			uint32_t reg, uint32_t val);
	void *ctx;
	/*
	 * Byte form, NULL when the path cannot name a single byte.
	 * Window openers fall back to this form when a dword write
	 * does not read back. [Ticket 43fddb4065]
	 */
	uint8_t (*read8)(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
			 uint32_t reg);
	void (*write8)(void *ctx, uint8_t bus, uint8_t dev, uint8_t func,
		       uint32_t reg, uint8_t val);
};

/* Raw bridge config values for the routing diagnostic. */
struct ena_pci_bridge_regs {
	uint32_t command;
	uint32_t mem;
	uint32_t pref;
};

/* Read the command and window registers without changing them. */
void ena_pci_bridge_read_regs(const struct ena_pci_cfg_io *io,
			      const struct ena_pci_bdf *br,
			      struct ena_pci_bridge_regs *regs);

/* BAR kinds decoded from the low dword type bits. */
#define ENA_PCI_BAR_NONE 0  /* no address, not memory, or zero */
#define ENA_PCI_BAR_IO 1    /* I/O space BAR */
#define ENA_PCI_BAR_MEM32 2 /* 32-bit memory BAR */
#define ENA_PCI_BAR_MEM64 3 /* 64-bit memory BAR, pair with the next */

/* Classify one BAR low dword by its type bits. */
int ena_pci_bar_type(uint32_t bar_lo);

/*
 * Read one BAR address with the type bits stripped. A 64-bit BAR
 * joins its low and high dwords.
 */
uint64_t ena_pci_bar_get(const struct ena_pci_cfg_io *io,
			 const struct ena_pci_bdf *b, uint32_t reg);

/*
 * Size one BAR by the standard probe: save both dwords, write all
 * ones, read the decode mask, restore. The memory type bits sit
 * inside the low mask, so ena_pci_bar_size_from_mask() removes them
 * from the size math. A 64-bit BAR combines both masks. Returns the
 * size in bytes, or 0 for an unimplemented BAR.
 */
uint64_t ena_pci_bar_size_of(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *b, uint32_t reg);

/*
 * Return 1 when BAR0 carries no address (zero or type bits only),
 * so the device needs driver-side assignment. Return 0 when BAR0 is
 * assigned or the function is I/O space. Assigned BARs are never
 * touched by any path in this file.
 */
int ena_pci_bar_needs_assign(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *b);

/* One physical address range from the boot memory map. */
struct ena_mem_range {
	uint64_t start;
	uint64_t end; /* exclusive */
	int is_ram;   /* 1 when RAM backs the range */
};

/*
 * Largest end address in the table. With ram_only set, only ranges
 * marked as RAM count. Return 0 for an empty table.
 */
uint64_t ena_mem_top(const struct ena_mem_range *regs, int n, int ram_only);

/*
 * First free aligned span in [min_start, max_end) that overlaps no
 * occupied range. The walk skips forward over each occupied range it
 * meets. Pass align 0 for natural power-of-two alignment of the
 * size, or a fixed power-of-two alignment. Pass max_end 0 for no
 * upper bound. Return the start address and store the used alignment
 * in align_out, or 0 when no span fits.
 */
uint64_t ena_mem_first_free(const struct ena_mem_range *occ, int n,
			    uint64_t size, uint64_t min_start, uint64_t max_end,
			    uint64_t align, uint64_t *align_out);

/*
 * Exact span the BARs need: lay the sized BARs from offset 0 the
 * way ena_pci_bar_place() does, each on its own alignment, and
 * return the end offset. The sum of the sizes can under-count the
 * alignment gaps, so size the aperture with this instead. Return 0
 * when no slot carries a size.
 */
uint64_t ena_pci_bar_place_span(const uint64_t size[6]);

/*
 * Walk bridges from root_bus down to target_bus. Fill chain with
 * every bridge between the root bus and the target, ending with the
 * bridge whose secondary bus is target_bus. Return the chain
 * length, or -1 when no chain reaches the target. The walk visits
 * at most max entries and 8 hops.
 */
int ena_pci_bridge_chain(const struct ena_pci_cfg_io *io, uint8_t root_bus,
			 uint8_t target_bus, struct ena_pci_bdf *chain,
			 int max);

/*
 * Find the bridge chain above target_bus by walking upstream: take
 * the bridge whose secondary equals the current bus, then repeat on
 * that bridge's primary, until no bridge claims the bus. Use it
 * when ena_pci_bridge_chain() fails because the fabric hides its
 * root-port hop above the visible view, the c7a case. Scan buses
 * first_bus..last_bus. Fill chain root-first. Return the chain
 * length, or -1 when no bridge claims target_bus.
 * [Ticket 43fddb4065]
 */
int ena_pci_bridge_chain_up(const struct ena_pci_cfg_io *io, uint8_t first_bus,
			    uint8_t last_bus, uint8_t target_bus,
			    struct ena_pci_bdf *chain, int max);

/*
 * Return 1 when the bridge prefetchable memory window already
 * covers [start, end), else 0. The check decodes the 64-bit prefetch
 * base and limit registers, and the 32-bit form when the base
 * window holds no 64-bit pointer.
 */
int ena_pci_bridge_win_covers(const struct ena_pci_cfg_io *io,
			      const struct ena_pci_bdf *br, uint64_t start,
			      uint64_t end);

/*
 * Program the bridge prefetchable memory window to cover
 * [start, end) with the 64-bit form, and set the Memory Space
 * Enable command bit. Widen over any range already open, so a
 * firmware range below the bridge keeps decoding. Leave the window
 * registers alone when they already cover the range. start must be
 * 1 MiB aligned and the window end rounds up to a 1 MiB limit.
 */
void ena_pci_bridge_open_win(const struct ena_pci_cfg_io *io,
			     const struct ena_pci_bdf *br, uint64_t start,
			     uint64_t end);

/*
 * Return 1 when the bridge non-prefetchable memory window at 0x20
 * already covers [start, end), else 0. A disabled window (base
 * above limit) covers nothing. [Ticket 43fddb4065]
 */
int ena_pci_bridge_mem_win_covers(const struct ena_pci_cfg_io *io,
				  const struct ena_pci_bdf *br, uint64_t start,
				  uint64_t end);

/*
 * Program the bridge non-prefetchable memory window to cover
 * [start, end), widening over any range already open, and set the
 * Memory Space Enable command bit. Leave the registers alone when
 * the window already covers the range. A non-prefetchable BAR
 * routes only through this window, so every ancestor bridge of a
 * 32-bit aperture needs it. start is 1 MiB aligned; the window is
 * 32-bit, 1 MiB granular. A dword write to 0x20 is verified by read
 * back; when it does not take and the path offers byte access, the
 * opener retries with byte writes and returns the final state.
 * [Ticket 43fddb4065]
 */
int ena_pci_bridge_mem_win_open(const struct ena_pci_cfg_io *io,
				const struct ena_pci_bdf *br, uint64_t start,
				uint64_t end);

/*
 * Place, write, and verify all present BARs of one device inside
 * [aperture, aperture + ap_size). Walk the sizes table; skip IO
 * BARs, unimplemented BARs (size 0), and the high half of a 64-bit
 * pair. Each BAR lands on its own alignment. Write the low dword
 * with the original type bits kept and the high dword for 64-bit
 * pairs, then read both back. Fill addr with the chosen addresses
 * (0 where nothing was written). Return the number of BARs written
 * on success, or -EIO when one readback does not match.
 */
int ena_pci_bar_place(const struct ena_pci_cfg_io *io,
		      const struct ena_pci_bdf *b, uint64_t aperture,
		      uint64_t ap_size, const uint64_t size[6],
		      uint64_t addr[6]);

/* ---- Unikraft glue ---- */

#ifdef __Unikraft__

/*
 * Run the full assignment for one bound device whose BAR0 is
 * unassigned: size the BARs, build the occupied table from the boot
 * memory map, the ECAM windows, the fixed platform ranges, and the
 * BARs already assigned on the host buses, pick the aperture, open
 * the bridge chain, place the BARs, and print the verdict line
 * "pci: bar assign aperture=0x... ...". Return 0 when every present
 * BAR is written and verified, or a negative errno. The ECAM
 * enumeration path calls this before the normal probe. Port-I/O
 * guests never reach it, and a device with assigned BARs returns 0
 * after one read.
 */
int ena_pci_bar_try_assign(const struct ena_pci_bdf *b);

/*
 * One-line copy of the last bar-assign verdict, empty when no
 * assignment ran. The boot print and the probe-halt re-print share
 * it, because the host console ring holds about 2.8 KB.
 */
const char *ena_pci_bar_assign_snapshot(void);

/* Read-only bridge command and window snapshots around assignment. */
const char *ena_pci_bridge_regs_snapshot(void);

/*
 * One-line bridge-tree forensic snapshot: "pci: brtree n=<n>
 * tgt=<bus> path=<chain> <bdf>><sec>-<sub> m<base>-<limit> ...".
 * It lists every bridge the ECAM view holds with its window state,
 * empty when no assignment ran. The boot print and the probe-halt
 * re-print share it. [Ticket 43fddb4065]
 */
const char *ena_pci_bridge_tree_snapshot(void);

#else /* __Unikraft__ */

static inline int ena_pci_bar_try_assign(const struct ena_pci_bdf *b)
{
	(void)b;
	return -1;
}

#endif /* __Unikraft__ */

#endif /* LIBENA_ENA_PCI_BAR_H */
