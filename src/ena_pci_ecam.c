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

/* Validate one MCFG table and copy the first usable region entry. */
static int ena_acpi_parse_mcfg(uint64_t tab_paddr,
			       struct ena_pci_ecam_info *out)
{
	const struct ena_acpi_sdt_hdr *h =
	    (const struct ena_acpi_sdt_hdr *)(uintptr_t)tab_paddr;
	const uint8_t *base = (const uint8_t *)h;
	struct ena_acpi_mcfg_entry entry, best;
	uint32_t off, n, seen = 0;
	int have_best = 0;

	if (!h || h->tab_len < 60u || h->tab_len > 65536u)
		return -EINVAL;
	if (ena_acpi_checksum(h, (size_t)h->tab_len) != 0)
		return -EINVAL;

	/* Header (36) + reserved (8), then 16-byte region entries. */
	n = (h->tab_len - 44u) / 16u;
	if (n > ENA_ACPI_MAX_ENTRIES)
		return -EINVAL;

	for (off = 44u; seen < n; off += 16u, seen++) {
		memcpy(&entry, base + off, sizeof(entry));
		if (entry.end_bus < entry.start_bus)
			continue;
		if (!have_best || entry.segment == 0) {
			best = entry;
			have_best = 1;
			if (entry.segment == 0)
				break;
		}
	}
	if (!have_best)
		return -ENOENT;

	out->base = best.base_address;
	out->segment = best.segment;
	out->start_bus = best.start_bus;
	out->end_bus = best.end_bus;
	return 0;
}

int ena_acpi_find_mcfg(const struct ena_acpi_rsdp *rsdp,
		       struct ena_pci_ecam_info *out)
{
	const struct ena_acpi_sdt_hdr *root;
	uint64_t tab_paddr;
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
		if (ena_acpi_checksum(rsdp, sizeof(*rsdp)) != 0)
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
			tab_paddr = t64;
		} else {
			memcpy(&t32, ep, sizeof(t32));
			tab_paddr = t32;
		}
		if (!ena_acpi_sdt_is_mcfg(tab_paddr))
			continue;
		return ena_acpi_parse_mcfg(tab_paddr, out);
	}
	return -ENOENT;
}

uint64_t ena_pci_ecam_reg_offset(uint8_t bus, uint8_t dev, uint8_t func,
				 uint32_t reg)
{
	return ((uint64_t)bus << 20) | ((uint64_t)dev << 15) |
	       ((uint64_t)func << 12) | (uint64_t)reg;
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
 * Scan buses start_bus..end_bus. The window starts at the region of
 * start_bus, so each access uses the bus number relative to the
 * window start. Hits record the absolute bus. The MCFG base address
 * names the start_bus region, so this matches ECAM as the ACPI spec
 * defines it. [Ticket f0ce614b47]
 */
int ena_pci_ecam_scan(const volatile void *win, uint8_t start_bus,
		      uint8_t end_bus, struct ena_pci_scan_hit *hits,
		      int max_hits)
{
	int found = 0;
	uint8_t bus, dev, func, nfunc;

	if (!win)
		return 0;

	for (bus = start_bus; bus <= end_bus; bus++) {
		uint8_t rel = (uint8_t)(bus - start_bus);

		for (dev = 0; dev < 32; dev++) {
			uint32_t vd =
			    ena_pci_ecam_read32(win, rel, dev, 0, 0x00);

			if ((vd & 0xFFFFu) == 0xFFFFu)
				continue;

			/* Bit 7 of the header type marks a multi-function
			 * device. Same rule as the ukbus port-I/O probe. */
			nfunc = 1;
			if ((ena_pci_ecam_read32(win, rel, dev, 0, 0x0C) >>
			     16) &
			    0x80u)
				nfunc = 8;

			for (func = 0; func < nfunc; func++) {
				if (func > 0) {
					vd = ena_pci_ecam_read32(win, rel, dev,
								 func, 0x00);
					if ((vd & 0xFFFFu) == 0xFFFFu)
						continue;
				}
				if (!ena_pci_match_id((uint16_t)(vd & 0xFFFFu),
						      (uint16_t)(vd >> 16)))
					continue;
				if (hits && found < max_hits) {
					hits[found].bus = bus;
					hits[found].dev = dev;
					hits[found].func = func;
					hits[found].vendor_id =
					    (uint16_t)(vd & 0xFFFFu);
					hits[found].device_id =
					    (uint16_t)(vd >> 16);
				}
				found++;
			}
		}
		if (bus == end_bus)
			break; /* end_bus is uint8_t; stop before wrap */
	}
	return found;
}

#ifdef __Unikraft__

#include <stdio.h>

#include <uk/init.h>
#include <uk/bus.h>
#include <uk/plat/common/bootinfo.h>
#include <uk/arch/util.h>

#include "ena.h"
#include "ena_pci_ecam.h"

/* The mapped ECAM window, or NULL to keep port I/O. The MCFG base
 * address names the start_bus region, so window offsets use the bus
 * number relative to start_bus. Config callers pass absolute bus
 * numbers; the accessors below subtract start_bus. */
static volatile void *s_ecam_win;
static uint8_t s_ecam_start_bus;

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

const char *ena_pci_config_path_snapshot(void)
{
	return s_snapshot;
}

int ena_pci_config_path_is_ecam(void)
{
	return (s_ecam_win != NULL);
}

uint32_t ena_pci_conf_read32(uint8_t bus, uint8_t dev, uint8_t func,
			     uint32_t reg)
{
	uint32_t val;

	if (s_ecam_win)
		return ena_pci_ecam_read32(s_ecam_win,
					   (uint8_t)(bus - s_ecam_start_bus),
					   dev, func, reg);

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
	if (s_ecam_win) {
		ena_pci_ecam_write32(s_ecam_win,
				     (uint8_t)(bus - s_ecam_start_bus), dev,
				     func, reg, val);
		return;
	}

	ena_spin_lock(&s_conf_lock);
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_ADDR,
			    (1u << 31) | ((uint32_t)bus << 16) |
				((uint32_t)dev << 11) | ((uint32_t)func << 8) |
				(reg & 0xFC));
	uk_arch_x86_64_outl(ENA_PCI_CONFIG_DATA, val);
	ena_spin_unlock(&s_conf_lock);
}

