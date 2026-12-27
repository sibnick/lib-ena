/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

/*
 * Host tests for the ECAM config path. [Ticket f0ce614b47]
 *
 * The tests build a mock memory layout in host buffers: a fake RSDP,
 * XSDT or RSDT, and MCFG table; an EFI system table whose
 * configuration table array points at the RSDP; and a mock ECAM
 * config window. They check MCFG discovery, the address math for
 * dword, word, and byte accesses, the checksum reject paths, and the
 * fallback when no MCFG table is present.
 */

/* MAP_32BIT: the mock RSDT form stores 32-bit table addresses. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "ena_pci_ecam.h"
#include "ena.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define MOCK_BUS_SIZE (1u << 20)

/* ---- Mock layout builders ---- */

/* Store a byte checksum at off so that the sum over len bytes is 0. */
static void patch_sum(void *buf, size_t len, size_t off)
{
	uint8_t *p = (uint8_t *)buf;
	uint8_t sum;

	p[off] = 0;
	sum = ena_acpi_checksum(p, len);
	p[off] = (uint8_t)(0u - sum);
}

static void fill_sdt_hdr(struct ena_acpi_sdt_hdr *h, const char *sig,
			 uint32_t tab_len)
{
	memset(h, 0, sizeof(*h));
	memcpy(h->sig, sig, 4);
	h->tab_len = tab_len;
	h->revision = 1;
}

/* One host pointer as an ACPI table address. The mock tables use real
 * host addresses, so the walk dereferences the mock layout directly. */
static uint64_t pa(const void *p)
{
	return (uint64_t)(uintptr_t)p;
}

struct mock_acpi {
	uint8_t *buf;
	size_t buf_len;
	int is_mmap;
	struct ena_acpi_rsdp *rsdp;
	struct ena_acpi_sdt_hdr *root; /* XSDT or RSDT */
	struct ena_acpi_sdt_hdr *mcfg;
};

/*
 * Build RSDP -> XSDT -> MCFG in one buffer. Pass rev0 to build the
 * 32-bit RSDT form instead. mcfg_present=0 leaves the MCFG table
 * built but unreferenced, so the walk must report -ENOENT.
 */
static void mock_acpi_build(struct mock_acpi *m, int rev0, int mcfg_present,
			    uint64_t base, uint8_t start_bus, uint8_t end_bus)
{
	uint8_t *b;
	struct ena_acpi_mcfg_entry *me;
	size_t root_len, mcfg_len, sz;
	size_t root_off, mcfg_off;
	uint32_t i;

	root_len = rev0 ? (36u + 4u) : (36u + 8u);
	mcfg_len = 44u + 16u;
	sz = 64u + root_len + mcfg_len + 8u;
	if (rev0) {
		/* The RSDT form stores 32-bit table addresses, so the
		 * mock must live below 4 GiB. */
		b = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1,
				    0);
		assert(b != MAP_FAILED);
		m->is_mmap = 1;
	} else {
		b = (uint8_t *)calloc(1, sz);
		assert(b);
		m->is_mmap = 0;
	}
	m->buf = b;
	m->buf_len = sz;
	memset(b, 0, sz);

	/* RSDP at 0, tables dword-aligned behind it. Slide mcfg so
	 * its 16-byte region entry keeps 8-byte alignment. */
	root_off = 64u;
	mcfg_off = root_off + root_len;
	while (((mcfg_off + 44u) % 8u) != 0)
		mcfg_off++;
	m->rsdp = (struct ena_acpi_rsdp *)b;
	m->root = (struct ena_acpi_sdt_hdr *)(b + root_off);
	m->mcfg = (struct ena_acpi_sdt_hdr *)(b + mcfg_off);

	memcpy(m->rsdp->sig, "RSD PTR ", 8);
	memcpy(m->rsdp->oem_id, "MOCKID", 6);
	m->rsdp->revision = rev0 ? 0 : 2;
	m->rsdp->tab_len = sizeof(*m->rsdp);
	if (!rev0)
		m->rsdp->xsdt_paddr = pa(m->root);
	else
		m->rsdp->rsdt_paddr = (uint32_t)pa(m->root);
	patch_sum(m->rsdp, 20, offsetof(struct ena_acpi_rsdp, checksum));
	if (!rev0) {
		patch_sum(m->rsdp, sizeof(*m->rsdp),
			  offsetof(struct ena_acpi_rsdp, xchecksum));
	}

	/* Root table with one entry: the MCFG table. */
	fill_sdt_hdr(m->root, rev0 ? "RSDT" : "XSDT", (uint32_t)root_len);
	if (rev0) {
		uint32_t e = (uint32_t)pa(m->mcfg);

		memcpy(b + root_off + 36u, &e, 4);
	} else {
		uint64_t e = pa(m->mcfg);

		memcpy(b + root_off + 36u, &e, 8);
	}
	if (!mcfg_present)
		for (i = 0; i < (rev0 ? 4u : 8u); i++)
			b[root_off + 36u + i] = 0;
	patch_sum(m->root, root_len,
		  offsetof(struct ena_acpi_sdt_hdr, checksum));

	/* MCFG: header + reserved + one region entry. */
	fill_sdt_hdr(m->mcfg, "MCFG", (uint32_t)mcfg_len);
	memset(b + mcfg_off + 36u, 0, 8); /* reserved */
	me = (struct ena_acpi_mcfg_entry *)(b + mcfg_off + 44u);
	me->base_address = base;
	me->segment = 0;
	me->start_bus = start_bus;
	me->end_bus = end_bus;
	me->reserved = 0;
	patch_sum(m->mcfg, mcfg_len,
		  offsetof(struct ena_acpi_sdt_hdr, checksum));
}

