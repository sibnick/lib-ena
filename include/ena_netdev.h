/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#ifndef LIBENA_ENA_NETDEV_H
#define LIBENA_ENA_NETDEV_H

#include "ena.h"
#include "ena_datapath.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __Unikraft__
#include <uk/alloc.h>
#include <uk/bus/pci.h>
#include <uk/netdev.h>
#include <uk/netdev_core.h>
#include <uk/netdev_driver.h>
#include <uk/netbuf.h>
#else
struct uk_netbuf;
typedef uint16_t (*uk_netdev_alloc_rxpkts)(void *argp, struct uk_netbuf *pkts[],
					   uint16_t count);
#endif

struct uk_netdev_rx_queue {
	struct ena_ring *ring;
	uint16_t queue_id;
	struct ena_adapter *adapter;
	void *allocator;
	uk_netdev_alloc_rxpkts alloc_rxpkts;
	void *alloc_rxpkts_argp;
	void *bounce_buf;
	uint64_t bounce_phys;
	uint16_t nb_desc;
	uint16_t bounce_free_head;
	uint16_t bounce_free_tail;
	uint16_t bounce_free_count;
	uint16_t *bounce_free_ids;
	int16_t *bounce_map;
	int16_t pending_slot;
	struct uk_netbuf *chain_head;
	struct uk_netbuf *chain_tail;
};

struct uk_netdev_tx_queue {
	struct ena_ring *ring;
	uint16_t queue_id;
	struct ena_adapter *adapter;
	void *allocator;
	void *bounce_buf;
	uint64_t bounce_phys;
	bool bounce_in_use;
	uint16_t bounce_req_id;
	/* Transmit attempts made while the bounce is in flight without a
	 * completion. Reaching ENA_TX_BOUNCE_STALL_LIMIT releases the bounce
	 * so a lost completion cannot block low-memory transmit forever. */
	uint32_t bounce_wait_polls;
	uint16_t nb_desc;
	uint16_t bounce_free_head;
	uint16_t bounce_free_tail;
	uint16_t bounce_free_count;
	uint16_t *bounce_free_ids;
	int16_t *bounce_map;
};

#ifdef __Unikraft__

struct ena_uk_device {
	struct uk_netdev netdev;
	struct ena_adapter adapter;
	struct pci_device *pdev;
	void *bar0_vaddr;
	void *bar2_vaddr;
	struct uk_netdev_rx_queue rx_queues[ENA_NETDEV_MAX_QUEUES];
	struct uk_netdev_tx_queue tx_queues[ENA_NETDEV_MAX_QUEUES];
	uint16_t uid;
};

#define to_enadevice(ndev) __containerof(ndev, struct ena_uk_device, netdev)

extern const struct uk_netdev_ops ena_ops;
void ena_netdev_notify_rx_event(struct ena_adapter *adapter, uint16_t qid);

/**
 * Receive a single packet from the specified RX queue (Unikraft native mode).
 *
 * @param dev Pointer to the network device.
 * @param queue Pointer to the RX queue structure.
 * @param pkt Pointer where the received network buffer is stored.
 * @return Positive status flag on packet receipt, 0 if queue is empty, or
 * negative errno on error.
 */
int ena_netdev_rx_one(struct uk_netdev *dev, struct uk_netdev_rx_queue *queue,
		      struct uk_netbuf **pkt);

/**
 * Transmit a single packet on the specified TX queue (Unikraft native mode).
 *
 * @param dev Pointer to the network device.
 * @param queue Pointer to the TX queue structure.
 * @param pkt Pointer to the network buffer to transmit.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_netdev_tx_one(struct uk_netdev *dev, struct uk_netdev_tx_queue *queue,
		      struct uk_netbuf *pkt);

/* Native burst RX/TX entry points, registered as the optional uk_netdev
 * burst hooks. [Ticket b2eb2eeba8] */
unsigned int ena_netdev_tx_burst(struct uk_netdev *dev,
				 struct uk_netdev_tx_queue *queue,
				 struct uk_netbuf *pkts[], unsigned int n);

unsigned int ena_netdev_rx_burst(struct uk_netdev *dev,
				 struct uk_netdev_rx_queue *queue,
				 struct uk_netbuf *pkts[], unsigned int n);

/**
 * Get the current link state from the AENQ LINK_CHANGE events.
 *
 * @param dev Pointer to the network device.
 * @return true when the link is up, false when it is down.
 */
bool ena_netdev_link_get(struct uk_netdev *dev);

/**
 * Get the link state of the network device.
 *
 * @param dev Pointer to the network device.
 * @return 1 when the link is up, 0 when it is down.
 */
int ena_netdev_link_state_get(struct uk_netdev *dev);

/**
 * Tear down all driver-owned resources of the device: hardware queues
 * (SQ and CQ of every ring, LLQ included), bounce buffers, software
 * rings, MSI-X vectors, and admin queues.
 *
 * @param edev Pointer to the ENA device structure.
 */
