/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

/*
 * PCI config path selection: ECAM first, x86 port I/O as fallback.
 *
 * On Nitro v4 and newer the UEFI firmware does not place the ENA
 * device in the legacy port-I/O view of bus 00. The device lives in
 * the PCIe topology the ACPI MCFG table describes. The driver finds
 * the RSDP in the EFI Configuration Table, walks XSDT or RSDT to the
 * MCFG table, maps the ECAM window through ena_plat_map_mmio(), and
 * routes every config access through it. Without an MCFG table the
 * driver keeps the port-I/O path, so existing BIOS boots see no
 * change. [Ticket f0ce614b47]
 *
 * The ACPI, EFI, and ECAM parse helpers below touch byte layouts
 * only. Host tests in tests/test_ecam.c build them against a mocked
 * memory layout. [Ticket f0ce614b47]
 */

#include <string.h>
#include <errno.h>

#include "ena.h"
#include "ena_pci_ecam.h"
#include "ena_pci_bar.h"

/* Ports 0xCF8 and 0xCFC: the legacy config address and data pair. */
#define ENA_PCI_CONFIG_ADDR 0xCF8u
#define ENA_PCI_CONFIG_DATA 0xCFCu

#define ENA_ACPI_RSDP_SIG "RSD PTR "
#define ENA_ACPI_RSDP_SIG_LEN 8
#define ENA_ACPI_RSDP_V1_LEN 20

/* Bound for garbage table lengths read from broken firmware. */
#define ENA_ACPI_MAX_ENTRIES 4096u

/* EFI Configuration Table GUIDs for the ACPI tables. */
static const struct ena_efi_guid efi_acpi10_guid = {
    0xeb9d2d30u,
    0x2d88u,
    0x11d3u,
    {0x9au, 0x16u, 0x00u, 0x90u, 0x27u, 0x3fu, 0xc1u, 0x4du},
};

static const struct ena_efi_guid efi_acpi20_guid = {
    0x8868e871u,
    0xe4f1u,
    0x11d3u,
    {0xbcu, 0x22u, 0x00u, 0x80u, 0xc7u, 0x3cu, 0x88u, 0x81u},
};

uint8_t ena_acpi_checksum(const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	uint8_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++)
		sum = (uint8_t)(sum + p[i]);
	return sum;
}

const void *ena_efi_find_rsdp(const struct ena_efi_sys_tbl *st)
{
	const struct ena_efi_cfg_tbl *ct;
	const void *rsdp10 = NULL;
	uint64_t count, i;

	if (!st)
		return NULL;
	count = st->num_cfg_entries;
	ct = st->cfg_table;
	if (!ct || count == 0 || count > ENA_ACPI_MAX_ENTRIES)
		return NULL;

	for (i = 0; i < count; i++) {
		if (memcmp(&ct[i].vendor_guid, &efi_acpi20_guid,
			   sizeof(efi_acpi20_guid)) == 0)
			return ct[i].vendor_table;
		if (memcmp(&ct[i].vendor_guid, &efi_acpi10_guid,
			   sizeof(efi_acpi10_guid)) == 0 &&
		    !rsdp10)
			rsdp10 = ct[i].vendor_table;
	}
	return rsdp10;
}

/* Return 1 when one root-table entry is the MCFG table, else 0. */
static int ena_acpi_sdt_is_mcfg(uint64_t tab_paddr)
{
	const struct ena_acpi_sdt_hdr *h =
	    (const struct ena_acpi_sdt_hdr *)(uintptr_t)tab_paddr;

	if (!h || memcmp(h->sig, "MCFG", 4) != 0)
		return 0;
	return 1;
}

/* Validate one MCFG table and copy all usable region entries. */
static int ena_acpi_parse_mcfg_all(uint64_t tab_paddr,
				   struct ena_pci_ecam_info *outs, int max)
{
	const struct ena_acpi_sdt_hdr *h =
	    (const struct ena_acpi_sdt_hdr *)(uintptr_t)tab_paddr;
	const uint8_t *base = (const uint8_t *)h;
	struct ena_acpi_mcfg_entry entry;
	uint32_t off, n, seen;
	int copied = 0;

	if (!h || h->tab_len < 60u || h->tab_len > 65536u)
		return -EINVAL;
	if (ena_acpi_checksum(h, (size_t)h->tab_len) != 0)
		return -EINVAL;