static void mock_acpi_free(struct mock_acpi *m)
{
	if (m->is_mmap)
		munmap(m->buf, m->buf_len);
	else
		free(m->buf);
	memset(m, 0, sizeof(*m));
}

/* System table + config table array pointing at rsdp. has20 selects
 * the ACPI 2.0 GUID entry, has10 the 1.0 entry. */
static struct ena_efi_sys_tbl *mock_efi_build(struct ena_efi_sys_tbl **alloc,
					      const void *rsdp, int has20,
					      int has10)
{
	struct ena_efi_sys_tbl *st =
	    (struct ena_efi_sys_tbl *)calloc(1, sizeof(*st) + 1024);
	struct ena_efi_cfg_tbl *ct;
	uint64_t n = 0;

	assert(st);
	*alloc = st;
	ct = (struct ena_efi_cfg_tbl *)(st + 1);

	if (has20) {
		ct[n].vendor_guid.b0_3 = 0x8868e871u;
		ct[n].vendor_guid.b4_5 = 0xe4f1u;
		ct[n].vendor_guid.b6_7 = 0x11d3u;
		memcpy(ct[n].vendor_guid.b8_15,
		       (const uint8_t[]){0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c,
					 0x88, 0x81},
		       8);
		ct[n].vendor_table = (void *)(uintptr_t)rsdp;
		n++;
	}
	if (has10) {
		ct[n].vendor_guid.b0_3 = 0xeb9d2d30u;
		ct[n].vendor_guid.b4_5 = 0x2d88u;
		ct[n].vendor_guid.b6_7 = 0x11d3u;
		memcpy(ct[n].vendor_guid.b8_15,
		       (const uint8_t[]){0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f,
					 0xc1, 0x4d},
		       8);
		ct[n].vendor_table = (void *)(uintptr_t)rsdp;
		n++;
	}
	/* One unrelated entry to prove the scan is not blind. */
	ct[n].vendor_guid.b0_3 = 0x12345678u;
	ct[n].vendor_table = (void *)(uintptr_t)0xdeadbeefULL;
	n++;

	st->num_cfg_entries = n;
	st->cfg_table = ct;
	return st;
}

/* ---- Tests ---- */

static void test_checksum_helper(void)
{
	uint8_t tab[16];
	size_t i;

	printf("[TEST] Running test_checksum_helper...\n");
	for (i = 0; i < sizeof(tab); i++)
		tab[i] = (uint8_t)(i * 7u + 1u);
	patch_sum(tab, sizeof(tab), 9);
	assert(ena_acpi_checksum(tab, sizeof(tab)) == 0);
	tab[3] ^= 0x80u;
	assert(ena_acpi_checksum(tab, sizeof(tab)) != 0);
	printf("[PASS] test_checksum_helper passed\n");
}

