/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "ena_netdev.h"
#include "ena_pci_ecam.h"
#include "ena_pci_bar.h"

/* Supported ENA PCI device IDs (from reference/ena_pci_id_tbl.h) */
static const struct ena_pci_id supported_pci_ids[] = {
    {ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_RESERVED},
    {ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_PF},
    {ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_LLQ_PF},
    {ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_VF},
    {ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_LLQ_VF},
};

int ena_pci_match_id(uint16_t vendor_id, uint16_t device_id)
{
	size_t num_ids =
	    sizeof(supported_pci_ids) / sizeof(supported_pci_ids[0]);
	for (size_t i = 0; i < num_ids; i++) {
		if (supported_pci_ids[i].vendor_id == vendor_id &&
		    supported_pci_ids[i].device_id == device_id) {
			return 1;
		}
	}
	return 0;
}

uint64_t ena_pci_bar_size_from_mask(uint32_t mask_lo, uint32_t mask_hi,
				    int bar64)
{
	if (bar64) {
		uint64_t mask64 =
		    ((uint64_t)mask_hi << 32) | (mask_lo & ~0x0Fu);

		if (mask64 == 0)
			return 0;
		return (~mask64) + 1;
	} else {
		/* Invert at 32-bit width. A 64-bit invert sets the upper
		 * 32 bits and gives a wrong size. [Ticket 0f4a3ffebd] */
		uint32_t mask32 = mask_lo & ~0x0Fu;

		if (mask32 == 0)
			return 0;
		return (uint32_t)((~mask32) + 1u);
	}
}

#ifdef __Unikraft__

/*
 * Unikraft PCI driver registration and initialization.
 */

#include <errno.h>
#include <uk/alloc.h>
#include <uk/arch/util.h>
#include <uk/bus/pci.h>
#include <uk/netdev_driver.h>

#include "ena_intr.h"

/*
 * Config access goes through the shared path selector in
 * src/ena_pci_ecam.c: the ECAM window when an ACPI MCFG table was
 * found, else ports 0xCF8 and 0xCFC under the shared lock. On Nitro
 * v4+ the ENA is reachable only through ECAM. [Ticket f0ce614b47]
 */
static inline uint32_t pci_read32(const struct pci_address *addr, uint32_t reg)
{
	return ena_pci_conf_read32(addr->bus, addr->devid, addr->function, reg);
}

static inline void pci_write32(const struct pci_address *addr, uint32_t reg,
			       uint32_t val)
{
	ena_pci_conf_write32(addr->bus, addr->devid, addr->function, reg, val);
}

static inline void pci_enable_device(const struct pci_address *addr)
{
	uint32_t cmd = pci_read32(addr, 0x04);
	cmd |= (1u << 0)    /* I/O Space Enable */
	       | (1u << 1)  /* Memory Space Enable */
	       | (1u << 2); /* Bus Master Enable (DMA) */
	pci_write32(addr, 0x04, cmd);
}

/* Read a PCI BAR at the given config register offset. A 64-bit MMIO BAR
 * spans two dwords (the high dword is at offset + 4). */
static inline uint64_t pci_read_bar(const struct pci_address *addr,
				    uint32_t reg)
{
	uint32_t bar_lo = pci_read32(addr, reg);
	uint64_t bar = (bar_lo & ~0x0Fu);
	if ((bar_lo & 0x06) == 0x04) { /* 64-bit MMIO BAR */
		uint32_t bar_hi = pci_read32(addr, reg + 4);
		bar |= ((uint64_t)bar_hi << 32);
	}
	return bar;
}

/* Probe the size of a PCI BAR by writing all ones and reading back the
 * decode mask. Returns 0 for an unimplemented BAR. */
static inline uint64_t pci_read_bar_size(const struct pci_address *addr,
					 uint32_t reg)
{
	uint32_t bar_lo_orig = pci_read32(addr, reg);
	uint32_t bar_hi_orig = 0;
	uint32_t mask_lo;
	uint32_t mask_hi = 0;
	bool bar64 = ((bar_lo_orig & 0x06) == 0x04);

	if (bar64)
		bar_hi_orig = pci_read32(addr, reg + 4);

	pci_write32(addr, reg, 0xFFFFFFFFu);
	if (bar64)
		pci_write32(addr, reg + 4, 0xFFFFFFFFu);

	mask_lo = pci_read32(addr, reg);
	if (bar64)
		mask_hi = pci_read32(addr, reg + 4);

	pci_write32(addr, reg, bar_lo_orig);
	if (bar64)
		pci_write32(addr, reg + 4, bar_hi_orig);

	return ena_pci_bar_size_from_mask(mask_lo, mask_hi, bar64);
}