	/* Header (36) + reserved (8), then 16-byte region entries. */
	n = (h->tab_len - 44u) / 16u;
	if (n > ENA_ACPI_MAX_ENTRIES)
		return -EINVAL;

	for (off = 44u, seen = 0; seen < n; off += 16u, seen++) {
		memcpy(&entry, base + off, sizeof(entry));
		if (entry.base_address == 0 || entry.end_bus < entry.start_bus)
			continue;
		if (outs) {
			if (copied >= max)
				break;
			outs[copied].base = entry.base_address;
			outs[copied].segment = entry.segment;
			outs[copied].start_bus = entry.start_bus;
			outs[copied].end_bus = entry.end_bus;
			copied++;
		} else {
			copied++;
		}
	}
	return copied > 0 ? copied : -ENOENT;
}

/* Validate one MCFG table and copy the preferred region entry.
 * A segment-0 entry wins; else the first usable one. Walks entries
 * in one pass with O(1) stack. [Ticket 6ca1852457] */
static int ena_acpi_parse_mcfg(uint64_t tab_paddr,
			       struct ena_pci_ecam_info *out)
{
	const struct ena_acpi_sdt_hdr *h =
	    (const struct ena_acpi_sdt_hdr *)(uintptr_t)tab_paddr;
	const uint8_t *base = (const uint8_t *)h;
	struct ena_acpi_mcfg_entry entry;
	struct ena_pci_ecam_info first;
	uint32_t off, n, seen;
	int have_first = 0;

	if (!h || !out || h->tab_len < 60u || h->tab_len > 65536u)
		return -EINVAL;
	if (ena_acpi_checksum(h, (size_t)h->tab_len) != 0)
		return -EINVAL;

	n = (h->tab_len - 44u) / 16u;
	if (n > ENA_ACPI_MAX_ENTRIES)
		return -EINVAL;

	for (off = 44u, seen = 0; seen < n; off += 16u, seen++) {
		memcpy(&entry, base + off, sizeof(entry));
		if (entry.base_address == 0 || entry.end_bus < entry.start_bus)
			continue;
		if (entry.segment == 0) {
			out->base = entry.base_address;
			out->segment = entry.segment;
			out->start_bus = entry.start_bus;
			out->end_bus = entry.end_bus;
			return 0;
		}
		if (!have_first) {
			first.base = entry.base_address;
			first.segment = entry.segment;
			first.start_bus = entry.start_bus;
			first.end_bus = entry.end_bus;
			have_first = 1;
		}
	}
	if (!have_first)
		return -ENOENT;
	*out = first;
	return 0;
}

/* Walk RSDP to XSDT/RSDT and return the first MCFG table address.
 * Returns 0 and sets *tab_paddr on success, or -EINVAL / -ENOENT. */
static int ena_acpi_locate_mcfg(const struct ena_acpi_rsdp *rsdp,
				uint64_t *tab_paddr)
{
	const struct ena_acpi_sdt_hdr *root;
	uint64_t tab_paddr_v;
	uint32_t entries, i;
	uint64_t root_paddr;
	int is_xsdt;

	if (!rsdp)
		return -EINVAL;
	if (memcmp(rsdp->sig, ENA_ACPI_RSDP_SIG, ENA_ACPI_RSDP_SIG_LEN) != 0)
		return -EINVAL;
	if (ena_acpi_checksum(rsdp, ENA_ACPI_RSDP_V1_LEN) != 0)
		return -EINVAL;

	is_xsdt = (rsdp->revision >= 2);
	if (is_xsdt) {
		if (rsdp->tab_len < sizeof(*rsdp) || rsdp->tab_len > 4096u)
			return -EINVAL;
		if (ena_acpi_checksum(rsdp, (size_t)rsdp->tab_len) != 0)
			return -EINVAL;
		root_paddr = rsdp->xsdt_paddr;
	} else {
		root_paddr = rsdp->rsdt_paddr;
	}
	if (root_paddr == 0)
		return -ENOENT;

	root = (const struct ena_acpi_sdt_hdr *)(uintptr_t)root_paddr;
	if (!root || memcmp(root->sig, is_xsdt ? "XSDT" : "RSDT", 4) != 0)
		return -EINVAL;
	if (root->tab_len < sizeof(*root) || root->tab_len > 1u << 20)
		return -EINVAL;
	if (ena_acpi_checksum(root, (size_t)root->tab_len) != 0)
		return -EINVAL;

	entries =
	    (root->tab_len - (uint32_t)sizeof(*root)) / (is_xsdt ? 8u : 4u);
	if (entries > ENA_ACPI_MAX_ENTRIES)
		return -EINVAL;

	for (i = 0; i < entries; i++) {
		const uint8_t *ep = (const uint8_t *)root + sizeof(*root) +
				    i * (is_xsdt ? 8u : 4u);
		uint64_t t64 = 0;
		uint32_t t32 = 0;

		/* Copy the entry: the spec aligns tables to 4 bytes,
		 * so the u64 entries of an XSDT may be unaligned. */
		if (is_xsdt) {
			memcpy(&t64, ep, sizeof(t64));
			tab_paddr_v = t64;
		} else {
			memcpy(&t32, ep, sizeof(t32));
			tab_paddr_v = t32;
		}
		if (!ena_acpi_sdt_is_mcfg(tab_paddr_v))
			continue;
		*tab_paddr = tab_paddr_v;
		return 0;
	}
	return -ENOENT;
}