#if defined(CONFIG_LIBENA_PCI_ECAM) && CONFIG_LIBENA_PCI_ECAM

/* True when the driver already owns at least one ENA device.
 * Implemented in src/ena_pci.c. */
int ena_pci_devices_bound(void);

/* Scan the ECAM window for ENA devices and bind each one.
 * Implemented in src/ena_pci.c. */
void ena_pci_ecam_enumerate_from(volatile void *win, uint8_t start_bus,
				 uint8_t end_bus);

/*
 * Find the ECAM region and switch config accesses to it. On any
 * failure the driver keeps port I/O and the reason is printed once.
 */
static void ena_pci_ecam_setup(void)
{
	const struct ukplat_bootinfo *bi;
	const struct ena_efi_sys_tbl *st;
	const struct ena_acpi_rsdp *rsdp;
	struct ena_pci_ecam_info info;
	const char *reason = NULL;
	uint64_t span;
	void *win;
	int ret;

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

	ret = ena_acpi_find_mcfg(rsdp, &info);
	if (ret == -ENOENT) {
		reason = "no MCFG table";
		goto fallback;
	}
	if (ret) {
		reason = "ACPI table checksum or format error";
		goto fallback;
	}

	/* The base address names the start_bus region. Cover
	 * start_bus..end_bus only; offsets then stay relative. */
	span = ((uint64_t)info.end_bus - info.start_bus + 1u) << 20;
	win = ena_plat_map_mmio(info.base, span, "pci_ecam");
	if (!win) {
		reason = "ECAM window map failed";
		goto fallback;
	}

	s_ecam_win = (volatile void *)win;
	s_ecam_start_bus = info.start_bus;
	snprintf(s_snapshot_buf, sizeof(s_snapshot_buf),
		 "pci: config path ecam base=0x%lx bus=%u-%u",
		 (unsigned long)info.base, (unsigned)info.start_bus,
		 (unsigned)info.end_bus);
	s_snapshot = s_snapshot_buf;
	ena_info("%s", s_snapshot_buf);

	/* ukbus already probed the port-I/O view. When it bound the
	 * ENA, the device is visible on both paths and nothing more
	 * is needed. When it did not, find the device through ECAM. */
	if (ena_pci_devices_bound())
		return;
	ena_pci_ecam_enumerate_from(s_ecam_win, info.start_bus, info.end_bus);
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