static void test_reg_offset_math(void)
{
	printf("[TEST] Running test_reg_offset_math...\n");
	assert(ena_pci_ecam_reg_offset(0, 0, 0, 0) == 0);
	assert(ena_pci_ecam_reg_offset(1, 0, 0, 0) == 1u << 20);
	assert(ena_pci_ecam_reg_offset(0, 1, 0, 0) == 1u << 15);
	assert(ena_pci_ecam_reg_offset(0, 0, 1, 0) == 1u << 12);
	assert(ena_pci_ecam_reg_offset(0, 5, 3, 0x3C) ==
	       (uint64_t)((5u << 15) | (3u << 12) | 0x3Cu));
	assert(ena_pci_ecam_reg_offset(255, 31, 7, 0xFFF) == 0x0FFFFFFFull);
	assert(ena_pci_ecam_reg_offset(3, 12, 4, 0x104) ==
	       (uint64_t)((3u << 20) | (12u << 15) | (4u << 12) | 0x104u));
	/* Out-of-range dev/func/reg must be masked to spec widths.
	 * [Ticket 900c11b67b] */
	assert(ena_pci_ecam_reg_offset(0, 0xFF, 0xFF, 0xFFFF) ==
	       ena_pci_ecam_reg_offset(0, 31, 7, 0xFFF));

	printf("[PASS] test_reg_offset_math passed\n");
}

static void test_width_access(void)
{
	uint8_t *win = (uint8_t *)calloc(1, 2 * MOCK_BUS_SIZE);
	uint32_t v;

	printf("[TEST] Running test_width_access...\n");
	assert(win);

	ena_pci_ecam_write32(win, 0, 2, 1, 0x20, 0xDEADBEEFu);

	/* Dword: exact, and unaligned register numbers align down. */
	assert(ena_pci_ecam_read32(win, 0, 2, 1, 0x20) == 0xDEADBEEFu);
	assert(ena_pci_ecam_read32(win, 0, 2, 1, 0x23) == 0xDEADBEEFu);

	/* Word: little-endian halves of the dword. */
	assert(ena_pci_ecam_read16(win, 0, 2, 1, 0x20) == 0xBEEFu);
	assert(ena_pci_ecam_read16(win, 0, 2, 1, 0x22) == 0xDEADu);

	/* Byte: every byte of the dword. */
	assert(ena_pci_ecam_read8(win, 0, 2, 1, 0x20) == 0xEFu);
	assert(ena_pci_ecam_read8(win, 0, 2, 1, 0x21) == 0xBEu);
	assert(ena_pci_ecam_read8(win, 0, 2, 1, 0x22) == 0xADu);
	assert(ena_pci_ecam_read8(win, 0, 2, 1, 0x23) == 0xDEu);

	/* Narrow writes touch only their own bytes. */
	ena_pci_ecam_write8(win, 0, 2, 1, 0x21, 0x11u);
	assert(ena_pci_ecam_read32(win, 0, 2, 1, 0x20) == 0xDEAD11EFu);
	ena_pci_ecam_write16(win, 0, 2, 1, 0x20, 0x2233u);
	assert(ena_pci_ecam_read32(win, 0, 2, 1, 0x20) == 0xDEAD2233u);

	/* Second bus lands one megabyte above bus 0, and the math
	 * matches the raw window bytes exactly. */
	ena_pci_ecam_write32(win, 1, 5, 2, 0x10, 0xAABBCCDDu);
	assert(ena_pci_ecam_read32(win, 1, 5, 2, 0x10) == 0xAABBCCDDu);
	{
		uint64_t off = ena_pci_ecam_reg_offset(1, 5, 2, 0x10);
		uint32_t raw;

		memcpy(&raw, win + off, 4);
		assert(raw == 0xAABBCCDDu);
		assert(off == (uint64_t)((1u << 20) | (5u << 15) | (2u << 12) |
					 0x10u));
		/* Nothing spilled below the bus-1 window edge. */
		v = 0;
		memcpy(&v, win + off - 4, 4);
		assert(v == 0u);
	}
	free(win);
	printf("[PASS] test_width_access passed\n");
}