int ena_acpi_find_mcfg(const struct ena_acpi_rsdp *rsdp,
		       struct ena_pci_ecam_info *out)
{
	uint64_t tab_paddr;
	int ret;

	if (!out)
		return -EINVAL;
	ret = ena_acpi_locate_mcfg(rsdp, &tab_paddr);
	if (ret)
		return ret;
	return ena_acpi_parse_mcfg(tab_paddr, out);
}

int ena_acpi_find_mcfg_all(const struct ena_acpi_rsdp *rsdp,
			   struct ena_pci_ecam_info *outs, int max)
{
	uint64_t tab_paddr;
	int ret;

	ret = ena_acpi_locate_mcfg(rsdp, &tab_paddr);
	if (ret)
		return ret;
	return ena_acpi_parse_mcfg_all(tab_paddr, outs, max);
}

uint64_t ena_pci_ecam_reg_offset(uint8_t bus, uint8_t dev, uint8_t func,
				 uint32_t reg)
{
	return ((uint64_t)bus << 20) | ((uint64_t)(dev & 0x1Fu) << 15) |
	       ((uint64_t)(func & 0x7u) << 12) | (uint64_t)(reg & 0xFFFu);
}

uint8_t ena_pci_ecam_read8(const volatile void *win, uint8_t bus, uint8_t dev,
			   uint8_t func, uint32_t reg)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg);

	return *(const volatile uint8_t *)((const volatile uint8_t *)win + off);
}

uint16_t ena_pci_ecam_read16(const volatile void *win, uint8_t bus, uint8_t dev,
			     uint8_t func, uint32_t reg)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg & ~1u);

	return *(const volatile uint16_t *)((const volatile uint8_t *)win +
					    off);
}

uint32_t ena_pci_ecam_read32(const volatile void *win, uint8_t bus, uint8_t dev,
			     uint8_t func, uint32_t reg)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg & ~3u);

	return *(const volatile uint32_t *)((const volatile uint8_t *)win +
					    off);
}

void ena_pci_ecam_write8(volatile void *win, uint8_t bus, uint8_t dev,
			 uint8_t func, uint32_t reg, uint8_t val)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg);

	*(volatile uint8_t *)((volatile uint8_t *)win + off) = val;
}

void ena_pci_ecam_write16(volatile void *win, uint8_t bus, uint8_t dev,
			  uint8_t func, uint32_t reg, uint16_t val)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg & ~1u);

	*(volatile uint16_t *)((volatile uint8_t *)win + off) = val;
}

void ena_pci_ecam_write32(volatile void *win, uint8_t bus, uint8_t dev,
			  uint8_t func, uint32_t reg, uint32_t val)
{
	uint64_t off = ena_pci_ecam_reg_offset(bus, dev, func, reg & ~3u);

	*(volatile uint32_t *)((volatile uint8_t *)win + off) = val;
}

/* Config dword 0x00: low half = vendor, high half = device. */