/*
 * BAR mapping goes through the shared platform mapper. The same
 * code maps the MSI-X table and PBA in src/ena_plat.c. [Ticket
 * 757eb23525]
 */
static void *ena_pci_map_bar(uint64_t phys_addr, uint64_t size,
			     const char *name)
{
	return ena_plat_map_mmio(phys_addr, size, name);
}

static void ena_pci_unmap_bar(void *vaddr)
{
	ena_plat_unmap_mmio(vaddr);
}

static const struct pci_device_id ena_pci_ids[] = {
    {PCI_DEVICE_ID(ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_RESERVED)},
    {PCI_DEVICE_ID(ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_PF)},
    {PCI_DEVICE_ID(ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_LLQ_PF)},
    {PCI_DEVICE_ID(ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_VF)},
    {PCI_DEVICE_ID(ENA_PCI_VENDOR_ID, ENA_PCI_DEV_ID_LLQ_VF)},
    {PCI_ANY_DEVICE_ID}};

/*
 * Driver-owned registry of probed ENA devices. The pinned UK
 * (0.17.0-0.21.0) struct pci_driver has no remove callback and
 * struct pci_device has no driver data field, so the driver keeps
 * its own mapping from the PCI device to the ENA device structure.
 */
#define ENA_PCI_MAX_DEVS 8

static struct ena_uk_device *s_edevs[ENA_PCI_MAX_DEVS];

static struct ena_uk_device *ena_pci_find_edev(struct pci_device *pdev)
{
	int i;

	for (i = 0; i < ENA_PCI_MAX_DEVS; i++)
		if (s_edevs[i] && s_edevs[i]->pdev == pdev)
			return s_edevs[i];
	return NULL;
}

static int ena_pci_track_edev(struct ena_uk_device *edev,
			      struct pci_device *pdev)
{
	int i;

	edev->pdev = pdev;

	for (i = 0; i < ENA_PCI_MAX_DEVS; i++) {
		if (!s_edevs[i]) {
			s_edevs[i] = edev;
			return 0;
		}
	}

	ena_warn("pci: no free device slot, remove support disabled");
	return -ENOSPC;
}

/*
 * Release all driver-owned resources of a probed ENA device. This
 * mirrors the remove path of the Linux ENA driver: stop the datapath
 * (destroy the SQ and CQ of every ring, LLQ included), release the
 * bounce buffers, the software rings, the MSI-X vectors, the admin
 * queues and the host info buffer.
 *
 * The pinned UK netdev core keeps the registered netdev in a global
 * list and provides no unregister API, so the ENA device structure
 * itself is not freed. The ops and queue callbacks are cleared to keep
 * the stale list entry inert.
 */
void ena_pci_remove_dev(struct pci_device *pdev)
{
	struct ena_uk_device *edev;
	int i;

	edev = ena_pci_find_edev(pdev);
	if (!edev) {
		ena_warn("pci: remove: unknown device");
		return;
	}

	ena_netdev_teardown(edev);

	ena_pci_unmap_bar(edev->bar0_vaddr);
	ena_pci_unmap_bar(edev->bar2_vaddr);

	edev->netdev.ops = NULL;
	edev->netdev.rx_one = NULL;
	edev->netdev.tx_one = NULL;

	for (i = 0; i < ENA_PCI_MAX_DEVS; i++) {
		if (s_edevs[i] == edev) {
			s_edevs[i] = NULL;
			break;
		}
	}

	ena_info("pci: device removed");
}

static int ena_pci_is_bound(uint8_t bus, uint8_t dev, uint8_t func)
{
	int i;

	for (i = 0; i < ENA_PCI_MAX_DEVS; i++) {
		struct ena_uk_device *old = s_edevs[i];

		if (old && old->pdev && old->pdev->addr.bus == bus &&
		    old->pdev->addr.devid == dev &&
		    old->pdev->addr.function == func)
			return 1;
	}
	return 0;
}