static void test_efi_rsdp_discovery(void)
{
	struct mock_acpi m;
	struct ena_efi_sys_tbl *alloc = NULL;
	struct ena_efi_sys_tbl *st;
	const void *found;

	printf("[TEST] Running test_efi_rsdp_discovery...\n");
	mock_acpi_build(&m, 0, 1, 0, 0, 0);

	st = mock_efi_build(&alloc, m.rsdp, 1, 1);
	found = ena_efi_find_rsdp(st);
	assert(found == (const void *)m.rsdp);
	free(alloc);

	/* Only the 1.0 GUID entry: still found. */
	st = mock_efi_build(&alloc, m.rsdp, 0, 1);
	found = ena_efi_find_rsdp(st);
	assert(found == (const void *)m.rsdp);
	free(alloc);

	/* No ACPI GUID entry: not found. */
	st = mock_efi_build(&alloc, m.rsdp, 0, 0);
	found = ena_efi_find_rsdp(st);
	assert(found == NULL);
	free(alloc);

	assert(ena_efi_find_rsdp(NULL) == NULL);

	mock_acpi_free(&m);
	printf("[PASS] test_efi_rsdp_discovery passed\n");
}

static void test_find_mcfg(void)
{
	struct mock_acpi m;
	struct ena_pci_ecam_info info;
	int ret;

	printf("[TEST] Running test_find_mcfg...\n");

	/* Happy path: XSDT (ACPI 2.0) with a valid MCFG. */
	mock_acpi_build(&m, 0, 1, 0xB0000000ull, 0, 255);
	memset(&info, 0, sizeof(info));
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == 0);
	assert(info.base == 0xB0000000ull);
	assert(info.segment == 0);
	assert(info.start_bus == 0);
	assert(info.end_bus == 255);
	mock_acpi_free(&m);

	/* Happy path: RSDT (ACPI 1.0, 32-bit entries). */
	mock_acpi_build(&m, 1, 1, 0xC0000000ull, 2, 3);
	memset(&info, 0, sizeof(info));
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == 0);
	assert(info.base == 0xC0000000ull);
	assert(info.start_bus == 2);
	assert(info.end_bus == 3);
	mock_acpi_free(&m);

	/* No MCFG entry in the root table: graceful -ENOENT. */
	mock_acpi_build(&m, 0, 0, 0, 0, 0);
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == -ENOENT);
	mock_acpi_free(&m);

	/* Corrupt RSDP: -EINVAL before any walk. */
	mock_acpi_build(&m, 0, 1, 0, 0, 0);
	m.rsdp->oem_id[0] ^= 0xFF;
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == -EINVAL);
	mock_acpi_free(&m);

	/* Bad RSDP revision-2 extended checksum: -EINVAL. */
	mock_acpi_build(&m, 0, 1, 0, 0, 0);
	m.rsdp->reserved[0] ^= 0xFF;
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == -EINVAL);
	mock_acpi_free(&m);

	/* Corrupt root table: -EINVAL. */
	mock_acpi_build(&m, 0, 1, 0, 0, 0);
	((uint8_t *)m.root)[40] ^= 0xFF;
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == -EINVAL);
	mock_acpi_free(&m);

	/* Corrupt MCFG away from tab_len: -EINVAL from the checksum,
	 * before any entry parse. */
	mock_acpi_build(&m, 0, 1, 0, 0, 0);
	((uint8_t *)m.mcfg)[50] ^= 0xFF;
	ret = ena_acpi_find_mcfg(m.rsdp, &info);
	assert(ret == -EINVAL);
	mock_acpi_free(&m);

	printf("[PASS] test_find_mcfg passed\n");
}

/* Plant one function: ids is the config dword 0x00 value, mfn marks
 * the device multi-function through the header type. */