/*
 * Walk buses start_bus..end_bus. The window starts at the region of
 * start_bus, so each access uses the bus number relative to the
 * window start. Hits record the absolute bus. The MCFG base address
 * names the start_bus region, so this matches ECAM as the ACPI spec
 * defines it. [Ticket f0ce614b47]
 *
 * With match_only set, hits carry ENA functions only. Otherwise they
 * carry every present function. The dump variant shows what ECAM
 * actually returns, which the fleet probe needs as evidence.
 */
static int ena_pci_ecam_walk(const volatile void *win, uint8_t start_bus,
			     uint8_t end_bus, struct ena_pci_scan_hit *hits,
			     int max_hits, int match_only)
{
	int found = 0;
	unsigned int bus_u;
	uint8_t dev, func, nfunc;

	if (!win)
		return 0;

	for (bus_u = start_bus; bus_u <= (unsigned int)end_bus; bus_u++) {
		uint8_t bus = (uint8_t)bus_u;
		uint8_t rel = (uint8_t)(bus - start_bus);

		for (dev = 0; dev < 32; dev++) {
			uint32_t vd =
			    ena_pci_ecam_read32(win, rel, dev, 0, 0x00);
			uint16_t vid = (uint16_t)(vd & 0xFFFFu);

			if (vid == 0xFFFFu || vid == 0x0000u)
				continue;

			/* Bit 7 of the header type marks a multi-function
			 * device. Same rule as the ukbus port-I/O probe. */
			nfunc = 1;
			if ((ena_pci_ecam_read32(win, rel, dev, 0, 0x0C) >>
			     16) &
			    0x80u)
				nfunc = 8;

			for (func = 0; func < nfunc; func++) {
				uint32_t rc;

				if (func > 0) {
					vd = ena_pci_ecam_read32(win, rel, dev,
								 func, 0x00);
					vid = (uint16_t)(vd & 0xFFFFu);
					if (vid == 0xFFFFu || vid == 0x0000u)
						continue;
				}
				if (match_only &&
				    !ena_pci_match_id((uint16_t)(vd & 0xFFFFu),
						      (uint16_t)(vd >> 16)))
					continue;
				rc = ena_pci_ecam_read32(win, rel, dev, func,
							 0x08);
				if (hits && found < max_hits) {
					hits[found].bus = bus;
					hits[found].dev = dev;
					hits[found].func = func;
					hits[found].vendor_id =
					    (uint16_t)(vd & 0xFFFFu);
					hits[found].device_id =
					    (uint16_t)(vd >> 16);
					hits[found].class_hi =
					    (uint8_t)(rc >> 24);
					hits[found].subclass =
					    (uint8_t)(rc >> 16);
				}
				found++;
			}
		}
		if (bus == end_bus)
			break; /* end_bus is uint8_t; stop before wrap */
	}
	return found;
}

int ena_pci_ecam_scan(const volatile void *win, uint8_t start_bus,
		      uint8_t end_bus, struct ena_pci_scan_hit *hits,
		      int max_hits)
{
	return ena_pci_ecam_walk(win, start_bus, end_bus, hits, max_hits, 1);
}

int ena_pci_ecam_dump(const volatile void *win, uint8_t start_bus,
		      uint8_t end_bus, struct ena_pci_scan_hit *devs,
		      int max_devs)
{
	return ena_pci_ecam_walk(win, start_bus, end_bus, devs, max_devs, 0);
}

#ifdef __Unikraft__

#include <stdio.h>

#include <uk/init.h>
#include <uk/bus.h>
#include <uk/plat/common/bootinfo.h>
#include <uk/arch/util.h>

#include "ena.h"
#include "ena_pci_ecam.h"

/* ECAM regions copied from the MCFG table. win stays NULL when the
 * mapping failed. abs_mode selects the offset math in a window:
 *  0 means offset 0 names start_bus, as the ACPI spec and Linux
 *  define it; 1 means offset 0 names bus 0, as the fork's ukbus
 *  ECAM driver computes it. Enumeration picks the mode that finds
 *  the device, and the accessors then keep that math per region.
 *  [Ticket f0ce614b47] */
#define ENA_ECAM_MAX_REGIONS 4
struct ena_ecam_region {
	volatile void *win;
	uint64_t base;
	uint16_t segment;
	uint8_t start_bus;
	uint8_t end_bus;
	uint8_t abs_mode;
};
static struct ena_ecam_region s_regions[ENA_ECAM_MAX_REGIONS];
static unsigned int s_nregions;