int ena_pci_add_dev(struct pci_device *pdev)
{
	struct ena_uk_device *edev;
	void *bar0;
	uint64_t bar0_phys;
	uint32_t bar0_size;
	uint64_t bar2_phys = 0;
	uint64_t bar2_size = 0;
	uint32_t sts;
	int i;
	int ret;

	/* Never probe one function twice. On hosts that expose the
	 * device on both config paths, ukbus and the ECAM scan can
	 * each reach it. The first path to arrive owns the device.
	 * [Ticket f0ce614b47] */
	for (i = 0; i < ENA_PCI_MAX_DEVS; i++) {
		struct ena_uk_device *old = s_edevs[i];

		if (old && old->pdev && old->pdev->addr.bus == pdev->addr.bus &&
		    old->pdev->addr.devid == pdev->addr.devid &&
		    old->pdev->addr.function == pdev->addr.function) {
			ena_info("probe: device already bound, skip");
			return 0;
		}
	}

	/* 1. Read the BAR addresses and measure their sizes before Memory
	 * Space is enabled. The size probe writes all ones to the BAR.
	 * With Memory Space enabled the device decodes that address, and
	 * the access can collide with another device or end in a PCI bus
	 * abort. [Ticket 6be168f7ea] */
	for (int b = 0; b < 6; b++) {
		uint32_t bar_val = pci_read32(&pdev->addr, 0x10 + b * 4);
		ena_info("PCI BAR%d = 0x%08x", b, bar_val);
	}

	/* A UEFI boot on Nitro v4+ can enumerate the ENA through ECAM
	 * while firmware leaves its BARs unassigned. A size probe or a
	 * map of address 0 would then touch random low memory. Refuse
	 * the device with one clear reason instead. [Ticket f0ce614b47] */
	if (pci_read_bar(&pdev->addr, 0x10) == 0) {
		ena_err("probe: BAR0 unassigned on %02x:%02x.%u: firmware gave "
			"no MMIO address",
			(unsigned)pdev->addr.bus, (unsigned)pdev->addr.devid,
			(unsigned)pdev->addr.function);
		return -ENODEV;
	}

	bar0_size = (uint32_t)pci_read_bar_size(&pdev->addr, 0x10);
	if (bar0_size == 0)
		bar0_size = 0x4000;
	if (bar0_size < 0x104)
		bar0_size = 0x104;

	bar0_phys = pci_read_bar(&pdev->addr, 0x10);
	bar0 = ena_pci_map_bar(bar0_phys, bar0_size, "ena_bar0");
	if (!bar0) {
		ena_err("probe: failed to map BAR0");
		return -ENOMEM;
	}

	{
		uint32_t bar2_lo = pci_read32(&pdev->addr, 0x18);

		if ((bar2_lo & 0x01) == 0) { /* memory BAR */
			bar2_phys = pci_read_bar(&pdev->addr, 0x18);
			bar2_size = pci_read_bar_size(&pdev->addr, 0x18);
			if (bar2_phys == 0 || bar2_size == 0)
				ena_info("probe: BAR2 unimplemented (no LLQ "
					 "push region)");
		} else {
			ena_info("probe: BAR2 is I/O space (no LLQ push "
				 "region)");
		}
	}

	/* 2. Enable PCI Memory Space & Bus Mastering (DMA) */
	pci_enable_device(&pdev->addr);

	edev = uk_calloc(uk_alloc_get_default(), 1, sizeof(*edev));
	if (!edev) {
		ena_err("probe: allocation failed");
		ena_pci_unmap_bar(bar0);
		return -ENOMEM;
	}

	edev->bar0_vaddr = bar0;

	/* 3. Initialize device scaffold */
	ret = ena_device_init_scaffold(&edev->adapter, bar0, bar0_size);
	if (ret) {
		ena_err("probe: init scaffold failed (%d)", ret);
		ena_pci_unmap_bar(bar0);
		uk_free(uk_alloc_get_default(), edev);
		return ret;
	}

	/* 3b. Map the optional LLQ BAR2 (64-bit MMIO push region). The
	 * probe read its address and size before Memory Space was
	 * enabled. The scaffold call above zeros the adapter, so the
	 * BAR2 pointers are set here before feature negotiation reads
	 * them. */
	if (bar2_phys != 0 && bar2_size != 0) {
		edev->bar2_vaddr =
		    ena_pci_map_bar(bar2_phys, bar2_size, "ena_bar2");
		if (edev->bar2_vaddr) {
			edev->adapter.bar2_base =
			    (volatile uint8_t *)edev->bar2_vaddr;
			edev->adapter.bar2_size = (size_t)bar2_size;
			ena_info("probe: bar2=%p (phys=0x%lx, size=0x%lx)",
				 edev->bar2_vaddr, (unsigned long)bar2_phys,
				 (unsigned long)bar2_size);
		}
	}

	sts = ena_reg_read32(edev->adapter.bar0_base + ENA_REGS_DEV_STS_OFF);
	ena_info("probe: bar0=%p (phys=0x%lx, size=0x%x) dev_sts=0x%x "
		 "version=0x%x caps=0x%x",
		 bar0, (unsigned long)bar0_phys, bar0_size, sts,
		 edev->adapter.version, edev->adapter.caps);

	/* 4. Initialize Admin Queue & AENQ */
	ret = ena_admin_init(&edev->adapter, 32, 32, 32);
	if (ret) {
		ena_err("probe: admin init failed (%d)", ret);
		if (edev->bar2_vaddr)
			ena_pci_unmap_bar(edev->bar2_vaddr);
		ena_pci_unmap_bar(edev->bar0_vaddr);
		uk_free(uk_alloc_get_default(), edev);
		return ret;
	}

	/* 5. Run feature negotiation (device attributes, queue limits, host
	 * info, MTU, MAC) */
	ret = ena_init_run(&edev->adapter, 1500);
	if (ret) {
		ena_err("probe: init run failed (%d)", ret);
		ena_admin_fini(&edev->adapter);
		if (edev->bar2_vaddr)
			ena_pci_unmap_bar(edev->bar2_vaddr);
		ena_pci_unmap_bar(edev->bar0_vaddr);
		uk_free(uk_alloc_get_default(), edev);
		return ret;
	}

	/* 6. Register the default AENQ handler. It resets the device on a
	 *    FATAL_ERROR event and updates the link state on LINK_CHANGE. */
	ret = ena_admin_aenq_register(&edev->adapter, ena_aenq_default_handler,
				      &edev->adapter);
	if (ret)
		ena_warn("probe: aenq handler register failed (%d)", ret);

	/* 7. Allocate MSI-X vectors when the platform provides them.
	 *    Otherwise the driver stays in software polling mode. */
	ret = ena_intr_setup(&edev->adapter, &pdev->addr);
	if (ret < 0)
		ena_info("probe: msix inactive (%d), software polling mode",
			 ret);

	edev->netdev.rx_one = ena_netdev_rx_one;
	edev->netdev.tx_one = ena_netdev_tx_one;
	edev->netdev.ops = &ena_ops;
	/* Optional burst hooks: present when the core's uk_netdev struct
	 * carries the fields (burst API added [Ticket b2eb2eeba8]). With
	 * an older core these lines vanish and the uknetdev fallback
	 * wrapper still gives the same API to consumers. */
#if defined(__Unikraft__) && defined(UK_NETDEV_HAS_BURST_API)
	edev->netdev.tx_burst = ena_netdev_tx_burst;
	edev->netdev.rx_burst = ena_netdev_rx_burst;
#endif

	ret = uk_netdev_drv_register(&edev->netdev, uk_alloc_get_default(),
				     "ena");
	if (ret < 0) {
		ena_err("probe: failed to register uknetdev (%d)", ret);
		ena_intr_msix_fini(&edev->adapter);
		ena_admin_fini(&edev->adapter);
		uk_free(uk_alloc_get_default(), edev);
		return ret;
	}

	edev->uid = (uint16_t)ret;

	ena_pci_track_edev(edev, pdev);

	ena_info("probe: bound ENA device netdev_id=%u "
		 "(mac=%02x:%02x:%02x:%02x:%02x:%02x)",
		 edev->uid, edev->adapter.mac_addr[0],
		 edev->adapter.mac_addr[1], edev->adapter.mac_addr[2],
		 edev->adapter.mac_addr[3], edev->adapter.mac_addr[4],
		 edev->adapter.mac_addr[5]);
	return 0;
}