void ena_netdev_teardown(struct ena_uk_device *edev);

/**
 * Release all driver-owned resources of a probed ENA device and detach
 * it from the driver registry. The pinned UK netdev core has no
 * unregister API, so the ENA device structure itself is not freed.
 *
 * @param pdev Pointer to the PCI device being removed.
 */
void ena_pci_remove_dev(struct pci_device *pdev);

#else /* !__Unikraft__ */

#define UK_NETDEV_MAC_ADDR_LEN 6

/* Network device operating states */
enum uk_netdev_state {
	UK_NETDEV_UNCONFIGURED = 0,
	UK_NETDEV_CONFIGURED = 1,
	UK_NETDEV_RUNNING = 2,
	UK_NETDEV_STOPPED = 3,
};

/* Feature flags */
// clang-format off
#define UK_NETDEV_F_RXQ_INTR       (1UL << 0)
#define UK_NETDEV_F_TXQ_INTR       (1UL << 1)
#define UK_NETDEV_F_PARTIAL_CSUM   (1UL << 2)
#define UK_NETDEV_F_TSO4           (1UL << 3)
#define UK_NETDEV_F_LRO            (1UL << 4)

#define UK_NETBUF_F_DATA_VALID     (1 << 0)
#define UK_NETBUF_F_PARTIAL_CSUM   (1 << 1)
#define UK_NETBUF_F_GSO_TCPV4      (1 << 2)
// clang-format on

#ifndef UK_NETDEV_STATUS_SUCCESS
#define UK_NETDEV_STATUS_SUCCESS (0x1)
#endif
#ifndef UK_NETDEV_STATUS_MORE
#define UK_NETDEV_STATUS_MORE (0x2)
#endif
#ifndef UK_NETDEV_STATUS_UNDERRUN
#define UK_NETDEV_STATUS_UNDERRUN (0x4)
#endif

/* Hardware and driver capabilities */
struct uk_netdev_info {
	uint16_t max_rx_queues;
	uint16_t max_tx_queues;
	uint16_t max_mtu;
	uint16_t min_mtu;
	uint16_t mtu;
	uint8_t hwaddr[UK_NETDEV_MAC_ADDR_LEN];
	uint32_t features;
};

/* Device configuration */
struct uk_netdev_conf {
	uint16_t nb_rx_queues;
	uint16_t nb_tx_queues;
	uint8_t lro;
};

/* Queue configuration */
struct uk_netdev_rxqueue_conf {
	uint16_t nb_desc;
	void *allocator;
	uk_netdev_alloc_rxpkts alloc_rxpkts;
	void *alloc_rxpkts_argp;
};

struct uk_netdev_txqueue_conf {
	uint16_t nb_desc;
	void *allocator;
};

/* Network buffer abstraction */
struct uk_netbuf {
	struct uk_netbuf *next;
	struct uk_netbuf *prev;
	uint8_t flags;
	void *data;
	size_t len;
	size_t buflen;
	uint64_t phys_addr;
	uint32_t hash;
	bool l3_csum_err;
	bool l4_csum_err;
	bool l4_csum_checked;
	uint16_t header_len; /* GSO: header bytes copied per segment */
	uint16_t gso_size;   /* GSO: max payload bytes per segment */
	void *priv;
};

struct uk_netdev;

/* Unikraft netdev driver operations */
struct uk_netdev_ops {
	int (*info_get)(struct uk_netdev *dev, struct uk_netdev_info *info);
	int (*configure)(struct uk_netdev *dev,
			 const struct uk_netdev_conf *conf);
	int (*rxq_configure)(struct uk_netdev *dev, uint16_t queue_id,
			     uint16_t nb_desc,
			     const struct uk_netdev_rxqueue_conf *conf);
	int (*txq_configure)(struct uk_netdev *dev, uint16_t queue_id,
			     uint16_t nb_desc,
			     const struct uk_netdev_txqueue_conf *conf);
	int (*dev_start)(struct uk_netdev *dev);
	int (*dev_stop)(struct uk_netdev *dev);
	int (*rxq_recv)(struct uk_netdev *dev, uint16_t queue_id,
			struct uk_netbuf **pkt);
	int (*txq_xmit)(struct uk_netdev *dev, uint16_t queue_id,
			struct uk_netbuf *pkt);
	int (*link_state_get)(struct uk_netdev *dev);
};

/* Main Unikraft network device object */
struct uk_netdev {
	const struct uk_netdev_ops *ops;
	enum uk_netdev_state state;
	struct uk_netdev_info info;
	uint16_t nb_rx_queues;
	uint16_t nb_tx_queues;
	struct ena_adapter *adapter;
	void *rx_allocator_arg;
	struct uk_netdev_rx_queue rx_queues[ENA_NETDEV_MAX_QUEUES];
	struct uk_netdev_tx_queue tx_queues[ENA_NETDEV_MAX_QUEUES];
};