/* Region that answers one absolute bus number, or NULL. Buses
 * outside every region keep port I/O. That keeps the c6i case
 * working: its ENA sits on bus 0, which an MCFG region starting at
 * bus 1 does not cover. */
static struct ena_ecam_region *ena_ecam_region(uint8_t bus)
{
	unsigned int i;

	for (i = 0; i < s_nregions; i++) {
		if (!s_regions[i].win)
			continue;
		if (bus > s_regions[i].end_bus)
			continue;
		if (!s_regions[i].abs_mode && bus < s_regions[i].start_bus)
			continue;
		return &s_regions[i];
	}
	return NULL;
}

/* Window bus index for one absolute bus number. */
static uint8_t ena_ecam_off_bus(const struct ena_ecam_region *r, uint8_t bus)
{
	return r->abs_mode ? bus : (uint8_t)(bus - r->start_bus);
}

/* One lock for the port-I/O address and data pair. A second core can
 * write the address port between this core's address write and its
 * data access, so the pair needs a lock. [Ticket 6ea5533105] */
static uint32_t s_conf_lock;

/*
 * Snapshot of the selected config path. The boot print and the
 * probe-halt re-print share it. Nitro v4+ hosts hold about 2.8 KB of
 * console ring, so the probe build repeats this line as its last
 * output. [Ticket da09e89ac1]
 */
static char s_snapshot_buf[96];
static const char *s_snapshot = "pci: config path port-io (ECAM off)";

/* Short-form ECAM evidence for the same re-print. Empty when ECAM
 * is off or no window mapped. */
static char s_diag_buf[384];
static const char *s_diag = "";

const char *ena_pci_config_path_snapshot(void)
{
	return s_snapshot;
}

const char *ena_pci_ecam_diag_snapshot(void)
{
	return s_diag;
}

int ena_pci_config_path_is_ecam(void)
{
	return (s_nregions > 0);
}

/*
 * Root bus for the bridge walk in src/ena_pci_bar.c. An
 * absolute-mode fabric names bus 0 at offset 0, so the walk starts
 * there. A spec-mode region starts at its own start_bus. With no
 * region mapped the answer is 0 and no device reaches this path.
 * [Ticket e6cded59ef]
 */
uint8_t ena_pci_ecam_root_bus(void)
{
	unsigned int i;

	for (i = 0; i < s_nregions; i++)
		if (s_regions[i].abs_mode)
			return 0;
	return s_nregions ? s_regions[0].start_bus : 0;
}

/*
 * Largest bus number any mapped ECAM region covers. The bridge-tree
 * diagnostic in src/ena_pci_bar.c bounds its scan with it.
 * [Ticket 43fddb4065]
 */
uint8_t ena_pci_ecam_max_bus(void)
{
	uint8_t max = 0;
	unsigned int i;

	for (i = 0; i < s_nregions; i++)
		if (s_regions[i].end_bus > max)
			max = s_regions[i].end_bus;
	return max;
}

/*
 * Copy the physical span of every mapped ECAM window into out, as
 * avoid ranges for the aperture search. These windows are live
 * MMIO. [Ticket e6cded59ef]
 */
int ena_pci_ecam_window_spans(struct ena_mem_range *out, int max)
{
	int n = 0;
	unsigned int i;

	for (i = 0; i < s_nregions && n < max; i++) {
		out[n].start = s_regions[i].base;
		out[n].end = s_regions[i].base +
			     (((uint64_t)s_regions[i].end_bus + 1u) << 20);
		out[n].is_ram = 0;
		n++;
	}
	return n;
}

uint32_t ena_pci_conf_read32(uint8_t bus, uint8_t dev, uint8_t func,
			     uint32_t reg)
{
	struct ena_ecam_region *r = ena_ecam_region(bus);
	uint32_t val;

	if (r)
		return ena_pci_ecam_read32(r->win, ena_ecam_off_bus(r, bus),
					   dev, func, reg);

	if (reg >= 0x100u)
		return 0xFFFFFFFFu;

	ena_spin_lock(&s_conf_lock);
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_ADDR,
			    (1u << 31) | ((uint32_t)bus << 16) |
				((uint32_t)dev << 11) | ((uint32_t)func << 8) |
				(reg & 0xFC));
	val = uk_arch_x86_64_inl(ENA_PCI_CONFIG_DATA);
	ena_spin_unlock(&s_conf_lock);
	return val;
}