static struct pci_driver ena_pci_drv = {
    .device_ids = ena_pci_ids,
    .add_dev = ena_pci_add_dev,
};

/*
 * ECAM enumeration support for src/ena_pci_ecam.c. On Nitro v4+ the
 * port-I/O probe misses the ENA, so the ECAM path calls these after
 * it maps the window. [Ticket f0ce614b47]
 */

/* True when the driver already owns at least one ENA device. */
int ena_pci_devices_bound(void)
{
	int i;

	for (i = 0; i < ENA_PCI_MAX_DEVS; i++)
		if (s_edevs[i])
			return 1;
	return 0;
}

int ena_pci_ecam_enumerate_from(volatile void *win, uint8_t start_bus,
				uint8_t end_bus)
{
	struct ena_pci_scan_hit hits[ENA_PCI_MAX_DEVS];
	int n, i, added = 0;

	n = ena_pci_ecam_scan(win, start_bus, end_bus, hits, ENA_PCI_MAX_DEVS);
	if (n == 0) {
		ena_warn("pci: ecam scan found no ENA device (bus %u-%u)",
			 (unsigned)start_bus, (unsigned)end_bus);
		return 0;
	}
	ena_info("pci: ecam scan found %d ENA device(s)", n);

	for (i = 0; i < n && i < ENA_PCI_MAX_DEVS; i++) {
		struct pci_device *pdev;
		uint32_t rev_class;
		uint32_t subsys;
		uint32_t irq;

		if (ena_pci_is_bound(hits[i].bus, hits[i].dev, hits[i].func)) {
			ena_info("pci: ecam: %02x:%02x.%u already bound, skip",
				 (unsigned)hits[i].bus, (unsigned)hits[i].dev,
				 (unsigned)hits[i].func);
			continue;
		}

		ena_info("pci: ecam: binding %02x:%02x.%u (%04x:%04x)",
			 (unsigned)hits[i].bus, (unsigned)hits[i].dev,
			 (unsigned)hits[i].func, hits[i].vendor_id,
			 hits[i].device_id);

		pdev = uk_calloc(uk_alloc_get_default(), 1, sizeof(*pdev));
		if (!pdev) {
			ena_err("pci: ecam: bind failed: out of memory");
			continue;
		}

		rev_class = ena_pci_conf_read32(hits[i].bus, hits[i].dev,
						hits[i].func, 0x08);
		subsys = ena_pci_conf_read32(hits[i].bus, hits[i].dev,
					     hits[i].func, 0x2C);
		irq = ena_pci_conf_read32(hits[i].bus, hits[i].dev,
					  hits[i].func, 0x3C);

		pdev->id.class_id = (rev_class >> 24) & 0xFFu;
		pdev->id.sub_class_id = (rev_class >> 16) & 0xFFu;
		pdev->id.vendor_id = hits[i].vendor_id;
		pdev->id.device_id = hits[i].device_id;
		/* PCI config 0x2C: low 16 bits = Subsystem Vendor ID,
		 * high 16 bits = Subsystem Device ID. 0x3C byte 0 =
		 * Interrupt Line. [Ticket 900c11b67b] */
		pdev->id.subsystem_vendor_id = subsys & 0xFFFFu;
		pdev->id.subsystem_device_id = (subsys >> 16) & 0xFFFFu;

		pdev->addr.domain = 0;
		pdev->addr.bus = hits[i].bus;
		pdev->addr.devid = hits[i].dev;
		pdev->addr.function = hits[i].func;
		pdev->drv = &ena_pci_drv;
		pdev->state = PCI_DEVICE_STATE_RUNNING;
		pdev->base = 0;
		pdev->irq = irq & 0xFFu;

#if defined(CONFIG_LIBENA_PCI_BAR_ASSIGN) && CONFIG_LIBENA_PCI_BAR_ASSIGN
		/* UEFI on Nitro v4+ binds the ENA over ECAM with no
		 * BAR addresses. Assign them before the probe so the
		 * normal init can map and use them. Devices with
		 * assigned BARs return here after one read, so this
		 * step is invisible to every boot that already has
		 * BARs. [Ticket e6cded59ef] */
		{
			struct ena_pci_bdf bdf = {hits[i].bus, hits[i].dev,
						  hits[i].func};
			int ret_bar;

			ret_bar = ena_pci_bar_try_assign(&bdf);
			if (ret_bar < 0) {
				ena_err("pci: ecam: bar assign failed (%d) for "
					"%02x:%02x.%u, skipping bind",
					ret_bar, (unsigned)hits[i].bus,
					(unsigned)hits[i].dev,
					(unsigned)hits[i].func);
				uk_free(uk_alloc_get_default(), pdev);
				continue;
			}
		}
#endif

		if (ena_pci_add_dev(pdev) < 0) {
			ena_err("pci: ecam: bind failed for %02x:%02x.%u",
				(unsigned)hits[i].bus, (unsigned)hits[i].dev,
				(unsigned)hits[i].func);
			uk_free(uk_alloc_get_default(), pdev);
		} else {
			added++;
		}
	}
	return added;
}

PCI_REGISTER_DRIVER(&ena_pci_drv);

#endif /* __Unikraft__ */
