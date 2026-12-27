/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#ifndef LIBENA_ENA_PCI_ECAM_H
#define LIBENA_ENA_PCI_ECAM_H

#include <stdint.h>
#include <stddef.h>

struct ena_mem_range; /* aperture table, include/ena_pci_bar.h */

/*
 * PCI config space through ECAM (Memory-mapped Configuration Access
 * Method) with an x86 port I/O fallback. On Nitro v4 and newer the
 * UEFI firmware exposes the ENA device only through ECAM, so port
 * I/O enumeration cannot see it. [Ticket f0ce614b47]
 *
 * The types and functions in the first half of this header are
 * host-portable: they parse byte layouts only. Host tests build them
 * against a mocked ACPI/EFI/ECAM layout. The second half is the
 * Unikraft glue: the config accessor, the setup step, and the ENA
 * scan that binds devices found through the ECAM window.
 */

/* ---- Portable types (host and Unikraft) ---- */

/* One ACPI System Description Table header, ACPI 6.x. */
struct ena_acpi_sdt_hdr {
	char sig[4];
	uint32_t tab_len;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	char creator_id[4];
	uint32_t creator_rev;
};

/* RSDP, the ACPI root pointer. Version 2 adds the XSDT address.
 * Packed: the version-2 form is exactly 36 bytes on the wire. */
struct ena_acpi_rsdp {
	char sig[8]; /* "RSD PTR " */
	uint8_t checksum;
	char oem_id[6];
	uint8_t revision;
	uint32_t rsdt_paddr;
	uint32_t tab_len;
	uint64_t xsdt_paddr;
	uint8_t xchecksum;
	uint8_t reserved[3];
} __attribute__((packed));

/* One entry of the MCFG PCI Express configuration region table. */
struct ena_acpi_mcfg_entry {
	uint64_t base_address;
	uint16_t segment;
	uint8_t start_bus;
	uint8_t end_bus;
	uint32_t reserved;
};

/* The ECAM region one MCFG entry describes. */
struct ena_pci_ecam_info {
	uint64_t base;
	uint16_t segment;
	uint8_t start_bus;
	uint8_t end_bus;
};

/* A device the ECAM scan found. */
struct ena_pci_scan_hit {
	uint8_t bus;
	uint8_t dev;
	uint8_t func;
	uint16_t vendor_id;
	uint16_t device_id;
	uint8_t class_hi; /* config 0x08 byte 3: base class */
	uint8_t subclass; /* config 0x08 byte 2 */
};

/*
 * EFI types mirrored from the UEFI specification. The driver does not
 * link an EFI library. These structs only carry the two fields the
 * driver reads from the system table: the configuration table pointer
 * and its entry count. Both sit at the specification offsets.
 */
struct ena_efi_guid {
	uint32_t b0_3;
	uint16_t b4_5;
	uint16_t b6_7;
	uint8_t b8_15[8];
};

struct ena_efi_cfg_tbl {
	struct ena_efi_guid vendor_guid;
	void *vendor_table;
};

struct ena_efi_sys_tbl {
	uint8_t hdr[24];		   /* EFI_TABLE_HEADER */
	void *firmware_vendor;		   /* offset 24  */
	uint64_t rev_and_pad;		   /* offset 32  */
	uint64_t con_in_handle;		   /* offset 40  */
	uint64_t con_in;		   /* offset 48  */
	uint64_t con_out_handle;	   /* offset 56  */
	uint64_t con_out;		   /* offset 64  */
	uint64_t std_err_handle;	   /* offset 72  */
	uint64_t std_err;		   /* offset 80  */
	uint64_t runtime_svcs;		   /* offset 88  */
	uint64_t boot_svcs;		   /* offset 96  */
	uint64_t num_cfg_entries;	   /* offset 104 */
	struct ena_efi_cfg_tbl *cfg_table; /* offset 112 */
};

/* ---- Portable helpers (host and Unikraft) ---- */

/* Return the ACPI checksum of a table: 0 when the table is sound. */
uint8_t ena_acpi_checksum(const void *buf, size_t len);

/*
 * Find the ACPI RSDP in the EFI Configuration Table. Prefer the ACPI
 * 2.0 GUID entry. Return NULL when the system table has none.
 */
const void *ena_efi_find_rsdp(const struct ena_efi_sys_tbl *st);

/*
 * Walk RSDP to XSDT or RSDT and find the MCFG table. Validate the
 * RSDP, root table, and MCFG checksums. Return 0 and fill out on
 * success, -EINVAL on a bad signature or checksum, -ENOENT when no
 * MCFG table is present. A segment-0 entry wins when the table holds
 * more than one region.
 */
int ena_acpi_find_mcfg(const struct ena_acpi_rsdp *rsdp,
		       struct ena_pci_ecam_info *out);

/*
 * Same walk, but copy every valid region entry of the MCFG table
 * into outs, up to max. Return the number copied (may be less than
 * the table holds), or -EINVAL / -ENOENT as above. Multi-root-complex
 * machines list several entries, and the ENA may sit outside the
 * first one. [Ticket f0ce614b47]
 */