void ena_pci_conf_write32(uint8_t bus, uint8_t dev, uint8_t func, uint32_t reg,
			  uint32_t val)
{
	struct ena_ecam_region *r = ena_ecam_region(bus);

	if (r) {
		ena_pci_ecam_write32(r->win, ena_ecam_off_bus(r, bus), dev,
				     func, reg, val);
		return;
	}
	if (reg >= 0x100u)
		return;

	ena_spin_lock(&s_conf_lock);
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_ADDR,
			    (1u << 31) | ((uint32_t)bus << 16) |
				((uint32_t)dev << 11) | ((uint32_t)func << 8) |
				(reg & 0xFC));
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_DATA, val);
	ena_spin_unlock(&s_conf_lock);
}

/*
 * Single-byte config access. The ECAM window names one byte at
 * home. The port-I/O path asserts one byte lane of the data port.
 * The bridge window opener uses this form as a fallback when a
 * dword write does not read back. [Ticket 43fddb4065]
 */
uint8_t ena_pci_conf_read8(uint8_t bus, uint8_t dev, uint8_t func, uint32_t reg)
{
	struct ena_ecam_region *r = ena_ecam_region(bus);
	uint8_t val;

	if (r)
		return ena_pci_ecam_read8(r->win, ena_ecam_off_bus(r, bus), dev,
					  func, reg);
	if (reg >= 0x100u)
		return 0xFFu;

	ena_spin_lock(&s_conf_lock);
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_ADDR,
			    (1u << 31) | ((uint32_t)bus << 16) |
				((uint32_t)dev << 11) | ((uint32_t)func << 8) |
				(reg & 0xFC));
	val = uk_arch_x86_64_inb(ENA_PCI_CONFIG_DATA + (reg & 3u));
	ena_spin_unlock(&s_conf_lock);
	return val;
}

void ena_pci_conf_write8(uint8_t bus, uint8_t dev, uint8_t func, uint32_t reg,
			 uint8_t val)
{
	struct ena_ecam_region *r = ena_ecam_region(bus);

	if (r) {
		ena_pci_ecam_write8(r->win, ena_ecam_off_bus(r, bus), dev, func,
				    reg, val);
		return;
	}
	if (reg >= 0x100u)
		return;

	ena_spin_lock(&s_conf_lock);
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_ADDR,
			    (1u << 31) | ((uint32_t)bus << 16) |
				((uint32_t)dev << 11) | ((uint32_t)func << 8) |
				((uint32_t)reg & 0xFCu));
	uk_arch_x86_64_outb(ENA_PCI_CONFIG_DATA + (reg & 3u), val);
	ena_spin_unlock(&s_conf_lock);
}

#if defined(CONFIG_LIBENA_PCI_ECAM) && CONFIG_LIBENA_PCI_ECAM

#include <stdarg.h>

/* True when the driver already owns at least one ENA device.
 * Implemented in src/ena_pci.c. */
int ena_pci_devices_bound(void);

/* Scan one ECAM window for ENA devices and bind each one. The bus
 * arguments are window offsets: pass start_bus..end_bus for spec
 * math, or 0..end_bus for absolute math. Return the number of
 * devices added. Implemented in src/ena_pci.c. */
int ena_pci_ecam_enumerate_from(volatile void *win, uint8_t start_bus,
				uint8_t end_bus);

/* Append one formatted piece to the diagnostic buffer. */
static void ena_diag_append(char **p, size_t *room, const char *fmt, ...)
{
	va_list ap;
	int len;

	if (*room < 2)
		return;
	va_start(ap, fmt);
	len = vsnprintf(*p, *room, fmt, ap);
	va_end(ap);
	if (len < 0)
		return;
	if ((size_t)len >= *room)
		len = (int)*room - 1;
	*p += len;
	*room -= (size_t)len;
}

/*
 * Record what the mapped windows really return. Print the first two
 * config dwords of the first window, then every function the dump
 * finds across all windows. The boot prints carry the detail; the
 * snapshot carries a short form past the console ring truncation.
 * All ones at offset 0 means the fabric answers empty there. Zeros
 * mean the window does not reach config space at all.
 * [Ticket f0ce614b47]
 */