/**
 * Allocate and initialize a network device structure for an ENA adapter.
 *
 * @param adapter Pointer to the master ENA adapter.
 * @return Pointer to the allocated network device, or NULL on allocation
 * failure.
 */
struct uk_netdev *ena_netdev_alloc(struct ena_adapter *adapter);

/**
 * Free a network device structure and release associated ring resources.
 *
 * @param netdev Pointer to the network device structure to free.
 */
void ena_netdev_free(struct uk_netdev *netdev);

/**
 * Register a network device with the driver operations table.
 *
 * @param netdev Pointer to the network device structure to register.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_netdev_register(struct uk_netdev *netdev);

/**
 * Get the current link state from the AENQ LINK_CHANGE events.
 *
 * @param dev Pointer to the network device.
 * @return true when the link is up, false when it is down.
 */
bool ena_netdev_link_get(struct uk_netdev *dev);

/**
 * Get the link state of the network device.
 *
 * @param dev Pointer to the network device.
 * @return 1 when the link is up, 0 when it is down.
 */
int ena_netdev_link_state_get(struct uk_netdev *dev);

unsigned int ena_netdev_rxq_recv_burst(struct uk_netdev *dev, uint16_t queue_id,
				       struct uk_netbuf *pkts[],
				       unsigned int n);

unsigned int ena_netdev_txq_xmit_burst(struct uk_netdev *dev, uint16_t queue_id,
				       struct uk_netbuf *pkts[],
				       unsigned int n);

#endif /* !__Unikraft__ */

/**
 * Dump diagnostic queue and ring state for a network device queue.
 *
 * @param dev Pointer to the network device.
 * @param qid Queue index to dump.
 */
void ena_netdev_dump_queue(struct uk_netdev *dev, uint16_t qid);

/**
 * Return the cumulative receive packet count for queue qid.
 * Used to log per-queue RSS distribution in the httpreply-mc accept path.
 * [Ticket ba82aec88b]
 *
 * @param dev Pointer to the network device.
 * @param qid RX queue index.
 * @return Cumulative packet count, or 0 if the queue does not exist.
 */
unsigned long ena_netdev_rxq_pkts(struct uk_netdev *dev, uint16_t qid);
uint32_t ena_netdev_rx_posted(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_aen_report(struct uk_netdev *dev, uint32_t *count,
			   uint64_t *rx_drops, uint64_t *tx_drops);

/**
 * Read the device-side counters with the GET_STATS admin command.
 * Basic counters (device RX/TX drops and packet totals) are always
 * read. ENI counters (packets shaped because an allowance was
 * exceeded: bw_in, bw_out, pps, conntrack, linklocal) are read only
 * when the device advertises the ENI_STATS capability; *eni_valid is
 * set to 1 when eni[0..4] hold values.
 * [Ticket 1152cbcaca]
 *
 * @param dev Pointer to the network device.
 * @param rx_drops Device-side RX drop count (may be NULL).
 * @param tx_drops Device-side TX drop count (may be NULL).
 * @param rx_pkts Device-side RX packet count (may be NULL).
 * @param tx_pkts Device-side TX packet count (may be NULL).
 * @param eni Five ENI allowance-exceeded counters (may be NULL).
 * @param eni_valid Set to 1 when eni holds values (may be NULL).
 * @return 0 on success, or a negative errno value on error.
 */
int ena_netdev_dev_stats(struct uk_netdev *dev, uint64_t *rx_drops,
			 uint64_t *tx_drops, uint64_t *rx_pkts,
			 uint64_t *tx_pkts, uint64_t *eni, int *eni_valid);

uint64_t ena_netdev_rx_refill_err(struct uk_netdev *dev, uint16_t qid);
uint64_t ena_netdev_rx_dropped(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_rx_kick(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_tx_ring_state(struct uk_netdev *dev, uint16_t qid,
			      uint32_t *free_reqs, uint32_t *inflight,
			      uint32_t *sq_tail, uint32_t *cq_head);
void ena_netdev_rx_ring_state(struct uk_netdev *dev, uint16_t qid,
			      uint32_t *free_reqs, uint32_t *inflight,
			      uint32_t *sq_tail, uint32_t *sq_head,
			      uint32_t *cq_head);
uint32_t ena_netdev_cq_unmask_off(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_rearm_cq_intr(struct uk_netdev *dev, uint16_t qid);

/**
 * Return the cumulative transmit packet count for queue qid.
 * Used to log per-queue TX distribution in the httpreply-mc heartbeat path.
 * [Ticket ba82aec88b]
 *
 * @param dev Pointer to the network device.
 * @param qid TX queue index.
 * @return Cumulative packet count, or 0 if the queue does not exist.
 */
unsigned long ena_netdev_txq_pkts(struct uk_netdev *dev, uint16_t qid);

#endif /* LIBENA_ENA_NETDEV_H */