int ena_acpi_find_mcfg_all(const struct ena_acpi_rsdp *rsdp,
			   struct ena_pci_ecam_info *outs, int max);

/* ECAM byte offset of one register: bus<<20 | dev<<15 | func<<12 | reg. */
uint64_t ena_pci_ecam_reg_offset(uint8_t bus, uint8_t dev, uint8_t func,
				 uint32_t reg);

/*
 * Width-matched config accesses through a mapped ECAM window. The
 * dword access uses the same 4-byte alignment rule as the port I/O
 * path. The word and byte accesses use the exact register offset.
 */
uint8_t ena_pci_ecam_read8(const volatile void *win, uint8_t bus, uint8_t dev,
			   uint8_t func, uint32_t reg);
uint16_t ena_pci_ecam_read16(const volatile void *win, uint8_t bus, uint8_t dev,
			     uint8_t func, uint32_t reg);
uint32_t ena_pci_ecam_read32(const volatile void *win, uint8_t bus, uint8_t dev,
			     uint8_t func, uint32_t reg);
void ena_pci_ecam_write8(volatile void *win, uint8_t bus, uint8_t dev,
			 uint8_t func, uint32_t reg, uint8_t val);
void ena_pci_ecam_write16(volatile void *win, uint8_t bus, uint8_t dev,
			  uint8_t func, uint32_t reg, uint16_t val);
void ena_pci_ecam_write32(volatile void *win, uint8_t bus, uint8_t dev,
			  uint8_t func, uint32_t reg, uint32_t val);

/*
 * Scan buses start_bus..end_bus of an ECAM window for ENA devices.
 * Window offset 0 names bus start_bus, so each access uses the bus
 * relative to the window start. Fill up to max_hits entries into
 * hits and record absolute bus numbers there. Return the number
 * found, which can exceed max_hits. The window must cover
 * (end_bus - start_bus + 1) bus regions.
 */
int ena_pci_ecam_scan(const volatile void *win, uint8_t start_bus,
		      uint8_t end_bus, struct ena_pci_scan_hit *hits,
		      int max_hits);

/*
 * Same walk over window offsets start_bus..end_bus, but collect every
 * present function, not only ENA matches. The fleet probe uses it as
 * evidence: it shows what the ECAM window really returns.
 */
int ena_pci_ecam_dump(const volatile void *win, uint8_t start_bus,
		      uint8_t end_bus, struct ena_pci_scan_hit *devs,
		      int max_devs);

/* ---- Unikraft glue ---- */

/*
 * Read or write one config dword. Route through the ECAM window when
 * setup found MCFG, else through ports 0xCF8 and 0xCFC. These serve
 * src/ena_pci.c and the MSI-X path in src/ena_plat.c. One shared lock
 * guards the port I/O address/data pair. [Ticket f0ce614b47]
 */
uint32_t ena_pci_conf_read32(uint8_t bus, uint8_t dev, uint8_t func,
			     uint32_t reg);
void ena_pci_conf_write32(uint8_t bus, uint8_t dev, uint8_t func, uint32_t reg,
			  uint32_t val);

/*
 * Byte form of the dispatched config access. ECAM names the byte
 * directly; the port-I/O path asserts one data-port byte lane.
 * [Ticket 43fddb4065]
 */
uint8_t ena_pci_conf_read8(uint8_t bus, uint8_t dev, uint8_t func,
			   uint32_t reg);
void ena_pci_conf_write8(uint8_t bus, uint8_t dev, uint8_t func, uint32_t reg,
			 uint8_t val);

/*
 * One-line snapshot of the selected config path, for the boot print
 * and the probe-halt re-print: "pci: config path ecam base=0x...
 * bus=<start>-<end>" or "pci: config path port-io (reason)".
 */
const char *ena_pci_config_path_snapshot(void);

/* True when config accesses currently go through ECAM. */
int ena_pci_config_path_is_ecam(void);

/*
 * Root bus for a bridge walk: 0 in absolute mode, else the start
 * bus of the first mapped region. [Ticket e6cded59ef]
 */
uint8_t ena_pci_ecam_root_bus(void);

/*
 * Copy the physical spans of the mapped ECAM windows into out as
 * avoid ranges. Return the number copied. [Ticket e6cded59ef]
 */
int ena_pci_ecam_window_spans(struct ena_mem_range *out, int max);

/*
 * One-line ECAM evidence snapshot for the probe-halt re-print: raw
 * config dwords read at window offsets 0 and 1 MiB, plus the first
 * devices the dump found, as "bb:dd.f vvvv:dddd cc" items. Empty
 * string when ECAM is off or unmapped. [Ticket f0ce614b47]
 */
const char *ena_pci_ecam_diag_snapshot(void);

#endif /* LIBENA_ENA_PCI_ECAM_H */