static void ena_pci_ecam_diag_build(void)
{
	struct ena_pci_scan_hit devs[16];
	size_t room = sizeof(s_diag_buf);
	char *p = s_diag_buf;
	unsigned int i, j;
	uint32_t rd0, rd1;
	int total = 0;

	rd0 = ena_pci_ecam_read32(s_regions[0].win, 0, 0, 0, 0x00);
	rd1 = s_regions[0].end_bus >= 1
		  ? ena_pci_ecam_read32(s_regions[0].win, 1, 0, 0, 0x00)
		  : 0;
	ena_info("ecam: raw dwords at off 0 and 1M: 0x%08x 0x%08x", rd0, rd1);

	ena_diag_append(&p, &room,
			"ecam diag rd0=0x%08x rd1M=0x%08x devs:", rd0, rd1);
	for (i = 0; i < s_nregions; i++) {
		int nd = ena_pci_ecam_dump(
		    s_regions[i].win, 0, s_regions[i].end_bus, devs,
		    (int)(sizeof(devs) / sizeof(devs[0])));

		total += nd;
		ena_info(
		    "ecam: region %u offset bus 0..%u holds %d function(s)", i,
		    (unsigned)s_regions[i].end_bus, nd);
		for (j = 0;
		     j < (unsigned int)nd && j < sizeof(devs) / sizeof(devs[0]);
		     j++) {
			ena_info(
			    "ecam: dev %02x:%02x.%u %04x:%04x cls %02x%02x",
			    (unsigned)devs[j].bus, (unsigned)devs[j].dev,
			    (unsigned)devs[j].func, devs[j].vendor_id,
			    devs[j].device_id, devs[j].class_hi,
			    devs[j].subclass);
			if (j < 12)
				ena_diag_append(
				    &p, &room, " %02x:%02x.%u %04x:%04x",
				    (unsigned)devs[j].bus,
				    (unsigned)devs[j].dev,
				    (unsigned)devs[j].func, devs[j].vendor_id,
				    devs[j].device_id);
		}
	}
	ena_diag_append(&p, &room, " n=%d", total);
	s_diag = s_diag_buf;
}

/*
 * Find every ECAM region in the MCFG table, map each window, and
 * route config accesses by bus. On any discovery or map failure the
 * driver keeps port I/O and the reason is printed once.
 */