static void mock_win_plant(uint8_t *win, uint8_t bus, uint8_t dev, uint8_t func,
			   uint32_t ids, int mfn)
{
	ena_pci_ecam_write32(win, bus, dev, func, 0x00, ids);
	ena_pci_ecam_write32(win, bus, dev, func, 0x0C, mfn ? 0x00800000u : 0u);
}

#define MK_IDS(vend, dev_id) (((uint32_t)(dev_id) << 16) | (uint16_t)(vend))

static void test_ecam_scan(void)
{
	uint8_t *win = (uint8_t *)malloc(MOCK_BUS_SIZE);
	struct ena_pci_scan_hit hits[8];
	int n;

	printf("[TEST] Running test_ecam_scan...\n");
	assert(win);

	/* Empty window: every function reads all ones. */
	memset(win, 0xFF, MOCK_BUS_SIZE);
	n = ena_pci_ecam_scan(win, 0, 0, hits, 8);
	assert(n == 0);

	/* ENA PF on bus 0 device 5, single function. Device 10 is a
	 * multi-function non-ENA device carrying an ENA LLQ PF on
	 * function 3. Device 20 exists but is not an ENA. */
	memset(win, 0xFF, MOCK_BUS_SIZE);
	mock_win_plant(win, 0, 5, 0, MK_IDS(0x1D0F, 0xEC20), 0);
	mock_win_plant(win, 0, 10, 0, MK_IDS(0x8086, 0x100E), 1);
	mock_win_plant(win, 0, 10, 3, MK_IDS(0x1D0F, 0xEC21), 0);
	mock_win_plant(win, 0, 20, 0, MK_IDS(0x1D0F, 0x9999), 0);

	n = ena_pci_ecam_scan(win, 0, 0, hits, 8);
	assert(n == 2);
	assert(hits[0].bus == 0 && hits[0].dev == 5 && hits[0].func == 0);
	assert(hits[0].vendor_id == 0x1D0F && hits[0].device_id == 0xEC20);
	assert(hits[1].bus == 0 && hits[1].dev == 10 && hits[1].func == 3);
	assert(hits[1].vendor_id == 0x1D0F && hits[1].device_id == 0xEC21);

	/* Result count can exceed the storage: no overflow, no crash. */
	n = ena_pci_ecam_scan(win, 0, 0, hits, 1);
	assert(n == 2);

	free(win);

	/* Region that starts above bus 0: the MCFG base names the
	 * start_bus region, so window offset 0 holds absolute bus 1.
	 * An ENA at window bus 0 and another at window bus 2 must be
	 * reported with absolute bus numbers 1 and 3. */
	win = (uint8_t *)malloc(3 * MOCK_BUS_SIZE);
	assert(win);
	memset(win, 0xFF, 3 * MOCK_BUS_SIZE);
	mock_win_plant(win, 0, 4, 0, MK_IDS(0x1D0F, 0xEC20), 0);
	mock_win_plant(win, 2, 7, 0, MK_IDS(0x1D0F, 0xEC20), 0);

	n = ena_pci_ecam_scan(win, 1, 3, hits, 8);
	assert(n == 2);
	assert(hits[0].bus == 1 && hits[0].dev == 4 && hits[0].func == 0);
	assert(hits[1].bus == 3 && hits[1].dev == 7 && hits[1].func == 0);

	/* Scanning only the first bus of the region finds only the
	 * first device. */
	n = ena_pci_ecam_scan(win, 1, 1, hits, 8);
	assert(n == 1);
	assert(hits[0].bus == 1);

	free(win);
	printf("[PASS] test_ecam_scan passed\n");
}

/*
 * Full chain as the kernel runs it: EFI tables -> RSDP -> MCFG ->
 * base address -> scan of a mock ECAM window. The MCFG base points
 * straight at the mock window buffer.
 */
/* Multi-entry MCFG: find_mcfg returns the segment-0 entry;
 * find_mcfg_all copies every entry in table order. */
static void test_mcfg_multi(void)
{
	struct ena_pci_ecam_info infos[4];
	size_t root_len = 36u + 8u, mcfg_len = 44u + 32u;
	size_t sz = 64u + root_len + mcfg_len + 8u;
	size_t root_off = 64u, mcfg_off;
	struct ena_acpi_mcfg_entry *me;
	struct ena_acpi_rsdp *rsdp;
	struct ena_acpi_sdt_hdr *root, *mcfg;
	struct ena_pci_ecam_info one;
	uint64_t e;
	uint8_t *b;
	int n;

	printf("[TEST] Running test_mcfg_multi...\n");
	b = (uint8_t *)calloc(1, sz);
	assert(b);
	mcfg_off = root_off + root_len;
	while (((mcfg_off + 44u) % 8u) != 0)
		mcfg_off++;
	rsdp = (struct ena_acpi_rsdp *)b;
	root = (struct ena_acpi_sdt_hdr *)(b + root_off);
	mcfg = (struct ena_acpi_sdt_hdr *)(b + mcfg_off);

	memcpy(rsdp->sig, "RSD PTR ", 8);
	rsdp->revision = 2;
	rsdp->tab_len = sizeof(*rsdp);
	rsdp->xsdt_paddr = pa(root);
	patch_sum(rsdp, 20, offsetof(struct ena_acpi_rsdp, checksum));
	patch_sum(rsdp, sizeof(*rsdp),
		  offsetof(struct ena_acpi_rsdp, xchecksum));

	fill_sdt_hdr(root, "XSDT", (uint32_t)root_len);
	e = pa(mcfg);
	memcpy(b + root_off + 36u, &e, 8);
	patch_sum(root, root_len, offsetof(struct ena_acpi_sdt_hdr, checksum));

	fill_sdt_hdr(mcfg, "MCFG", (uint32_t)mcfg_len);
	me = (struct ena_acpi_mcfg_entry *)(b + mcfg_off + 44u);
	me[0].base_address = 0xA0000000ull;
	me[0].segment = 1;
	me[0].start_bus = 1;
	me[0].end_bus = 10;
	me[1].base_address = 0xB0000000ull;
	me[1].segment = 0;
	me[1].start_bus = 20;
	me[1].end_bus = 30;
	patch_sum(mcfg, mcfg_len, offsetof(struct ena_acpi_sdt_hdr, checksum));

	memset(infos, 0, sizeof(infos));
	n = ena_acpi_find_mcfg_all(rsdp, infos, 4);
	assert(n == 2);
	assert(infos[0].segment == 1 && infos[0].base == 0xA0000000ull);
	assert(infos[1].segment == 0 && infos[1].base == 0xB0000000ull);
	assert(infos[1].start_bus == 20 && infos[1].end_bus == 30);

	memset(&one, 0, sizeof(one));
	assert(ena_acpi_find_mcfg(rsdp, &one) == 0);
	assert(one.segment == 0 && one.base == 0xB0000000ull);
	assert(one.start_bus == 20 && one.end_bus == 30);

	/* max below the entry count: return the number copied so
	 * callers can safely index outs[0..n-1]. [Ticket 6ca1852457] */
	memset(infos, 0, sizeof(infos));
	n = ena_acpi_find_mcfg_all(rsdp, infos, 1);
	assert(n == 1);
	assert(infos[0].segment == 1);
	assert(infos[1].base == 0);
	assert(ena_acpi_find_mcfg_all(rsdp, NULL, 0) == 2);

	free(b);
	printf("[PASS] test_mcfg_multi passed\n");
}

/* The dump lists every present function and fills the class fields;
 * the scan still keeps ENA matches only. */