static void ena_pci_ecam_setup(void)
{
	const struct ukplat_bootinfo *bi;
	const struct ena_efi_sys_tbl *st;
	const struct ena_acpi_rsdp *rsdp;
	struct ena_pci_ecam_info infos[ENA_ECAM_MAX_REGIONS];
	const char *reason = NULL;
	unsigned int i;
	int n;

	bi = ukplat_bootinfo_get();
	if (!bi || bi->efi_st == 0) {
		reason = "no EFI system table";
		goto fallback;
	}

	/* libukacpi parses the ACPI tables from this same chain in
	 * every UEFI build, so paging already maps these table
	 * regions. No extra map is needed here. [Ticket 757eb23525] */
	st = (const struct ena_efi_sys_tbl *)(uintptr_t)bi->efi_st;
	rsdp = ena_efi_find_rsdp(st);
	if (!rsdp) {
		reason = "no ACPI RSDP in EFI tables";
		goto fallback;
	}

	n = ena_acpi_find_mcfg_all(rsdp, infos, ENA_ECAM_MAX_REGIONS);
	if (n == -ENOENT) {
		reason = "no MCFG table";
		goto fallback;
	}
	if (n < 0) {
		reason = "ACPI table checksum or format error";
		goto fallback;
	}

	for (i = 0; i < (unsigned int)n && i < ENA_ECAM_MAX_REGIONS &&
		    s_nregions < ENA_ECAM_MAX_REGIONS;
	     i++) {
		/* Cover offsets 0..end_bus. That holds the spec view
		 * (start_bus at offset 0) and the absolute view (bus
		 * 0 at offset 0) in one mapping. */
		uint64_t span = ((uint64_t)infos[i].end_bus + 1u) << 20;
		void *win = ena_plat_map_mmio(infos[i].base, span, "pci_ecam");

		ena_info(
		    "ecam: mcfg region %u seg=%u base=0x%lx bus=%u-%u", i,
		    (unsigned)infos[i].segment, (unsigned long)infos[i].base,
		    (unsigned)infos[i].start_bus, (unsigned)infos[i].end_bus);
		if (!win) {
			ena_warn("ecam: region %u map failed", i);
			continue;
		}
		s_regions[s_nregions].win = (volatile void *)win;
		s_regions[s_nregions].base = infos[i].base;
		s_regions[s_nregions].segment = infos[i].segment;
		s_regions[s_nregions].start_bus = infos[i].start_bus;
		s_regions[s_nregions].end_bus = infos[i].end_bus;
		s_regions[s_nregions].abs_mode = 0;

		/* Prove the window takes writes now, on the last
		 * page the map covers. The read-back of a
		 * read-only config register is the safe target:
		 * hardware drops writes to it. A read-only page
		 * faults here, at a point that names itself,
		 * rather than at the first BAR write later. The
		 * EFI stub maps the reserved window read-only, so
		 * ena_plat_map_mmio() must raise the permission.
		 * [Ticket e6cded59ef] */
		{
			uint8_t offb = infos[i].end_bus;

			ena_pci_ecam_write32(
			    (volatile void *)win, offb, 31, 7, 0x00,
			    ena_pci_ecam_read32((volatile void *)win, offb, 31,
						7, 0x00));
			ena_info("ecam: region %u window rw ok", i);
		}
		s_nregions++;
	}
	if (!s_nregions) {
		reason = "ECAM window map failed";
		goto fallback;
	}

	snprintf(s_snapshot_buf, sizeof(s_snapshot_buf),
		 "pci: config path ecam base=0x%lx bus=%u-%u",
		 (unsigned long)s_regions[0].base,
		 (unsigned)s_regions[0].start_bus,
		 (unsigned)s_regions[0].end_bus);
	s_snapshot = s_snapshot_buf;
	ena_info("%s", s_snapshot_buf);

	ena_pci_ecam_diag_build();

	/* ukbus already probed the port-I/O view. When it bound the
	 * ENA, the device is visible on both paths and nothing more
	 * is needed. */
	if (ena_pci_devices_bound())
		return;

	/* Pass A: PCI Firmware Spec 4.1.2 absolute addressing (base is
	 * Bus 0, scan start_bus..end_bus) across all MCFG regions.
	 * [Ticket 900c11b67b] */
	{
		int total_added = 0;

		for (i = 0; i < s_nregions; i++)
			s_regions[i].abs_mode = 1;
		for (i = 0; i < s_nregions; i++) {
			const volatile void *start_win =
			    (const volatile uint8_t *)s_regions[i].win +
			    ((uint64_t)s_regions[i].start_bus << 20);

			total_added += ena_pci_ecam_enumerate_from(
			    start_win, s_regions[i].start_bus,
			    s_regions[i].end_bus);
		}
		if (total_added > 0)
			return;

		/* Pass B: fallback for firmware whose MCFG base points at
		 * start_bus rather than Bus 0. */
		for (i = 0; i < s_nregions; i++)
			s_regions[i].abs_mode = 0;
		for (i = 0; i < s_nregions; i++)
			total_added += ena_pci_ecam_enumerate_from(
			    s_regions[i].win, s_regions[i].start_bus,
			    s_regions[i].end_bus);
		if (total_added > 0)
			return;
	}
	ena_warn("pci: ecam: no ENA device in %u region(s)",
		 (unsigned)s_nregions);
	return;

fallback:
	snprintf(s_snapshot_buf, sizeof(s_snapshot_buf),
		 "pci: config path port-io (%s)", reason);
	s_snapshot = s_snapshot_buf;
	ena_info("%s", s_snapshot_buf);
}

/*
 * ukbus probe runs in this class at priority UK_BUS_INIT_PRIO. Run
 * after it, still before the library class, so lwIP sees the netdev
 * at its own init. [Ticket f0ce614b47]
 */
static int ena_pci_ecam_initcall(struct uk_init_ctx *ictx)
{
	(void)ictx;
	ena_pci_ecam_setup();
	return 0;
}

uk_initcall_class_prio(ena_pci_ecam_initcall, 0, UK_INIT_CLASS_PLAT,
		       UK_PRIO_AFTER(UK_BUS_INIT_PRIO));

#endif /* CONFIG_LIBENA_PCI_ECAM */

#endif /* __Unikraft__ */