static void test_ecam_dump(void)
{
	uint8_t *win = (uint8_t *)malloc(2 * MOCK_BUS_SIZE);
	struct ena_pci_scan_hit devs[8];
	int n;

	printf("[TEST] Running test_ecam_dump...\n");
	assert(win);
	memset(win, 0xFF, 2 * MOCK_BUS_SIZE);

	/* Bus 0: ENA at dev 5 (class 02), storage at dev 9 (class
	 * 01), multi-function dev 10 with a bridge on fn 0 (class
	 * 06) and an ENA LLQ PF on fn 3 (class 02). */
	mock_win_plant(win, 0, 5, 0, MK_IDS(0x1D0F, 0xEC20), 0);
	ena_pci_ecam_write32(win, 0, 5, 0, 0x08, 0x02000000u);
	mock_win_plant(win, 0, 9, 0, MK_IDS(0x8086, 0x7000), 0);
	ena_pci_ecam_write32(win, 0, 9, 0, 0x08, 0x01800000u);
	mock_win_plant(win, 0, 10, 0, MK_IDS(0x8086, 0x2918), 1);
	ena_pci_ecam_write32(win, 0, 10, 0, 0x08, 0x06040000u);
	mock_win_plant(win, 0, 10, 3, MK_IDS(0x1D0F, 0xEC21), 0);
	ena_pci_ecam_write32(win, 0, 10, 3, 0x08, 0x02000000u);

	n = ena_pci_ecam_dump(win, 0, 1, devs, 8);
	assert(n == 4);
	assert(devs[0].dev == 5 && devs[0].vendor_id == 0x1D0F);
	assert(devs[0].class_hi == 0x02 && devs[0].subclass == 0x00);
	assert(devs[1].dev == 9 && devs[1].class_hi == 0x01);
	assert(devs[2].dev == 10 && devs[2].func == 0);
	assert(devs[2].class_hi == 0x06 && devs[2].subclass == 0x04);
	assert(devs[3].dev == 10 && devs[3].func == 3);
	assert(devs[3].vendor_id == 0x1D0F && devs[3].device_id == 0xEC21);

	/* The scan path still keeps only the ENA matches. */
	n = ena_pci_ecam_scan(win, 0, 1, devs, 8);
	assert(n == 2);
	assert(devs[0].dev == 5 && devs[1].dev == 10 && devs[1].func == 3);

	/* All-zero ECAM window must report zero devices (vendor 0x0000
	 * skipped). [Ticket 900c11b67b] */
	memset(win, 0, 2 * MOCK_BUS_SIZE);
	assert(ena_pci_ecam_dump(win, 0, 1, devs, 8) == 0);
	assert(ena_pci_ecam_scan(win, 0, 1, devs, 8) == 0);

	free(win);
	printf("[PASS] test_ecam_dump passed\n");
}

static void test_full_discovery_chain(void)
{
	uint8_t *win = (uint8_t *)malloc(MOCK_BUS_SIZE);
	struct mock_acpi m;
	struct ena_efi_sys_tbl *alloc = NULL;
	struct ena_efi_sys_tbl *st;
	struct ena_pci_ecam_info info;
	struct ena_pci_scan_hit hits[4];
	const void *rsdp;
	int ret, n;

	printf("[TEST] Running test_full_discovery_chain...\n");
	assert(win);
	memset(win, 0xFF, MOCK_BUS_SIZE);
	mock_win_plant(win, 0, 3, 0, MK_IDS(0x1D0F, 0xEC20), 0);

	mock_acpi_build(&m, 0, 1, (uint64_t)(uintptr_t)win, 0, 0);
	st = mock_efi_build(&alloc, m.rsdp, 1, 0);

	rsdp = ena_efi_find_rsdp(st);
	assert(rsdp == (const void *)m.rsdp);
	ret = ena_acpi_find_mcfg((const struct ena_acpi_rsdp *)rsdp, &info);
	assert(ret == 0);
	assert(info.base == (uint64_t)(uintptr_t)win);

	n = ena_pci_ecam_scan((volatile void *)(uintptr_t)info.base,
			      info.start_bus, info.end_bus, hits, 4);
	assert(n == 1);
	assert(hits[0].bus == 0 && hits[0].dev == 3 && hits[0].func == 0);
	assert(hits[0].vendor_id == 0x1D0F && hits[0].device_id == 0xEC20);

	free(alloc);
	mock_acpi_free(&m);
	free(win);
	printf("[PASS] test_full_discovery_chain passed\n");
}

int main(void)
{
	printf("=== ECAM config path host tests ===\n");
	test_checksum_helper();
	test_reg_offset_math();
	test_width_access();
	test_efi_rsdp_discovery();
	test_find_mcfg();
	test_mcfg_multi();
	test_ecam_scan();
	test_ecam_dump();
	test_full_discovery_chain();
	printf("=== All ECAM tests passed ===\n");
	return 0;
}
