/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "ena_netdev.h"
#include "ena_datapath.h"
#include "ena_init.h"
#include "ena_intr.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __Unikraft__
/*
 * Upstream Unikraft declares no link_state_get or stop member in
 * struct uk_netdev_ops and no uk_alloc_get_current() in ukalloc.
 * The multi-core patch of this repository adds all three to the
 * same tree. Check each member once so the driver builds against
 * both trees. When the members are absent, the ops table omits
 * them and the RX netbuf allocator falls back to
 * uk_alloc_get_default() below.
 */
#if defined(__has_member)
#if __has_member(struct uk_netdev_ops, link_state_get)
#define ENA_UK_HAS_LINK_STATE_GET 1
#else
#define ENA_UK_HAS_LINK_STATE_GET 0
#endif
#if __has_member(struct uk_netdev_ops, stop)
#define ENA_UK_HAS_STOP 1
#else
#define ENA_UK_HAS_STOP 0
#endif
#else
#define ENA_UK_HAS_LINK_STATE_GET 0
#define ENA_UK_HAS_STOP 0
#endif
#if defined(CONFIG_LIBUKPAGING) && CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif
#endif /* __Unikraft__ */

static inline uint64_t ena_netbuf_phys_addr(void *vaddr)
{
#if defined(__Unikraft__) && defined(CONFIG_LIBUKPAGING) && CONFIG_LIBUKPAGING
	return (uint64_t)uk_paging_virt_to_phys((__vaddr_t)vaddr);
#else
	return (uint64_t)(uintptr_t)vaddr;
#endif
}

/* -------------------------------------------------------------------------
 * Shared Datapath and Netdev Helper Functions
 * ------------------------------------------------------------------------- */

/* Maximum AENQ events drained per datapath poll iteration. */
#define ENA_NETDEV_AENQ_POLL_BUDGET 8

/* Drain pending asynchronous events from the AENQ ring.
 * The driver dispatches them to the registered handler (default handler
 * registered at probe time). Called on every datapath poll iteration.
 * Returns the number of dispatched events, or a negative errno value. */
static int ena_netdev_drain_aenq(struct ena_adapter *adapter)
{
	return ena_admin_aenq_poll(adapter, ENA_NETDEV_AENQ_POLL_BUDGET);
}

/* Round a value down to the nearest power of two. A zero input returns
 * zero, because __builtin_clz(0) is undefined. */
static uint32_t ena_netdev_round_down_pow2(uint32_t v)
{
	if (v == 0)
		return 0;

	return 1u << (31u - (uint32_t)__builtin_clz(v));
}

/* Clamp descriptor count within driver and hardware limits */
static uint16_t ena_netdev_clamp_desc_count(uint16_t nb_desc,
					    uint16_t max_ring_size)
{
	if (nb_desc == 0)
		nb_desc = max_ring_size ? max_ring_size : ENA_DEFAULT_RING_DESC;

	if (max_ring_size && nb_desc > max_ring_size)
		nb_desc = max_ring_size;
	if (nb_desc > ENA_MAX_RING_DESC)
		nb_desc = ENA_MAX_RING_DESC;
	if (nb_desc < ENA_MIN_RING_DESC)
		nb_desc = ENA_MIN_RING_DESC;

	/* ena_ring_alloc rejects a depth that is not a power of two, and
	 * the rxq/txq info ops report nb_is_power_of_two. Round down, so
	 * a request such as 500 still builds a queue. ENA_MIN_RING_DESC
	 * is a power of two, so the value stays inside the limits.
	 * [Ticket 42d7cc6f99] */
	nb_desc = (uint16_t)ena_netdev_round_down_pow2(nb_desc);

	return nb_desc;
}

static void ena_netdev_cleanup_adapter_rings(struct ena_adapter *adapter);

/* Allocate ring pointer arrays in adapter. Reallocate and clean up old
 * rings when configure() runs again so queue counts never exceed array
 * bounds. [Ticket 809f3f30c2] */
static int ena_netdev_alloc_ring_arrays(struct ena_adapter *adapter,
					uint16_t nb_rx_queues,
					uint16_t nb_tx_queues)
{
	struct ena_ring **rx_rings;
	struct ena_ring **tx_rings;

	if (!adapter || nb_rx_queues == 0 || nb_tx_queues == 0)
		return -EINVAL;

	rx_rings = calloc(nb_rx_queues, sizeof(struct ena_ring *));
	if (!rx_rings)
		return -ENOMEM;

	tx_rings = calloc(nb_tx_queues, sizeof(struct ena_ring *));
	if (!tx_rings) {
		free(rx_rings);
		return -ENOMEM;
	}

	ena_netdev_cleanup_adapter_rings(adapter);

	adapter->rx_rings = rx_rings;
	adapter->num_rx_rings = nb_rx_queues;
	adapter->tx_rings = tx_rings;
	adapter->num_tx_rings = nb_tx_queues;

	return 0;
}

/* Create hardware queues for all configured rings with rollback on
 * error. IO queue q is bound to MSI-X vector q+1. Vector 0 is reserved
 * for the admin and AENQ events. Without an MSI-X table, every ring
 * uses ENA_ADMIN_MSIX_NONE (software polling mode). */
static int ena_netdev_start_rings_hw(struct ena_adapter *adapter,
				     uint16_t nb_rx, uint16_t nb_tx)
{
	uint16_t rx_created = 0;
	uint16_t tx_created = 0;
	uint16_t q;
	int ret;

	if (!adapter)
		return -EINVAL;

	/* Create hardware queues for TX rings */
	for (q = 0; q < nb_tx; q++) {
		if (adapter->tx_rings && adapter->tx_rings[q]) {
			uint32_t vector =
			    (adapter->irq_vectors) ? (uint32_t)(q + 1) : 0;
			ret = ena_ring_create_hw(adapter->tx_rings[q], vector);
			if (ret)
				goto err_rollback;
			tx_created++;
		}
	}

	/* Create hardware queues for RX rings */
	for (q = 0; q < nb_rx; q++) {
		if (adapter->rx_rings && adapter->rx_rings[q]) {
			uint32_t vector =
			    (adapter->irq_vectors) ? (uint32_t)(q + 1) : 0;
			ret = ena_ring_create_hw(adapter->rx_rings[q], vector);
			if (ret)
				goto err_rollback;
			rx_created++;
		}
	}

	/*
	 * Report the created queues and their MSI-X vectors at boot so that
	 * queue-per-core binding can be verified on the target.
	 */
	{
		char txvec[64];
		char rxvec[64];
		size_t txp = 0;
		size_t rxp = 0;
		uint16_t k;

		txvec[0] = '\0';
		rxvec[0] = '\0';

		if (adapter->irq_vectors) {
			for (k = 0; k < tx_created && txp < sizeof(txvec); k++)
				txp += (size_t)snprintf(
				    txvec + txp, sizeof(txvec) - txp, " q%u=%u",
				    k, (unsigned)(k + 1));
			for (k = 0; k < rx_created && rxp < sizeof(rxvec); k++)
				rxp += (size_t)snprintf(
				    rxvec + rxp, sizeof(rxvec) - rxp, " q%u=%u",
				    k, (unsigned)(k + 1));
			ena_info("rings: %u tx / %u rx queues created (msix "
				 "tx:%s rx:%s)",
				 (unsigned)tx_created, (unsigned)rx_created,
				 txvec, rxvec);
		} else {
			ena_info("rings: %u tx / %u rx queues created "
				 "(polling, no msix)",
				 (unsigned)tx_created, (unsigned)rx_created);
		}
	}

	/*
	 * Unmask the IO queue interrupts now that the queues exist.
	 * The device delivers the first interrupt per queue without
	 * this write, but the write is idempotent and makes the
	 * unmasked state explicit.
	 */
	if (adapter->irq_vectors)
		ena_intr_unmask_all(adapter);

	return 0;

err_rollback:
	/* Roll back all created queues on error */
	for (q = 0; q < rx_created; q++)
		if (adapter->rx_rings && adapter->rx_rings[q])
			ena_ring_destroy_hw(adapter->rx_rings[q]);
	for (q = 0; q < tx_created; q++)
		if (adapter->tx_rings && adapter->tx_rings[q])
			ena_ring_destroy_hw(adapter->tx_rings[q]);
	return ret;
}

/* Stop hardware queues and drain in-flight TX completions */
static int ena_netdev_stop_rings_hw(struct ena_adapter *adapter, uint16_t nb_rx,
				    uint16_t nb_tx)
{
	uint16_t q;

	if (!adapter)
		return -EINVAL;

	/* Drain in-flight TX completions */
	for (q = 0; q < nb_tx; q++)
		if (adapter->tx_rings && adapter->tx_rings[q])
			ena_tx_poll_completions(adapter->tx_rings[q], 0, NULL);

	/* Destroy hardware queues */
	for (q = 0; q < nb_rx; q++)
		if (adapter->rx_rings && adapter->rx_rings[q])
			ena_ring_destroy_hw(adapter->rx_rings[q]);

	for (q = 0; q < nb_tx; q++)
		if (adapter->tx_rings && adapter->tx_rings[q])
			ena_ring_destroy_hw(adapter->tx_rings[q]);

	return 0;
}

/* Free all software rings attached to adapter */
static void ena_netdev_cleanup_adapter_rings(struct ena_adapter *adapter)
{
	uint16_t q, count;

	if (!adapter)
		return;

	if (adapter->rx_rings) {
		count = adapter->num_rx_rings ? adapter->num_rx_rings
					      : adapter->max_rx_queues;
		for (q = 0; q < count; q++) {
			if (adapter->rx_rings[q]) {
				ena_ring_free(adapter->rx_rings[q]);
				adapter->rx_rings[q] = NULL;
			}
		}
		free(adapter->rx_rings);
		adapter->rx_rings = NULL;
		adapter->num_rx_rings = 0;
	}

	if (adapter->tx_rings) {
		count = adapter->num_tx_rings ? adapter->num_tx_rings
					      : adapter->max_tx_queues;
		for (q = 0; q < count; q++) {
			if (adapter->tx_rings[q]) {
				ena_ring_free(adapter->tx_rings[q]);
				adapter->tx_rings[q] = NULL;
			}
		}
		free(adapter->tx_rings);
		adapter->tx_rings = NULL;
		adapter->num_tx_rings = 0;
	}

#if !defined(__Unikraft__) || defined(CONFIG_LIBENA_RSS)
	ena_rss_fini(adapter);
#endif
}

/* Inspect packet payload and classify L3 and L4 protocols.
 * tso_supported comes from the device offload descriptor. A GSO frame
 * only gets tso_en when the device advertises tso_ipv4.
 * [Ticket b18e3ff663] */
static void ena_netdev_classify_tx_pkt(const struct uk_netbuf *pkt,
				       struct ena_tx_pkt *tx_pkt,
				       bool tso_supported)
{
	tx_pkt->l3_proto = ENA_ETH_IO_L3_PROTO_UNKNOWN;
	tx_pkt->l4_proto = ENA_ETH_IO_L4_PROTO_UNKNOWN;
	tx_pkt->l3_csum_en = false;
	tx_pkt->l4_csum_en = false;

	if (!pkt || !pkt->data || pkt->len < 14)
		return;

	const uint8_t *data = (const uint8_t *)pkt->data;
	uint16_t ethertype = (uint16_t)(((uint16_t)data[12] << 8) | data[13]);
	size_t l3_off = 14;

	if (ethertype == 0x8100 && pkt->len >= 18) {
		ethertype = (uint16_t)(((uint16_t)data[16] << 8) | data[17]);
		l3_off = 18;
	}

	if (ethertype == 0x0800) {
		tx_pkt->l3_proto = ENA_ETH_IO_L3_PROTO_IPV4;
		if (pkt->len >= l3_off + 20) {
			uint8_t proto = data[l3_off + 9];
			if (proto == 6)
				tx_pkt->l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
			else if (proto == 17)
				tx_pkt->l4_proto = ENA_ETH_IO_L4_PROTO_UDP;
		}
	} else if (ethertype == 0x86DD) {
		tx_pkt->l3_proto = ENA_ETH_IO_L3_PROTO_IPV6;
		if (pkt->len >= l3_off + 40) {
			uint8_t proto = data[l3_off + 6];
			if (proto == 6)
				tx_pkt->l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
			else if (proto == 17)
				tx_pkt->l4_proto = ENA_ETH_IO_L4_PROTO_UDP;
		}
	}

	/* Propagate IPv4 Don't Fragment flag to the TX descriptor.
	 * [Ticket 089d6b3101] */
	if (tx_pkt->l3_proto == ENA_ETH_IO_L3_PROTO_IPV4 &&
	    l3_off + 20u <= pkt->len)
		tx_pkt->df = (data[l3_off + 6] & 0x40u) != 0;

	/* Selectively enable hardware checksum offload if requested */
	if (pkt->flags & UK_NETBUF_F_PARTIAL_CSUM) {
		if (tx_pkt->l3_proto == ENA_ETH_IO_L3_PROTO_IPV4)
			tx_pkt->l3_csum_en = true;
		if (tx_pkt->l4_proto == ENA_ETH_IO_L4_PROTO_TCP ||
		    tx_pkt->l4_proto == ENA_ETH_IO_L4_PROTO_UDP)
			tx_pkt->l4_csum_en = true;
	}
	/* GSO TCPv4: carry MSS and header geometry to the metadata
	 * descriptor. Parse the headers the stack built. Reject a
	 * malformed buffer, and reject any GSO frame when the device
	 * does not advertise tso_ipv4: without tso_en the caller drops
	 * the frame. [Ticket ac1f94c400, b18e3ff663, 089d6b3101] */
	if ((pkt->flags & UK_NETBUF_F_GSO_TCPV4) &&
	    tx_pkt->l3_proto == ENA_ETH_IO_L3_PROTO_IPV4 &&
	    tx_pkt->l4_proto == ENA_ETH_IO_L4_PROTO_TCP && pkt->gso_size != 0 &&
	    pkt->gso_size <= 0x3FFFu) {
		size_t ihl = (size_t)(data[l3_off] & 0x0Fu) * 4u;
		size_t l4_off = l3_off + ihl;

		if (ihl >= 20u && l4_off + 20u <= pkt->len) {
			size_t l4_len = (size_t)(data[l4_off + 12] >> 4) * 4u;
			size_t calc_hdr = l4_off + l4_len;
			size_t hdr_len = pkt->header_len
					     ? (size_t)pkt->header_len
					     : calc_hdr;

			if (l4_len >= 20u && calc_hdr <= pkt->len &&
			    hdr_len >= calc_hdr && hdr_len <= 255u &&
			    hdr_len <= pkt->len && tso_supported) {
				tx_pkt->tso_en = true;
				tx_pkt->mss = pkt->gso_size;
				tx_pkt->header_len = (uint16_t)hdr_len;
				tx_pkt->l3_hdr_off = (uint8_t)l3_off;
				tx_pkt->l3_hdr_len = (uint8_t)ihl;
				tx_pkt->l4_hdr_len_words =
				    (uint8_t)(l4_len / 4u);
				/* Match upstream ena_tx_csum on TSO
				 * frames: turn the L3 and L4 checksum
				 * engines on and keep l4_csum_partial
				 * clear. The device rebuilds one L4
				 * pseudo-header per segment from the
				 * metadata descriptor. Partial mode
				 * makes the device seed the checksum
				 * from the L4 field, and the spec
				 * reserves it for IPv6 routing
				 * headers. With it set, the fabric
				 * dropped every cut segment. [Ticket
				 * b18e3ff663] */
				tx_pkt->l3_csum_en = true;
				tx_pkt->l4_csum_en = true;
				tx_pkt->l4_csum_partial = false;
			}
		}
	}
}

/* Free RX queue bounce buffer and tracking metadata */
static void ena_netdev_free_rxq_bounce(struct uk_netdev_rx_queue *rxq)
{
	if (!rxq)
		return;

	if (rxq->bounce_buf) {
		ena_dma_free(rxq->bounce_buf, rxq->bounce_phys);
		rxq->bounce_buf = NULL;
		rxq->bounce_phys = 0;
	}

	if (rxq->bounce_free_ids) {
		free(rxq->bounce_free_ids);
		rxq->bounce_free_ids = NULL;
	}

	if (rxq->bounce_map) {
		free(rxq->bounce_map);
		rxq->bounce_map = NULL;
	}

	rxq->bounce_free_head = 0;
	rxq->bounce_free_tail = 0;
	rxq->bounce_free_count = 0;
	rxq->pending_slot = -1;
	rxq->nb_desc = 0;
	/* A partial frame must not outlive the queue it came from.
	 * [Ticket 6fd56c8d29] */
	rxq->chain_head = NULL;
	rxq->chain_tail = NULL;
}

/* Free TX queue bounce buffer */
static void ena_netdev_free_txq_bounce(struct uk_netdev_tx_queue *txq)
{
	if (!txq)
		return;

	if (txq->bounce_buf) {
		ena_dma_free(txq->bounce_buf, txq->bounce_phys);
		txq->bounce_buf = NULL;
		txq->bounce_phys = 0;
	}

	if (txq->bounce_free_ids) {
		free(txq->bounce_free_ids);
		txq->bounce_free_ids = NULL;
	}

	if (txq->bounce_map) {
		free(txq->bounce_map);
		txq->bounce_map = NULL;
	}

	txq->bounce_in_use = false;
	txq->bounce_req_id = 0;
	txq->bounce_wait_polls = 0;
	txq->bounce_free_head = 0;
	txq->bounce_free_tail = 0;
	txq->bounce_free_count = 0;
	txq->nb_desc = 0;
}

/* Reclaim the bounce slot tied to one completed TX request.
 * ena_tx_poll_completions calls this through ring->tx_complete_cb for each
 * completion, so reclaim is O(1) per completion. The old path scanned all
 * nb_desc map entries on every send. [Ticket 292e049bf4] */
static void ena_netdev_txq_reclaim_slot(void *arg, uint16_t req_id)
{
	struct uk_netdev_tx_queue *txq = (struct uk_netdev_tx_queue *)arg;
	int16_t slot;

	if (!txq || !txq->bounce_map || req_id >= txq->nb_desc)
		return;

	slot = txq->bounce_map[req_id];
	if (slot < 0)
		return;

	txq->bounce_map[req_id] = -1;
	if (txq->bounce_free_ids && txq->nb_desc > 0) {
		txq->bounce_free_ids[txq->bounce_free_tail] = (uint16_t)slot;
		txq->bounce_free_tail = (uint16_t)((txq->bounce_free_tail + 1) &
						   (txq->nb_desc - 1));
		txq->bounce_free_count++;
	}
	txq->bounce_wait_polls = 0;
	txq->bounce_in_use = (txq->bounce_free_count < txq->nb_desc);
}

/* Return a dropped RX netbuf bounce slot to the queue pool and free the netbuf
 */
static void ena_netdev_rxq_drop_netbuf(void *arg, void *netbuf)
{
	struct uk_netdev_rx_queue *rxq = (struct uk_netdev_rx_queue *)arg;
	struct uk_netbuf *nb = (struct uk_netbuf *)netbuf;

	if (!rxq || !nb)
		return;

#ifdef __Unikraft__
	uk_netbuf_free(nb);
#endif
}

/* Free every fragment the queue already chained for a partial frame and
 * clear the chain pointers. A dropped fragment ends the frame, so the
 * stack must not see half a packet, and the next packet must not append
 * to the stale chain. [Ticket 6fd56c8d29] */
static void ena_netdev_rxq_drop_chain(struct uk_netdev_rx_queue *rxq)
{
	struct uk_netbuf *frag;

	if (!rxq)
		return;

	frag = rxq->chain_head;
	while (frag) {
		struct uk_netbuf *next = frag->next;

		if (rxq->ring && rxq->ring->drop_netbuf_cb)
			rxq->ring->drop_netbuf_cb(rxq->ring->drop_netbuf_arg,
						  frag);
		else
			ena_netdev_rxq_drop_netbuf(rxq, frag);
		frag = next;
	}
	rxq->chain_head = NULL;
	rxq->chain_tail = NULL;
}

/* Free and clear the partial-frame chain of every RX queue. A stop ends
 * the datapath, so a half-received frame must not survive it. [Ticket
 * 6fd56c8d29] [Ticket 77ba332003] */
static void ena_netdev_clear_rx_chains(struct uk_netdev_rx_queue *rxqs,
				       uint16_t nq)
{
	uint16_t q;

	for (q = 0; q < nq && q < ENA_NETDEV_MAX_QUEUES; q++)
		ena_netdev_rxq_drop_chain(&rxqs[q]);
}

/* Submit one prepared TX packet on a ring. If the ring uses a device
 * LLQ push buffer, the descriptor and the inline header go to BAR2 and
 * the doorbell is rung inside ena_llq_tx_push(). Otherwise the standard
 * host-memory submission path is used. */
static int ena_netdev_tx_xmit_one(struct ena_ring *ring,
				  const struct ena_tx_pkt *tx_pkt,
				  const void *hdr_data __attribute__((unused)),
				  uint16_t *out_req_id, int kick)
{
#if !defined(__Unikraft__) || defined(CONFIG_LIBENA_LLQ)
	/* The LLQ push path sends no TSO metadata descriptor.
	 * Reject TSO frames on an LLQ ring instead of falling through
	 * to host-memory SQ submission. [Ticket ac1f94c400] [Ticket 2210013804]
	 */
	if (ring->is_llq) {
		if (tx_pkt->tso_en)
			return -EOPNOTSUPP;

		uint32_t max_hdr =
		    ring->llq_header_len ? ring->llq_header_len : 96;
		uint16_t hdr_len =
		    (uint16_t)(tx_pkt->len < max_hdr ? tx_pkt->len : max_hdr);

		return ena_llq_tx_push(ring, tx_pkt, hdr_data, hdr_len,
				       out_req_id);
	}
#endif

	{
		int ret = ena_tx_submit(ring, tx_pkt, out_req_id);

		if (ret == 0 && kick)
			ena_tx_doorbell(ring);
		return ret;
	}
}

static void *ena_netbuf_alloc_helper(void *arg, uint64_t *phys_out,
				     uint32_t *len_out)
{
	struct uk_netdev_rx_queue *rxq = (struct uk_netdev_rx_queue *)arg;
	struct uk_netbuf *nb = NULL;
	uint64_t phys;

	if (rxq && rxq->alloc_rxpkts) {
		uint16_t n = rxq->alloc_rxpkts(rxq->alloc_rxpkts_argp, &nb, 1);
		if (n == 0 || !nb)
			return NULL;
	} else {
#ifdef __Unikraft__
		/*
		 * The run-to-completion core allocates from its own
		 * per-core allocator (the default if none is bound).
		 * Upstream ukalloc declares no uk_alloc_get_current().
		 * Use the default allocator when the multi-core patch
		 * is absent.
		 */
#if ENA_UK_HAS_LINK_STATE_GET
		struct uk_alloc *a = uk_alloc_get_current();
#else
		struct uk_alloc *a = uk_alloc_get_default();
#endif
		nb = uk_netbuf_alloc_buf(a, ENA_RX_BUF_SIZE, ENA_NETDEV_IOALIGN,
					 0, 0, NULL);
		if (!nb)
			return NULL;
#else
		return NULL;
#endif
	}

	phys = ena_netbuf_phys_addr(nb->data);
	if (phys < ENA_DMA_LOW_MEM_LIMIT && rxq && rxq->bounce_buf) {
		if (rxq->bounce_free_count == 0) {
			/* No free bounce slots available */
#ifdef __Unikraft__
			uk_netbuf_free(nb);
#endif
			return NULL;
		}

		uint16_t slot = rxq->bounce_free_ids[rxq->bounce_free_head];
		rxq->bounce_free_head = (uint16_t)((rxq->bounce_free_head + 1) &
						   (rxq->nb_desc - 1));
		rxq->bounce_free_count--;
		rxq->pending_slot = (int16_t)slot;

		if (phys_out)
			*phys_out = rxq->bounce_phys +
				    ((uint64_t)slot * ENA_RX_BUF_SIZE);
		if (len_out) {
			/* Never offer more than the netbuf can hold */
			*len_out = (nb->buflen < ENA_RX_BUF_SIZE)
				       ? (uint32_t)nb->buflen
				       : (uint32_t)ENA_RX_BUF_SIZE;
		}
	} else {
		if (phys_out)
			*phys_out = phys;
		if (len_out)
			*len_out = (uint32_t)nb->buflen;
	}

	return nb;
}

#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
/*
 * Bisect the heap overrun: check the ukalloc canary of a freshly received
 * netbuf before it is handed to the network stack. If this fires, the
 * overrun happened in the driver or the device DMA. If it stays silent
 * here but the ukalloc free-path canary fires later, the overrun is in
 * the stack (lwIP/app). [Ticket a9c6945c21]
 */
extern int uk_alloc_canary_check(const void *ptr);

static void ena_rx_check_canary(struct uk_netbuf *nb, unsigned int qid)
{
	if (nb && nb->_b && uk_alloc_canary_check(nb->_b))
		ena_err("rx canary: netbuf overrun nb=%p buf=%p buflen=%zu "
			"len=%u q%u",
			nb, nb->buf, nb->buflen, (unsigned)nb->len, qid);
}
#endif

/* Check whether the next completion descriptor is ready. */
static int ena_netdev_rx_status(struct ena_ring *ring)
{
	int status = UK_NETDEV_STATUS_SUCCESS;

	if (ring->cq_virt) {
		const struct ena_eth_io_rx_cdesc_base *cdesc_ring =
		    (const struct ena_eth_io_rx_cdesc_base *)ring->cq_virt;
		volatile const uint32_t *status_ptr =
		    (volatile const uint32_t *)&cdesc_ring[ring->cq_head &
							   (ring->cq_depth - 1)]
			.status;
		uint32_t status_val = ena_le32_to_cpu(*status_ptr);
		uint8_t phase =
		    (uint8_t)((status_val &
			       ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK) >>
			      ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT);

		if (phase == ring->cq_phase)
			status |= UK_NETDEV_STATUS_MORE;
	}

	return status;
}

#ifdef __Unikraft__

static void ena_netdev_info_get(struct uk_netdev *dev,
				struct uk_netdev_info *info)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;

	info->max_rx_queues =
	    adapter->max_rx_queues ? adapter->max_rx_queues : 1;
	info->max_tx_queues =
	    adapter->max_tx_queues ? adapter->max_tx_queues : 1;
	info->max_mtu = adapter->max_mtu ? adapter->max_mtu : ENA_DEFAULT_MTU;
	info->nb_encap_tx = 0;
	info->nb_encap_rx = 0;
	info->ioalign = ENA_NETDEV_IOALIGN;
	info->in_queue_pairs = 1;
	/* Advertise TSO4 only when the device advertises tso_ipv4 in
	 * its stateless offload descriptor. Run 2 on the c6i device
	 * (tx_caps 0x00000003) showed the device completes the meta+
	 * data pair but emits one whole frame per pair: it reports no
	 * TSO to this driver. [Ticket b18e3ff663] */
	info->features = UK_NETDEV_F_PARTIAL_CSUM | UK_NETDEV_F_LRO;
	if ((adapter->offload_tx_caps & ENA_ADMIN_OFFLOAD_TX_TSO_IPV4) &&
	    !adapter->llq_info.enabled)
		info->features |= UK_NETDEV_F_TSO4;
}

static int ena_netdev_rxq_info_get(struct uk_netdev *dev,
				   uint16_t queue_id __attribute__((unused)),
				   struct uk_netdev_queue_info *queue_info)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	queue_info->nb_min = 32;
	queue_info->nb_max = edev->adapter.max_rx_ring_size
				 ? edev->adapter.max_rx_ring_size
				 : ENA_DEFAULT_RING_DESC;
	queue_info->nb_align = 1;
	queue_info->nb_is_power_of_two = 1;
	return 0;
}

static int ena_netdev_txq_info_get(struct uk_netdev *dev,
				   uint16_t queue_id __attribute__((unused)),
				   struct uk_netdev_queue_info *queue_info)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	queue_info->nb_min = 32;
	queue_info->nb_max = edev->adapter.max_tx_ring_size
				 ? edev->adapter.max_tx_ring_size
				 : ENA_DEFAULT_RING_DESC;
	queue_info->nb_align = 1;
	queue_info->nb_is_power_of_two = 1;
	return 0;
}

static unsigned ena_netdev_promisc_get(struct uk_netdev *dev
				       __attribute__((unused)))
{
	return 0;
}

static const struct uk_hwaddr *ena_netdev_mac_get(struct uk_netdev *dev)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	return (const struct uk_hwaddr *)edev->adapter.mac_addr;
}

static uint16_t ena_netdev_mtu_get(struct uk_netdev *dev)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	return edev->adapter.mtu ? edev->adapter.mtu : ENA_DEFAULT_MTU;
}

bool ena_netdev_link_get(struct uk_netdev *dev)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	return edev->adapter.link_up;
}

int ena_netdev_link_state_get(struct uk_netdev *dev)
{
	if (!dev)
		return 0;

	return ena_netdev_link_get(dev) ? 1 : 0;
}

static int ena_netdev_configure(struct uk_netdev *dev,
				const struct uk_netdev_conf *conf)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;

	if (!conf)
		return -EINVAL;

	/* Reject reconfiguration while the device is running. */
	if (uk_netdev_state_get(dev) == UK_NETDEV_RUNNING)
		return -EBUSY;

	if (conf->nb_rx_queues == 0 ||
	    (adapter->max_rx_queues &&
	     conf->nb_rx_queues > adapter->max_rx_queues) ||
	    conf->nb_rx_queues > ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (conf->nb_tx_queues == 0 ||
	    (adapter->max_tx_queues &&
	     conf->nb_tx_queues > adapter->max_tx_queues) ||
	    conf->nb_tx_queues > ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	int ret = ena_netdev_alloc_ring_arrays(adapter, conf->nb_rx_queues,
					       conf->nb_tx_queues);
	if (ret)
		return ret;

	/* Release stale bounce state and ring pointers from prior configure().
	 * [Ticket 809f3f30c2] */
	for (uint16_t q = 0; q < ENA_NETDEV_MAX_QUEUES; q++) {
		ena_netdev_free_rxq_bounce(&edev->rx_queues[q]);
		ena_netdev_free_txq_bounce(&edev->tx_queues[q]);
		edev->rx_queues[q].ring = NULL;
		edev->tx_queues[q].ring = NULL;
	}

	return 0;
}

static struct uk_netdev_rx_queue *
ena_netdev_rxq_configure(struct uk_netdev *dev, uint16_t queue_id,
			 uint16_t nb_desc, struct uk_netdev_rxqueue_conf *conf)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;
	struct ena_ring *ring = NULL;
	uint16_t i;
	int ret;

	if (queue_id >= ENA_NETDEV_MAX_QUEUES ||
	    (adapter->num_rx_rings && queue_id >= adapter->num_rx_rings))
		return NULL;

	/* Reject reconfiguration while the device is running. */
	if (uk_netdev_state_get(dev) == UK_NETDEV_RUNNING)
		return NULL;

	ena_info("rxq_configure: qid=%u nb_desc=%u max_rx_ring_size=%u",
		 queue_id, nb_desc, adapter->max_rx_ring_size);

	nb_desc =
	    ena_netdev_clamp_desc_count(nb_desc, adapter->max_rx_ring_size);

	/* Release previous resources if reconfigured */
	if (adapter->rx_rings && adapter->rx_rings[queue_id]) {
		ena_ring_free(adapter->rx_rings[queue_id]);
		adapter->rx_rings[queue_id] = NULL;
	}
	ena_netdev_free_rxq_bounce(&edev->rx_queues[queue_id]);

	ret = ena_ring_alloc(adapter, queue_id, ENA_RING_TYPE_RX, nb_desc,
			     nb_desc, &ring);
	if (ret)
		return NULL;

	if (adapter->rx_rings)
		adapter->rx_rings[queue_id] = ring;

	edev->rx_queues[queue_id].ring = ring;
	edev->rx_queues[queue_id].queue_id = queue_id;
	edev->rx_queues[queue_id].adapter = adapter;
	edev->rx_queues[queue_id].allocator = conf ? conf->a : NULL;
	edev->rx_queues[queue_id].alloc_rxpkts =
	    conf ? conf->alloc_rxpkts : NULL;
	edev->rx_queues[queue_id].alloc_rxpkts_argp =
	    conf ? conf->alloc_rxpkts_argp : NULL;
	edev->rx_queues[queue_id].nb_desc = nb_desc;

	ring->drop_netbuf_cb = ena_netdev_rxq_drop_netbuf;
	ring->drop_netbuf_arg = &edev->rx_queues[queue_id];
	ring->refill_netbuf = ena_netbuf_alloc_helper;
	ring->refill_arg = &edev->rx_queues[queue_id];

	/* Allocate per-slot bounce buffers for low memory descriptors */
	edev->rx_queues[queue_id].bounce_buf =
	    ena_dma_alloc((size_t)nb_desc * ENA_RX_BUF_SIZE,
			  &edev->rx_queues[queue_id].bounce_phys);
	if (!edev->rx_queues[queue_id].bounce_buf) {
		ena_ring_free(ring);
		if (adapter->rx_rings)
			adapter->rx_rings[queue_id] = NULL;
		return NULL;
	}

	edev->rx_queues[queue_id].bounce_free_ids =
	    calloc(nb_desc, sizeof(uint16_t));
	if (!edev->rx_queues[queue_id].bounce_free_ids) {
		ena_netdev_free_rxq_bounce(&edev->rx_queues[queue_id]);
		ena_ring_free(ring);
		if (adapter->rx_rings)
			adapter->rx_rings[queue_id] = NULL;
		return NULL;
	}

	edev->rx_queues[queue_id].bounce_map =
	    malloc(nb_desc * sizeof(int16_t));
	if (!edev->rx_queues[queue_id].bounce_map) {
		ena_netdev_free_rxq_bounce(&edev->rx_queues[queue_id]);
		ena_ring_free(ring);
		if (adapter->rx_rings)
			adapter->rx_rings[queue_id] = NULL;
		return NULL;
	}

	for (i = 0; i < nb_desc; i++) {
		edev->rx_queues[queue_id].bounce_free_ids[i] = i;
		edev->rx_queues[queue_id].bounce_map[i] = -1;
	}
	edev->rx_queues[queue_id].bounce_free_head = 0;
	edev->rx_queues[queue_id].bounce_free_tail = 0;
	edev->rx_queues[queue_id].bounce_free_count = nb_desc;
	edev->rx_queues[queue_id].pending_slot = -1;

	return &edev->rx_queues[queue_id];
}

static struct uk_netdev_tx_queue *
ena_netdev_txq_configure(struct uk_netdev *dev, uint16_t queue_id,
			 uint16_t nb_desc, struct uk_netdev_txqueue_conf *conf)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;
	struct ena_ring *ring = NULL;
	int ret;

	(void)conf;

	if (queue_id >= ENA_NETDEV_MAX_QUEUES ||
	    (adapter->num_tx_rings && queue_id >= adapter->num_tx_rings))
		return NULL;

	/* Reject reconfiguration while the device is running. */
	if (uk_netdev_state_get(dev) == UK_NETDEV_RUNNING)
		return NULL;

	ena_info("txq_configure: qid=%u nb_desc=%u max_tx_ring_size=%u",
		 queue_id, nb_desc, adapter->max_tx_ring_size);

	nb_desc =
	    ena_netdev_clamp_desc_count(nb_desc, adapter->max_tx_ring_size);

	/* Release previous resources if reconfigured */
	if (adapter->tx_rings && adapter->tx_rings[queue_id]) {
		ena_ring_free(adapter->tx_rings[queue_id]);
		adapter->tx_rings[queue_id] = NULL;
	}
	ena_netdev_free_txq_bounce(&edev->tx_queues[queue_id]);

	ret = ena_ring_alloc(adapter, queue_id, ENA_RING_TYPE_TX, nb_desc,
			     nb_desc, &ring);
	if (ret)
		return NULL;

	if (adapter->tx_rings)
		adapter->tx_rings[queue_id] = ring;

	uint16_t i;

	edev->tx_queues[queue_id].ring = ring;
	edev->tx_queues[queue_id].queue_id = queue_id;
	edev->tx_queues[queue_id].adapter = adapter;
	edev->tx_queues[queue_id].bounce_in_use = false;
	edev->tx_queues[queue_id].bounce_req_id = 0;
	edev->tx_queues[queue_id].bounce_wait_polls = 0;
	edev->tx_queues[queue_id].nb_desc = nb_desc;

	/* Reclaim each TX bounce slot at its completion instead of scanning
	 * the whole map on every send. [Ticket 292e049bf4] */
	ring->tx_complete_cb = ena_netdev_txq_reclaim_slot;
	ring->tx_complete_arg = &edev->tx_queues[queue_id];

	edev->tx_queues[queue_id].bounce_buf =
	    ena_dma_alloc((size_t)nb_desc * ENA_TX_BOUNCE_SIZE,
			  &edev->tx_queues[queue_id].bounce_phys);
	if (!edev->tx_queues[queue_id].bounce_buf) {
		ena_ring_free(ring);
		if (adapter->tx_rings)
			adapter->tx_rings[queue_id] = NULL;
		return NULL;
	}

	edev->tx_queues[queue_id].bounce_free_ids =
	    calloc(nb_desc, sizeof(uint16_t));
	if (!edev->tx_queues[queue_id].bounce_free_ids) {
		ena_netdev_free_txq_bounce(&edev->tx_queues[queue_id]);
		ena_ring_free(ring);
		if (adapter->tx_rings)
			adapter->tx_rings[queue_id] = NULL;
		return NULL;
	}

	edev->tx_queues[queue_id].bounce_map =
	    malloc(nb_desc * sizeof(int16_t));
	if (!edev->tx_queues[queue_id].bounce_map) {
		ena_netdev_free_txq_bounce(&edev->tx_queues[queue_id]);
		ena_ring_free(ring);
		if (adapter->tx_rings)
			adapter->tx_rings[queue_id] = NULL;
		return NULL;
	}

	for (i = 0; i < nb_desc; i++) {
		edev->tx_queues[queue_id].bounce_free_ids[i] = i;
		edev->tx_queues[queue_id].bounce_map[i] = -1;
	}
	edev->tx_queues[queue_id].bounce_free_head = 0;
	edev->tx_queues[queue_id].bounce_free_tail = 0;
	edev->tx_queues[queue_id].bounce_free_count = nb_desc;

	return &edev->tx_queues[queue_id];
}

static int ena_netdev_start(struct uk_netdev *dev)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;
	int ret;

	ret = ena_netdev_start_rings_hw(adapter, adapter->num_rx_rings,
					adapter->num_tx_rings);
	if (ret)
		return ret;

	/*
	 * Refill only queue 0 at device start. Queues for secondary cores
	 * are refilled on-demand by their owning run-to-completion core during
	 * its first poll iteration. This ensures netbufs are allocated from
	 * each core's dedicated per-core allocator.
	 */
	if (adapter->rx_rings && adapter->rx_rings[0]) {
		ena_rx_refill(
		    adapter->rx_rings[0], adapter->rx_rings[0]->sq_depth - 1,
		    ena_netbuf_alloc_helper, &edev->rx_queues[0], NULL);
	}

#if !defined(__Unikraft__) || defined(CONFIG_LIBENA_RSS)
	if (adapter->num_rx_rings > 1) {
		ret = ena_rss_configure(adapter, adapter->num_rx_rings);
		if (ret) {
			ena_warn("netdev start: RSS configuration failed (%d), "
				 "continuing without RSS",
				 ret);
		}
	}
#endif

	adapter->link_up = true;

	return 0;
}

static int ena_netdev_stop(struct uk_netdev *dev)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;

	adapter->link_up = false;
	ena_netdev_clear_rx_chains(edev->rx_queues, ENA_NETDEV_MAX_QUEUES);
	return ena_netdev_stop_rings_hw(adapter, adapter->num_rx_rings,
					adapter->num_tx_rings);
}

/* Maximum TX completions reaped from one ring per poll iteration. */
#define ENA_NETDEV_TX_POLL_BUDGET 32

/* Reap TX completions from all TX rings. The lwIP mainloop calls the
 * RX poll on every loop iteration, including idle iterations, so this
 * also runs while no new transmit is submitted. Reaping frees the
 * request IDs and SQ descriptors of completed packets. Without it the
 * completion queue drains only when the next packet is sent, and the
 * ring exhausts while the peer pauses. */
/* Reap TX completions from one dedicated TX ring. */
static void ena_netdev_poll_tx_completions_queue(struct ena_adapter *adapter,
						 uint16_t queue_id)
{
	if (!adapter || !adapter->tx_rings)
		return;

	if (queue_id < adapter->num_tx_rings && adapter->tx_rings[queue_id])
		ena_tx_poll_completions(adapter->tx_rings[queue_id],
					ENA_NETDEV_TX_POLL_BUDGET, NULL);
}

static inline void ena_netdev_rx_refill_helper(struct ena_ring *ring,
					       struct uk_netdev_rx_queue *queue)
{
	unsigned int to_refill = (ring->free_req_count >= ring->sq_depth)
				     ? (ring->sq_depth - 1)
				     : ring->free_req_count;
	unsigned int refilled = 0;
	int ref_ret;

	/* ena_rx_refill also runs when to_refill is zero. It posts
	 * nothing and re-arms the RX doorbell with the current
	 * submission pointer. The device resumes fetching RX
	 * descriptors only after a doorbell write, so a full ring
	 * must still be re-published on every poll. This keeps the
	 * queue alive after an idle period. [Ticket 6069373755] */
	ref_ret = ena_rx_refill(ring, to_refill, ena_netbuf_alloc_helper, queue,
				&refilled);
	if (ref_ret < 0 || (ring->free_req_count > 1 && refilled == 0))
		ring->rx_refill_err++;
}

/* Per-frame receive body shared by the single-packet and the burst path.
 * inline_kicks=1 keeps today's behavior exactly: every poll rings the CQ
 * doorbell and every return point replenishes the ring. inline_kicks=0
 * defers both: the burst caller drains many frames, then rings the CQ
 * doorbell once and replenishes once, replacing two posted MMIO writes per
 * frame with two per batch. [Ticket b2eb2eeba8] */
static struct uk_netbuf *ena_netdev_rx_body(struct uk_netdev_rx_queue *queue,
					    int inline_kicks)
{
	struct ena_rx_pkt rx_pkt;
	struct ena_ring *ring;
	int ret;

	if (!queue || !queue->ring)
		return NULL;

	ring = queue->ring;

	while (1) {
		unsigned int dropped_count = 0;

		ret =
		    inline_kicks
			? ena_rx_poll(ring, &rx_pkt, 1, &dropped_count)
			: ena_rx_poll_nokick(ring, &rx_pkt, 1, &dropped_count);
		if (dropped_count > 0) {
			/* The ring layer dropped a completion, so this
			 * poll never saw that fragment. A chain that
			 * waits for it is incomplete: free it and clear
			 * the pointers. [Ticket 664f7a0ec4] */
			ena_netdev_rxq_drop_chain(queue);
		}
		if (ret <= 0) {
			if (inline_kicks)
				ena_netdev_rx_refill_helper(ring, queue);
			return NULL;
		}

		if (!rx_pkt.netbuf) {
			if (inline_kicks)
				ena_netdev_rx_refill_helper(ring, queue);
			return NULL;
		}

		struct uk_netbuf *nb = (struct uk_netbuf *)rx_pkt.netbuf;
		int16_t slot =
		    (queue->bounce_map && rx_pkt.req_id < queue->nb_desc)
			? queue->bounce_map[rx_pkt.req_id]
			: -1;
		bool dropped = false;

		nb->len = rx_pkt.len;
		nb->next = NULL;

		/* Set DATA_VALID if hardware validated L3 and L4 checksums. */
		if (!rx_pkt.l3_csum_err && !rx_pkt.l4_csum_err &&
		    rx_pkt.l4_csum_checked)
			nb->flags |= UK_NETBUF_F_DATA_VALID;

		/* Copy payload if received into a low memory bounce slot. */
		if (slot >= 0) {
			queue->bounce_map[rx_pkt.req_id] = -1;
			if (queue->bounce_buf &&
			    (uint16_t)slot < queue->nb_desc && nb->data) {
				void *slot_virt =
				    (char *)queue->bounce_buf +
				    ((size_t)slot * ENA_RX_BUF_SIZE);

				/* Drop the packet if it does not fit the
				 * application buffer, or if the offset and
				 * length reach past the slot. */
				if (rx_pkt.len <= nb->buflen &&
				    (uint32_t)rx_pkt.offset + rx_pkt.len <=
					ENA_RX_BUF_SIZE)
					memcpy(nb->data,
					       (char *)slot_virt +
						   rx_pkt.offset,
					       rx_pkt.len);
				else
					dropped = true;
			}

			/* Return slot to bounce free pool. */
			if (queue->bounce_free_ids && queue->nb_desc > 0) {
				queue
				    ->bounce_free_ids[queue->bounce_free_tail] =
				    (uint16_t)slot;
				queue->bounce_free_tail =
				    (uint16_t)((queue->bounce_free_tail + 1) &
					       (queue->nb_desc - 1));
				queue->bounce_free_count++;
			}
		} else if (rx_pkt.offset && nb->data) {
			/* The device wrote the packet data at an offset
			 * inside the buffer. Move the data pointer to the
			 * start of the packet data. [Ticket bd0a825551] */
			if ((uint32_t)rx_pkt.offset + rx_pkt.len <= nb->buflen)
				nb->data = (char *)nb->data + rx_pkt.offset;
			else
				dropped = true;
		}

		if (dropped) {
			ring->rx_dropped++;
			ena_netdev_rxq_drop_netbuf(queue, nb);
			/* A drop ends the frame. Free the fragments that
			 * are already chained and clear the chain. */
			ena_netdev_rxq_drop_chain(queue);
			if (inline_kicks)
				ena_netdev_rx_refill_helper(ring, queue);
			return NULL;
		}

		/* Replenish consumed descriptors. */
		if (inline_kicks)
			ena_netdev_rx_refill_helper(ring, queue);

#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
		ena_rx_check_canary(nb, queue->queue_id);
#endif

		/* Packet reassembly: handle both single-descriptor and
		 * multi-descriptor frames. */
		if (!queue->chain_head) {
			if (rx_pkt.first && !rx_pkt.last) {
				queue->chain_head = nb;
				queue->chain_tail = nb;
				continue;
			}
			return nb;
		} else {
			queue->chain_tail->next = nb;
			queue->chain_tail = nb;
			if (rx_pkt.last) {
				struct uk_netbuf *head = queue->chain_head;

				queue->chain_head = NULL;
				queue->chain_tail = NULL;
				return head;
			}
			continue;
		}
	}
}

/*
 * Single-packet receive. Drain async events, reap this queue's TX
 * completions, replenish, then deliver one frame.
 */
int ena_netdev_rx_one(struct uk_netdev *dev, struct uk_netdev_rx_queue *queue,
		      struct uk_netbuf **pkt)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct uk_netbuf *nb;

	if (!queue || !queue->ring || !pkt)
		return -EINVAL;

	/* Only queue 0 drains asynchronous events. */
	if (queue->queue_id == 0)
		ena_netdev_drain_aenq(&edev->adapter);

	/* Reap TX completions for this queue only. Draining another
	 * core's TX CQ frees that core's netbufs on this core's
	 * per-core heap and corrupts the allocator. */
	ena_netdev_poll_tx_completions_queue(&edev->adapter, queue->queue_id);

	/* Replenish depleted descriptors before polling. */
	ena_netdev_rx_refill_helper(queue->ring, queue);

	nb = ena_netdev_rx_body(queue, 1);
	if (!nb)
		return 0;
	*pkt = nb;
	return ena_netdev_rx_status(queue->ring);
}

/*
 * Native burst receive: drain up to n completed frames from one queue,
 * deferring the CQ doorbell and the refill doorbell to one write each for
 * the whole batch (the single-packet path pays both per frame). Frame
 * reassembly, bounce copies, offset adjustment and drop handling run in
 * the shared per-frame body. Multi-descriptor frames in flight across the
 * batch boundary keep their chain state in the queue, exactly as across
 * single-packet calls. [Ticket b2eb2eeba8]
 */
unsigned int ena_netdev_rx_burst(struct uk_netdev *dev,
				 struct uk_netdev_rx_queue *queue,
				 struct uk_netbuf *pkts[], unsigned int n)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct uk_netbuf *nb;
	uint16_t cq_before;
	unsigned int got = 0;

	if (!queue || !queue->ring || !pkts || n == 0)
		return 0;

	if (queue->queue_id == 0)
		ena_netdev_drain_aenq(&edev->adapter);
	ena_netdev_poll_tx_completions_queue(&edev->adapter, queue->queue_id);

	/* Replenish before polling, as the single-packet path does. */
	ena_netdev_rx_refill_helper(queue->ring, queue);

	cq_before = queue->ring->cq_head;
	while (got < n) {
		nb = ena_netdev_rx_body(queue, 0);
		if (!nb)
			break;
		pkts[got++] = nb;
	}

	/* Publish the consumed completions once for the whole batch,
	 * including dropped or partial multi-descriptor frames.
	 * [Ticket 682da5b6c6] */
	if (queue->ring->cq_head != cq_before)
		ena_rx_cq_doorbell(queue->ring);

	/* Replenish what the batch consumed: one submission doorbell. */
	ena_netdev_rx_refill_helper(queue->ring, queue);
	return got;
}

/* Per-frame submit body shared by the single-packet and the burst path, so
 * the two can never drift apart on validation, bounce handling, GSO
 * classification or the completion bookkeeping. kick=1 rings the SQ
 * doorbell for this frame (single-packet path, unchanged behavior); kick=0
 * only publishes the descriptors and leaves the doorbell to the caller.
 * [Ticket b2eb2eeba8] */
static int ena_netdev_tx_body(struct uk_netdev_tx_queue *queue,
			      struct uk_netbuf *pkt, int kick)
{
	struct ena_tx_pkt tx_pkt;
	struct ena_ring *ring;
	uint16_t req_id = 0;
	uint64_t phys;
	bool used_bounce = false;
	uint16_t slot = 0;
	int ret;

	if (!queue || !queue->ring || !pkt)
		return -EINVAL;

	ring = queue->ring;

	/* TX submits one buffer. Reject a chained GSO frame before it
	 * takes a bounce slot: the stack waits for the device to
	 * segment the whole frame, and the TX path sends only the head
	 * buffer. [Ticket ac1f94c400] */
	if ((pkt->flags & UK_NETBUF_F_GSO_TCPV4) && pkt->next) {
		ring->tx_dropped++;
		return -EINVAL;
	}

	/* Check for bounce stall if pool is exhausted */
	if (queue->bounce_free_count == 0 && queue->nb_desc > 0) {
		if (queue->bounce_wait_polls >= ENA_TX_BOUNCE_STALL_LIMIT) {
			/* The pool is full because completions are slow, not
			 * lost. Do NOT force-release a request: that frees a
			 * req_id whose completion is still outstanding, the ID
			 * gets reused, and the late completion then frees the
			 * wrong netbuf (a double free that corrupts the heap).
			 * Apply backpressure instead; reclaim_tx_bounce frees
			 * slots as real completions arrive. [Ticket a9c6945c21]
			 */
			ena_err("tx q%u: bounce pool full after %u polls; "
				"backpressure",
				queue->queue_id,
				(unsigned)queue->bounce_wait_polls);
		} else {
			queue->bounce_wait_polls++;
		}
	}

	phys = ena_netbuf_phys_addr(pkt->data);
	if (phys < ENA_DMA_LOW_MEM_LIMIT) {
		if (queue->bounce_free_count == 0) {
			ring->tx_dropped++;
			return -EBUSY;
		}

		if (pkt->len > ENA_TX_BOUNCE_SIZE) {
			ring->tx_dropped++;
			return -EINVAL;
		}

		slot = queue->bounce_free_ids[queue->bounce_free_head];
		queue->bounce_free_head =
		    (uint16_t)((queue->bounce_free_head + 1) &
			       (queue->nb_desc - 1));
		queue->bounce_free_count--;
		queue->bounce_in_use =
		    (queue->bounce_free_count < queue->nb_desc);

		void *slot_virt = (uint8_t *)queue->bounce_buf +
				  ((size_t)slot * ENA_TX_BOUNCE_SIZE);
		phys =
		    queue->bounce_phys + ((uint64_t)slot * ENA_TX_BOUNCE_SIZE);
		memcpy(slot_virt, pkt->data, pkt->len);
		used_bounce = true;
	}

	memset(&tx_pkt, 0, sizeof(tx_pkt));
	tx_pkt.netbuf = pkt;
	tx_pkt.len = (uint32_t)pkt->len;
	tx_pkt.phys_addr = phys;
	ena_netdev_classify_tx_pkt(pkt, &tx_pkt,
				   (queue->adapter->offload_tx_caps &
				    ENA_ADMIN_OFFLOAD_TX_TSO_IPV4) != 0);

	if ((pkt->flags & UK_NETBUF_F_GSO_TCPV4) && !tx_pkt.tso_en) {
		/* The classifier could not describe this GSO frame.
		 * Sending it plain would put one oversized frame on the
		 * wire. Drop it through the error path below.
		 * [Ticket ac1f94c400] */
		ret = -EINVAL;
	} else {
		ret = ena_netdev_tx_xmit_one(
		    ring, &tx_pkt,
		    used_bounce
			? (const void *)((uint8_t *)queue->bounce_buf +
					 ((size_t)slot * ENA_TX_BOUNCE_SIZE))
			: (const void *)pkt->data,
		    &req_id, kick);
	}
	if (ret == 0) {
		if (used_bounce) {
			queue->bounce_map[req_id] = (int16_t)slot;
			queue->bounce_req_id = req_id;
			queue->bounce_wait_polls = 0;
			queue->bounce_in_use =
			    (queue->bounce_free_count < queue->nb_desc);
		}
		return UK_NETDEV_STATUS_SUCCESS;
	} else {
		ring->tx_dropped++;
		if (used_bounce) {
			queue->bounce_free_ids[queue->bounce_free_tail] = slot;
			queue->bounce_free_tail =
			    (uint16_t)((queue->bounce_free_tail + 1) &
				       (queue->nb_desc - 1));
			queue->bounce_free_count++;
			queue->bounce_in_use =
			    (queue->bounce_free_count < queue->nb_desc);
		}
	}

	return ret;
}

/*
 * Single-packet transmit. Reap completions, then submit one frame with its
 * own doorbell. [Ticket 292e049bf4]
 */
int ena_netdev_tx_one(struct uk_netdev *dev __attribute__((unused)),
		      struct uk_netdev_tx_queue *queue, struct uk_netbuf *pkt)
{
	struct ena_ring *ring;

	if (!queue || !queue->ring)
		return -EINVAL;
	ring = queue->ring;

	/* Reap completions. Each completion reclaims its own bounce slot
	 * through ring->tx_complete_cb, so no map scan runs here.
	 * [Ticket 292e049bf4] */
	ena_tx_poll_completions(ring, 32, NULL);

	return ena_netdev_tx_body(queue, pkt, 1);
}

/*
 * Native burst transmit: reap completions once, publish every frame of the
 * batch into the submission queue, then ring the SQ doorbell once for the
 * whole batch. On real ENA hardware the doorbell is a posted MMIO write to
 * the device, so one write per batch instead of one per frame removes that
 * cost from every frame but the last. The per-frame work (reap aside) is
 * byte-for-byte the single-packet body, so semantics cannot drift.
 * Stop rule per the burst API contract: the accepted prefix is owned by
 * the driver; on a full ring, an exhausted bounce pool or a rejected frame
 * the loop stops and the remaining tail stays with the caller.
 * [Ticket b2eb2eeba8]
 */
unsigned int ena_netdev_tx_burst(struct uk_netdev *dev __attribute__((unused)),
				 struct uk_netdev_tx_queue *queue,
				 struct uk_netbuf *pkts[], unsigned int n)
{
	struct ena_ring *ring;
	unsigned int i;
	int st;

	if (!queue || !queue->ring || !pkts || n == 0)
		return 0;
	ring = queue->ring;

	ena_tx_poll_completions(ring, 32, NULL);

	for (i = 0; i < n; ++i) {
		st = ena_netdev_tx_body(queue, pkts[i], 0);
		if (st < 0 || !(st & UK_NETDEV_STATUS_SUCCESS))
			break;
	}
	/* LLQ rings ring the TX doorbell inside ena_llq_tx_push().
	 * Ring once at batch end only for standard host-memory rings.
	 * [Ticket 682da5b6c6] */
	if (i > 0 && !ring->is_llq)
		ena_tx_doorbell(ring);
	return i;
}

/*
 * Tear down all driver-owned resources of the device: the hardware
 * queues (SQ and CQ of every ring, LLQ included), the bounce buffers,
 * the software rings, the MSI-X vector table, and the admin queues.
 * Each step is a no-op for a resource that was not allocated, so the
 * sequence is safe after a failed setup and safe to call twice.
 */
void ena_netdev_teardown(struct ena_uk_device *edev)
{
	struct ena_adapter *adapter;
	uint16_t q;

	if (!edev)
		return;

	adapter = &edev->adapter;

	/* The uknetdev API has no stop op. The stop operation drains
	 * the TX queues and destroys the hardware queues before the
	 * rings are released. */
	ena_netdev_stop(&edev->netdev);

	for (q = 0; q < ENA_NETDEV_MAX_QUEUES; q++) {
		ena_netdev_free_rxq_bounce(&edev->rx_queues[q]);
		ena_netdev_free_txq_bounce(&edev->tx_queues[q]);
	}

	ena_netdev_cleanup_adapter_rings(adapter);

	ena_intr_msix_fini(adapter);

	/* Destroy the AQ, ACQ and AENQ and release the host info
	 * buffer. Safe to call twice. */
	ena_admin_fini(adapter);
}

void ena_netdev_free(struct uk_netdev *netdev)
{
	if (!netdev)
		return;

	/* The netdev struct is embedded in the ENA device struct owned
	 * by the PCI layer, so the struct itself is not freed here.
	 * The teardown stops the hardware and releases every
	 * driver-owned resource of the device. */
	ena_netdev_teardown(to_enadevice(netdev));
}

static inline int ena_rx_ring_has_pending(const struct ena_ring *ring)
{
	const struct ena_eth_io_rx_cdesc_base *cdesc_ring;
	const struct ena_eth_io_rx_cdesc_base *cdesc;
	uint32_t status_val;
	uint8_t phase;

	if (!ring || !ring->hw_valid || !ring->cq_virt || ring->cq_depth == 0)
		return 0;
	cdesc_ring = (const struct ena_eth_io_rx_cdesc_base *)ring->cq_virt;
	cdesc = &cdesc_ring[ring->cq_head & (ring->cq_depth - 1)];
	status_val =
	    ena_le32_to_cpu(*(volatile const uint32_t *)&cdesc->status);
	phase = (uint8_t)((status_val & ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK) >>
			  ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT);
	return (phase == ring->cq_phase) ? 1 : 0;
}

static int ena_netdev_rxq_intr_enable(struct uk_netdev *dev,
				      struct uk_netdev_rx_queue *queue)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;
	uint16_t qid;
	uint32_t vec_id;

	if (!queue || !adapter->irq_vectors)
		return -ENOTSUP;
#if !defined(CONFIG_LIBENA_MSIX)
	return -ENOTSUP;
#endif
	qid = queue->queue_id;
	vec_id = (uint32_t)qid + 1u;
	if (vec_id >= adapter->num_irq_vectors)
		return -EINVAL;

	adapter->irq_vectors[vec_id].napi_mode = true;
	if (ena_rx_ring_has_pending(queue->ring)) {
		adapter->irq_vectors[vec_id].masked = true;
		return 1;
	}

	ena_intr_unmask_rx_queue(adapter, qid);
	ena_mb();

	if (ena_rx_ring_has_pending(queue->ring)) {
		adapter->irq_vectors[vec_id].masked = true;
		return 1;
	}
	return 0;
}

static int ena_netdev_rxq_intr_disable(struct uk_netdev *dev,
				       struct uk_netdev_rx_queue *queue)
{
	struct ena_uk_device *edev = to_enadevice(dev);
	struct ena_adapter *adapter = &edev->adapter;
	uint32_t vec_id;

	if (!queue || !adapter->irq_vectors)
		return -ENOTSUP;
#if !defined(CONFIG_LIBENA_MSIX)
	return -ENOTSUP;
#endif
	vec_id = (uint32_t)queue->queue_id + 1u;
	if (vec_id >= adapter->num_irq_vectors)
		return -EINVAL;

	adapter->irq_vectors[vec_id].napi_mode = true;
	adapter->irq_vectors[vec_id].masked = true;
	return 0;
}

void ena_netdev_notify_rx_event(struct ena_adapter *adapter, uint16_t qid)
{
	struct ena_uk_device *edev =
	    __containerof(adapter, struct ena_uk_device, adapter);
	if (edev->netdev._data && qid < CONFIG_LIBUKNETDEV_MAXNBQUEUES)
		uk_netdev_drv_rx_event(&edev->netdev, qid);
}

const struct uk_netdev_ops ena_ops = {
    .rxq_intr_enable = ena_netdev_rxq_intr_enable,
    .rxq_intr_disable = ena_netdev_rxq_intr_disable,
    .info_get = ena_netdev_info_get,
    .rxq_info_get = ena_netdev_rxq_info_get,
    .txq_info_get = ena_netdev_txq_info_get,
    .promiscuous_get = ena_netdev_promisc_get,
    .hwaddr_get = ena_netdev_mac_get,
    .mtu_get = ena_netdev_mtu_get,
    .configure = ena_netdev_configure,
    .rxq_configure = ena_netdev_rxq_configure,
    .txq_configure = ena_netdev_txq_configure,
    .start = ena_netdev_start,
#if ENA_UK_HAS_STOP
    .stop = ena_netdev_stop,
#endif
#if ENA_UK_HAS_LINK_STATE_GET
    .link_state_get = ena_netdev_link_state_get,
#endif
};

#else /* !__Unikraft__ (Standalone Test Suite) */

static int ena_netdev_info_get(struct uk_netdev *dev,
			       struct uk_netdev_info *info)
{
	if (!dev || !info || !dev->adapter)
		return -EINVAL;

	info->max_rx_queues = dev->adapter->max_rx_queues;
	info->max_tx_queues = dev->adapter->max_tx_queues;
	info->max_mtu = dev->adapter->max_mtu;
	info->min_mtu = ENA_MIN_MTU_LEN;
	info->mtu = dev->adapter->mtu;
	memcpy(info->hwaddr, dev->adapter->mac_addr, UK_NETDEV_MAC_ADDR_LEN);
	/* Advertise TSO4 only when the device advertises tso_ipv4.
	 * The c6i device answers tx_caps 0x00000003: no TSO reported
	 * to this driver. [Ticket b18e3ff663] */
	info->features = UK_NETDEV_F_PARTIAL_CSUM | UK_NETDEV_F_LRO;
	if ((dev->adapter->offload_tx_caps & ENA_ADMIN_OFFLOAD_TX_TSO_IPV4) &&
	    !dev->adapter->llq_info.enabled)
		info->features |= UK_NETDEV_F_TSO4;

	return 0;
}

static int ena_netdev_configure(struct uk_netdev *dev,
				const struct uk_netdev_conf *conf)
{
	if (!dev || !conf || !dev->adapter)
		return -EINVAL;

	if (dev->state == UK_NETDEV_RUNNING)
		return -EBUSY;

	if (conf->nb_rx_queues == 0 ||
	    conf->nb_rx_queues > dev->adapter->max_rx_queues ||
	    conf->nb_rx_queues > ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (conf->nb_tx_queues == 0 ||
	    conf->nb_tx_queues > dev->adapter->max_tx_queues ||
	    conf->nb_tx_queues > ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	int ret = ena_netdev_alloc_ring_arrays(dev->adapter, conf->nb_rx_queues,
					       conf->nb_tx_queues);
	if (ret)
		return ret;

	/* Release stale bounce state and ring pointers from prior configure().
	 * [Ticket 809f3f30c2] */
	for (uint16_t q = 0; q < ENA_NETDEV_MAX_QUEUES; q++) {
		ena_netdev_free_rxq_bounce(&dev->rx_queues[q]);
		ena_netdev_free_txq_bounce(&dev->tx_queues[q]);
		dev->rx_queues[q].ring = NULL;
		dev->tx_queues[q].ring = NULL;
	}

	dev->nb_rx_queues = conf->nb_rx_queues;
	dev->nb_tx_queues = conf->nb_tx_queues;
	dev->state = UK_NETDEV_CONFIGURED;

	return 0;
}

static int ena_netdev_rxq_configure(struct uk_netdev *dev, uint16_t queue_id,
				    uint16_t nb_desc,
				    const struct uk_netdev_rxqueue_conf *conf)
{
	struct ena_ring *ring = NULL;
	uint16_t i;
	int ret;

	if (!dev || !dev->adapter || queue_id >= dev->nb_rx_queues ||
	    queue_id >= ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (dev->state == UK_NETDEV_RUNNING)
		return -EBUSY;

	nb_desc = ena_netdev_clamp_desc_count(nb_desc,
					      dev->adapter->max_rx_ring_size);

	if (dev->adapter->rx_rings && dev->adapter->rx_rings[queue_id]) {
		ena_ring_free(dev->adapter->rx_rings[queue_id]);
		dev->adapter->rx_rings[queue_id] = NULL;
	}
	ena_netdev_free_rxq_bounce(&dev->rx_queues[queue_id]);

	ret = ena_ring_alloc(dev->adapter, queue_id, ENA_RING_TYPE_RX, nb_desc,
			     nb_desc, &ring);
	if (ret)
		return ret;

	if (dev->adapter->rx_rings)
		dev->adapter->rx_rings[queue_id] = ring;

	dev->rx_queues[queue_id].ring = ring;
	dev->rx_queues[queue_id].queue_id = queue_id;
	dev->rx_queues[queue_id].adapter = dev->adapter;
	dev->rx_queues[queue_id].allocator = conf ? conf->allocator : NULL;
	dev->rx_queues[queue_id].alloc_rxpkts =
	    conf ? conf->alloc_rxpkts : NULL;
	dev->rx_queues[queue_id].alloc_rxpkts_argp =
	    conf ? conf->alloc_rxpkts_argp : NULL;
	dev->rx_queues[queue_id].nb_desc = nb_desc;

	ring->drop_netbuf_cb = ena_netdev_rxq_drop_netbuf;
	ring->drop_netbuf_arg = &dev->rx_queues[queue_id];
	ring->refill_netbuf = ena_netbuf_alloc_helper;
	ring->refill_arg = &dev->rx_queues[queue_id];

	/* Allocate per-slot bounce buffers for low memory descriptors */
	dev->rx_queues[queue_id].bounce_buf =
	    ena_dma_alloc((size_t)nb_desc * ENA_RX_BUF_SIZE,
			  &dev->rx_queues[queue_id].bounce_phys);
	if (!dev->rx_queues[queue_id].bounce_buf) {
		ena_ring_free(ring);
		if (dev->adapter->rx_rings)
			dev->adapter->rx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	dev->rx_queues[queue_id].bounce_free_ids =
	    calloc(nb_desc, sizeof(uint16_t));
	if (!dev->rx_queues[queue_id].bounce_free_ids) {
		ena_netdev_free_rxq_bounce(&dev->rx_queues[queue_id]);
		ena_ring_free(ring);
		if (dev->adapter->rx_rings)
			dev->adapter->rx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	dev->rx_queues[queue_id].bounce_map = malloc(nb_desc * sizeof(int16_t));
	if (!dev->rx_queues[queue_id].bounce_map) {
		ena_netdev_free_rxq_bounce(&dev->rx_queues[queue_id]);
		ena_ring_free(ring);
		if (dev->adapter->rx_rings)
			dev->adapter->rx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	for (i = 0; i < nb_desc; i++) {
		dev->rx_queues[queue_id].bounce_free_ids[i] = i;
		dev->rx_queues[queue_id].bounce_map[i] = -1;
	}
	dev->rx_queues[queue_id].bounce_free_head = 0;
	dev->rx_queues[queue_id].bounce_free_tail = 0;
	dev->rx_queues[queue_id].bounce_free_count = nb_desc;
	dev->rx_queues[queue_id].pending_slot = -1;

	return 0;
}

static int ena_netdev_txq_configure(struct uk_netdev *dev, uint16_t queue_id,
				    uint16_t nb_desc,
				    const struct uk_netdev_txqueue_conf *conf)
{
	struct ena_ring *ring = NULL;
	int ret;

	(void)conf;

	if (!dev || !dev->adapter || queue_id >= dev->nb_tx_queues ||
	    queue_id >= ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (dev->state == UK_NETDEV_RUNNING)
		return -EBUSY;

	nb_desc = ena_netdev_clamp_desc_count(nb_desc,
					      dev->adapter->max_tx_ring_size);

	if (dev->adapter->tx_rings && dev->adapter->tx_rings[queue_id]) {
		ena_ring_free(dev->adapter->tx_rings[queue_id]);
		dev->adapter->tx_rings[queue_id] = NULL;
	}
	ena_netdev_free_txq_bounce(&dev->tx_queues[queue_id]);

	ret = ena_ring_alloc(dev->adapter, queue_id, ENA_RING_TYPE_TX, nb_desc,
			     nb_desc, &ring);
	if (ret)
		return ret;

	if (dev->adapter->tx_rings)
		dev->adapter->tx_rings[queue_id] = ring;

	uint16_t i;

	dev->tx_queues[queue_id].ring = ring;
	dev->tx_queues[queue_id].queue_id = queue_id;
	dev->tx_queues[queue_id].adapter = dev->adapter;
	dev->tx_queues[queue_id].bounce_in_use = false;
	dev->tx_queues[queue_id].bounce_req_id = 0;
	dev->tx_queues[queue_id].bounce_wait_polls = 0;
	dev->tx_queues[queue_id].nb_desc = nb_desc;

	/* Reclaim each TX bounce slot at its completion instead of scanning
	 * the whole map on every send. [Ticket 292e049bf4] */
	ring->tx_complete_cb = ena_netdev_txq_reclaim_slot;
	ring->tx_complete_arg = &dev->tx_queues[queue_id];

	dev->tx_queues[queue_id].bounce_buf =
	    ena_dma_alloc((size_t)nb_desc * ENA_TX_BOUNCE_SIZE,
			  &dev->tx_queues[queue_id].bounce_phys);
	if (!dev->tx_queues[queue_id].bounce_buf) {
		ena_ring_free(ring);
		if (dev->adapter->tx_rings)
			dev->adapter->tx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	dev->tx_queues[queue_id].bounce_free_ids =
	    calloc(nb_desc, sizeof(uint16_t));
	if (!dev->tx_queues[queue_id].bounce_free_ids) {
		ena_netdev_free_txq_bounce(&dev->tx_queues[queue_id]);
		ena_ring_free(ring);
		if (dev->adapter->tx_rings)
			dev->adapter->tx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	dev->tx_queues[queue_id].bounce_map = malloc(nb_desc * sizeof(int16_t));
	if (!dev->tx_queues[queue_id].bounce_map) {
		ena_netdev_free_txq_bounce(&dev->tx_queues[queue_id]);
		ena_ring_free(ring);
		if (dev->adapter->tx_rings)
			dev->adapter->tx_rings[queue_id] = NULL;
		return -ENOMEM;
	}

	for (i = 0; i < nb_desc; i++) {
		dev->tx_queues[queue_id].bounce_free_ids[i] = i;
		dev->tx_queues[queue_id].bounce_map[i] = -1;
	}
	dev->tx_queues[queue_id].bounce_free_head = 0;
	dev->tx_queues[queue_id].bounce_free_tail = 0;
	dev->tx_queues[queue_id].bounce_free_count = nb_desc;

	return 0;
}

static int ena_netdev_start(struct uk_netdev *dev)
{
	int ret;

	if (!dev || !dev->adapter)
		return -EINVAL;

	if (dev->state != UK_NETDEV_CONFIGURED &&
	    dev->state != UK_NETDEV_STOPPED)
		return -EINVAL;

	ret = ena_netdev_start_rings_hw(dev->adapter, dev->nb_rx_queues,
					dev->nb_tx_queues);
	if (ret)
		return ret;

	if (dev->nb_rx_queues > 1) {
		ret = ena_rss_configure(dev->adapter, dev->nb_rx_queues);
		if (ret) {
			ena_err("netdev start: RSS configuration failed (%d)",
				ret);
			return ret;
		}
	}

	dev->adapter->link_up = true;
	dev->state = UK_NETDEV_RUNNING;
	return 0;
}

static int ena_netdev_stop(struct uk_netdev *dev)
{
	int ret;

	if (!dev || !dev->adapter)
		return -EINVAL;

	if (dev->state != UK_NETDEV_RUNNING)
		return -EINVAL;

	ena_netdev_clear_rx_chains(dev->rx_queues, ENA_NETDEV_MAX_QUEUES);

	ret = ena_netdev_stop_rings_hw(dev->adapter, dev->nb_rx_queues,
				       dev->nb_tx_queues);
	if (ret)
		return ret;

	dev->adapter->link_up = false;
	dev->state = UK_NETDEV_STOPPED;
	return 0;
}

static int ena_netdev_rxq_recv_body(struct uk_netdev_rx_queue *rxq,
				    struct uk_netbuf **pkt, int inline_kicks)
{
	struct ena_rx_pkt rx_pkt;
	struct ena_ring *ring = rxq->ring;
	int ret;

	while (1) {
		unsigned int dropped_count = 0;

		ret =
		    inline_kicks
			? ena_rx_poll(ring, &rx_pkt, 1, &dropped_count)
			: ena_rx_poll_nokick(ring, &rx_pkt, 1, &dropped_count);
		if (dropped_count > 0) {
			/* The ring layer dropped a completion, so this
			 * poll never saw that fragment. A chain that
			 * waits for it is incomplete: free it and clear
			 * the pointers. [Ticket 664f7a0ec4] */
			ena_netdev_rxq_drop_chain(rxq);
		}
		if (ret <= 0) {
			if (inline_kicks && ring->free_req_count > 0 &&
			    rxq->alloc_rxpkts) {
				unsigned int refilled = 0;
				int ref_ret = ena_rx_refill(
				    ring, ring->free_req_count,
				    ena_netbuf_alloc_helper, rxq, &refilled);
				if (ref_ret < 0 ||
				    (ring->free_req_count > 0 && refilled == 0))
					ring->rx_refill_err++;
			}
			return ret;
		}

		if (!rx_pkt.netbuf) {
			if (inline_kicks && ring->free_req_count > 0 &&
			    rxq->alloc_rxpkts)
				ena_rx_refill(ring, ring->free_req_count,
					      ena_netbuf_alloc_helper, rxq,
					      NULL);
			return 0;
		}

		struct uk_netbuf *nb = (struct uk_netbuf *)rx_pkt.netbuf;
		int16_t slot = (rxq->bounce_map && rx_pkt.req_id < rxq->nb_desc)
				   ? rxq->bounce_map[rx_pkt.req_id]
				   : -1;
		bool dropped = false;

		nb->len = rx_pkt.len;
		nb->hash = rx_pkt.hash;
		nb->l3_csum_err = rx_pkt.l3_csum_err;
		nb->l4_csum_err = rx_pkt.l4_csum_err;
		nb->l4_csum_checked = rx_pkt.l4_csum_checked;
		nb->next = NULL;

		if (!rx_pkt.l3_csum_err && !rx_pkt.l4_csum_err &&
		    rx_pkt.l4_csum_checked)
			nb->flags |= UK_NETBUF_F_DATA_VALID;

		if (slot >= 0) {
			rxq->bounce_map[rx_pkt.req_id] = -1;
			if (rxq->bounce_buf && (uint16_t)slot < rxq->nb_desc &&
			    nb->data) {
				void *slot_virt =
				    (char *)rxq->bounce_buf +
				    ((size_t)slot * ENA_RX_BUF_SIZE);

				/* Drop the packet if it does not fit the
				 * application buffer, or if the offset and
				 * length reach past the slot */
				if (rx_pkt.len <= nb->buflen &&
				    (uint32_t)rx_pkt.offset + rx_pkt.len <=
					ENA_RX_BUF_SIZE)
					memcpy(nb->data,
					       (char *)slot_virt +
						   rx_pkt.offset,
					       rx_pkt.len);
				else
					dropped = true;
			}

			if (rxq->bounce_free_ids && rxq->nb_desc > 0) {
				rxq->bounce_free_ids[rxq->bounce_free_tail] =
				    (uint16_t)slot;
				rxq->bounce_free_tail =
				    (uint16_t)((rxq->bounce_free_tail + 1) &
					       (rxq->nb_desc - 1));
				rxq->bounce_free_count++;
			}
		} else if (rx_pkt.offset && nb->data) {
			/* The device wrote the packet data at an offset
			 * inside the buffer. Move the data pointer to the
			 * start of the packet data. [Ticket bd0a825551] */
			if ((uint32_t)rx_pkt.offset + rx_pkt.len <= nb->buflen)
				nb->data = (char *)nb->data + rx_pkt.offset;
			else
				dropped = true;
		}

		if (dropped) {
			ring->rx_dropped++;
			ena_netdev_rxq_drop_netbuf(rxq, nb);
			/* A drop ends the frame. Free the fragments that
			 * are already chained and clear the chain. */
			ena_netdev_rxq_drop_chain(rxq);
			if (inline_kicks && ring->free_req_count > 0 &&
			    rxq->alloc_rxpkts) {
				unsigned int refilled = 0;
				int ref_ret = ena_rx_refill(
				    ring, ring->free_req_count,
				    ena_netbuf_alloc_helper, rxq, &refilled);
				if (ref_ret < 0 ||
				    (ring->free_req_count > 0 && refilled == 0))
					ring->rx_refill_err++;
			}
			return 0;
		}

		if (inline_kicks && ring->free_req_count > 0 &&
		    rxq->alloc_rxpkts) {
			unsigned int refilled = 0;
			int ref_ret = ena_rx_refill(ring, ring->free_req_count,
						    ena_netbuf_alloc_helper,
						    rxq, &refilled);
			if (ref_ret < 0 ||
			    (ring->free_req_count > 0 && refilled == 0))
				ring->rx_refill_err++;
		}

#if CONFIG_LIBUKALLOCBBUDDY_FREELIST_SANITY
		ena_rx_check_canary(nb, rxq->queue_id);
#endif

		/* Packet reassembly: handle both single-descriptor and
		 * multi-descriptor (LRO/jumbo) chains */
		if (!rxq->chain_head) {
			if (rx_pkt.first && !rx_pkt.last) {
				/* Start of multi-descriptor frame */
				rxq->chain_head = nb;
				rxq->chain_tail = nb;
				continue;
			}
			/* Complete single-descriptor frame */
			*pkt = nb;
			return ena_netdev_rx_status(ring);
		} else {
			/* Continuation of multi-descriptor frame */
			rxq->chain_tail->next = nb;
			rxq->chain_tail = nb;
			if (rx_pkt.last) {
				*pkt = rxq->chain_head;
				rxq->chain_head = NULL;
				rxq->chain_tail = NULL;
				return ena_netdev_rx_status(ring);
			}
			continue;
		}
	}
}

static int ena_netdev_rxq_recv(struct uk_netdev *dev, uint16_t queue_id,
			       struct uk_netbuf **pkt)
{
	struct ena_ring *ring;
	struct uk_netdev_rx_queue *rxq;

	if (!dev || !pkt || !dev->adapter)
		return -EINVAL;

	if (dev->state != UK_NETDEV_RUNNING)
		return -EAGAIN;

	/* Drain asynchronous events on every poll iteration. */
	if (queue_id == 0)
		ena_netdev_drain_aenq(dev->adapter);

	if (queue_id >= dev->nb_rx_queues || queue_id >= ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (!dev->adapter->rx_rings || !dev->adapter->rx_rings[queue_id])
		return -EINVAL;

	ring = dev->adapter->rx_rings[queue_id];
	rxq = &dev->rx_queues[queue_id];

	/* Replenish depleted descriptors before polling if allocator is
	 * available. */
	if (ring->free_req_count > 0 && rxq->alloc_rxpkts) {
		unsigned int refilled = 0;
		int ref_ret =
		    ena_rx_refill(ring, ring->free_req_count,
				  ena_netbuf_alloc_helper, rxq, &refilled);
		if (ref_ret < 0 || (ring->free_req_count > 0 && refilled == 0))
			ring->rx_refill_err++;
	}

	return ena_netdev_rxq_recv_body(rxq, pkt, 1);
}

unsigned int ena_netdev_rxq_recv_burst(struct uk_netdev *dev, uint16_t queue_id,
				       struct uk_netbuf *pkts[], unsigned int n)
{
	struct ena_ring *ring;
	struct uk_netdev_rx_queue *rxq;
	uint16_t cq_before;
	unsigned int got = 0;

	if (!dev || !pkts || n == 0 || !dev->adapter)
		return 0;

	if (dev->state != UK_NETDEV_RUNNING)
		return 0;

	if (queue_id == 0)
		ena_netdev_drain_aenq(dev->adapter);

	if (queue_id >= dev->nb_rx_queues || queue_id >= ENA_NETDEV_MAX_QUEUES)
		return 0;

	if (!dev->adapter->rx_rings || !dev->adapter->rx_rings[queue_id])
		return 0;

	ring = dev->adapter->rx_rings[queue_id];
	rxq = &dev->rx_queues[queue_id];

	if (ring->free_req_count > 0 && rxq->alloc_rxpkts) {
		unsigned int refilled = 0;
		int ref_ret =
		    ena_rx_refill(ring, ring->free_req_count,
				  ena_netbuf_alloc_helper, rxq, &refilled);
		if (ref_ret < 0 || (ring->free_req_count > 0 && refilled == 0))
			ring->rx_refill_err++;
	}

	cq_before = ring->cq_head;
	while (got < n) {
		struct uk_netbuf *nb = NULL;
		int ret = ena_netdev_rxq_recv_body(rxq, &nb, 0);

		if (ret <= 0 || !nb)
			break;
		pkts[got++] = nb;
	}

	/* Publish the consumed completions once for the whole batch,
	 * including dropped or partial multi-descriptor frames.
	 * [Ticket 682da5b6c6] */
	if (ring->cq_head != cq_before)
		ena_rx_cq_doorbell(ring);

	if (ring->free_req_count > 0 && rxq->alloc_rxpkts) {
		unsigned int refilled = 0;
		int ref_ret =
		    ena_rx_refill(ring, ring->free_req_count,
				  ena_netbuf_alloc_helper, rxq, &refilled);
		if (ref_ret < 0 || (ring->free_req_count > 0 && refilled == 0))
			ring->rx_refill_err++;
	}

	return got;
}

static int ena_netdev_txq_xmit_body(struct uk_netdev *dev,
				    struct uk_netdev_tx_queue *txq,
				    struct uk_netbuf *pkt, int kick)
{
	struct ena_tx_pkt tx_pkt;
	struct ena_ring *ring = txq->ring;
	uint16_t req_id = 0;
	uint64_t phys;
	bool used_bounce = false;
	uint16_t slot = 0;
	int ret;

	if (!pkt)
		return -EINVAL;

	if ((pkt->flags & UK_NETBUF_F_GSO_TCPV4) && pkt->next) {
		/* TX submits one buffer. A chained GSO frame must not
		 * take a bounce slot. [Ticket ac1f94c400] */
		ring->tx_dropped++;
		return -EINVAL;
	}

	/* Check for bounce stall if pool is exhausted */
	if (txq->bounce_free_count == 0 && txq->nb_desc > 0) {
		if (txq->bounce_wait_polls >= ENA_TX_BOUNCE_STALL_LIMIT) {
			/* Pool full because completions are slow, not lost.
			 * Do not force-release: that reuses a req_id whose
			 * completion is outstanding and corrupts the heap.
			 * Backpressure instead. [Ticket a9c6945c21] */
			ena_err("tx q%u: bounce pool full after %u polls; "
				"backpressure",
				txq->queue_id,
				(unsigned)txq->bounce_wait_polls);
		} else {
			txq->bounce_wait_polls++;
		}
	}

	phys =
	    pkt->phys_addr ? pkt->phys_addr : ena_netbuf_phys_addr(pkt->data);
	if (phys < ENA_DMA_LOW_MEM_LIMIT) {
		if (txq->bounce_free_count == 0) {
			ring->tx_dropped++;
			return -EBUSY;
		}

		if (pkt->len > ENA_TX_BOUNCE_SIZE) {
			ring->tx_dropped++;
			return -EINVAL;
		}

		slot = txq->bounce_free_ids[txq->bounce_free_head];
		txq->bounce_free_head = (uint16_t)((txq->bounce_free_head + 1) &
						   (txq->nb_desc - 1));
		txq->bounce_free_count--;
		txq->bounce_in_use = (txq->bounce_free_count < txq->nb_desc);

		void *slot_virt = (uint8_t *)txq->bounce_buf +
				  ((size_t)slot * ENA_TX_BOUNCE_SIZE);
		phys = txq->bounce_phys + ((uint64_t)slot * ENA_TX_BOUNCE_SIZE);
		if (pkt->data)
			memcpy(slot_virt, pkt->data, pkt->len);
		used_bounce = true;
	}

	memset(&tx_pkt, 0, sizeof(tx_pkt));
	tx_pkt.netbuf = pkt;
	tx_pkt.phys_addr = phys;
	tx_pkt.len = (uint32_t)pkt->len;
	ena_netdev_classify_tx_pkt(pkt, &tx_pkt,
				   (dev->adapter->offload_tx_caps &
				    ENA_ADMIN_OFFLOAD_TX_TSO_IPV4) != 0);

	if ((pkt->flags & UK_NETBUF_F_GSO_TCPV4) && !tx_pkt.tso_en) {
		/* The classifier could not describe this GSO frame.
		 * Drop it through the error path below.
		 * [Ticket ac1f94c400] */
		ret = -EINVAL;
	} else {
		ret = ena_netdev_tx_xmit_one(
		    ring, &tx_pkt,
		    used_bounce
			? (const void *)((uint8_t *)txq->bounce_buf +
					 ((size_t)slot * ENA_TX_BOUNCE_SIZE))
			: (const void *)pkt->data,
		    &req_id, kick);
	}
	if (ret == 0) {
		if (used_bounce) {
			txq->bounce_map[req_id] = (int16_t)slot;
			txq->bounce_req_id = req_id;
			txq->bounce_wait_polls = 0;
			txq->bounce_in_use =
			    (txq->bounce_free_count < txq->nb_desc);
		}
	} else {
		ring->tx_dropped++;
		if (used_bounce) {
			txq->bounce_free_ids[txq->bounce_free_tail] = slot;
			txq->bounce_free_tail =
			    (uint16_t)((txq->bounce_free_tail + 1) &
				       (txq->nb_desc - 1));
			txq->bounce_free_count++;
			txq->bounce_in_use =
			    (txq->bounce_free_count < txq->nb_desc);
		}
	}

	return ret;
}

static int ena_netdev_txq_xmit(struct uk_netdev *dev, uint16_t queue_id,
			       struct uk_netbuf *pkt)
{
	struct ena_ring *ring;
	struct uk_netdev_tx_queue *txq;

	if (!dev || !pkt || !dev->adapter)
		return -EINVAL;

	if (dev->state != UK_NETDEV_RUNNING)
		return -EAGAIN;

	if (queue_id >= dev->nb_tx_queues || queue_id >= ENA_NETDEV_MAX_QUEUES)
		return -EINVAL;

	if (!dev->adapter->tx_rings || !dev->adapter->tx_rings[queue_id])
		return -EINVAL;

	ring = dev->adapter->tx_rings[queue_id];
	txq = &dev->tx_queues[queue_id];

	/* Poll completions to free up space. Each completion reclaims its
	 * own bounce slot through ring->tx_complete_cb, so no map scan runs
	 * here. [Ticket 292e049bf4] */
	ena_tx_poll_completions(ring, 16, NULL);

	return ena_netdev_txq_xmit_body(dev, txq, pkt, 1);
}

unsigned int ena_netdev_txq_xmit_burst(struct uk_netdev *dev, uint16_t queue_id,
				       struct uk_netbuf *pkts[], unsigned int n)
{
	struct ena_ring *ring;
	struct uk_netdev_tx_queue *txq;
	unsigned int i;

	if (!dev || !pkts || n == 0 || !dev->adapter)
		return 0;

	if (dev->state != UK_NETDEV_RUNNING)
		return 0;

	if (queue_id >= dev->nb_tx_queues || queue_id >= ENA_NETDEV_MAX_QUEUES)
		return 0;

	if (!dev->adapter->tx_rings || !dev->adapter->tx_rings[queue_id])
		return 0;

	ring = dev->adapter->tx_rings[queue_id];
	txq = &dev->tx_queues[queue_id];

	ena_tx_poll_completions(ring, 32, NULL);

	for (i = 0; i < n; i++) {
		int st = ena_netdev_txq_xmit_body(dev, txq, pkts[i], 0);

		if (st < 0)
			break;
	}

	/* LLQ rings ring the TX doorbell inside ena_llq_tx_push().
	 * Ring once at batch end only for standard host-memory rings.
	 * [Ticket 682da5b6c6] */
	if (i > 0 && !ring->is_llq)
		ena_tx_doorbell(ring);

	return i;
}

static const struct uk_netdev_ops ena_ops = {
    .info_get = ena_netdev_info_get,
    .configure = ena_netdev_configure,
    .rxq_configure = ena_netdev_rxq_configure,
    .txq_configure = ena_netdev_txq_configure,
    .dev_start = ena_netdev_start,
    .dev_stop = ena_netdev_stop,
    .rxq_recv = ena_netdev_rxq_recv,
    .txq_xmit = ena_netdev_txq_xmit,
    .link_state_get = ena_netdev_link_state_get,
};

struct uk_netdev *ena_netdev_alloc(struct ena_adapter *adapter)
{
	struct uk_netdev *netdev;

	if (!adapter)
		return NULL;

	netdev = calloc(1, sizeof(*netdev));
	if (!netdev)
		return NULL;

	netdev->adapter = adapter;
	netdev->state = UK_NETDEV_UNCONFIGURED;
	netdev->ops = &ena_ops;

	return netdev;
}

void ena_netdev_free(struct uk_netdev *netdev)
{
	uint16_t q;

	if (!netdev)
		return;

	/* The stop operation drains the TX queues and destroys the
	 * hardware queues. It is a no-op when the device is not
	 * running. */
	ena_netdev_stop(netdev);

	for (q = 0; q < ENA_NETDEV_MAX_QUEUES; q++) {
		ena_netdev_free_rxq_bounce(&netdev->rx_queues[q]);
		ena_netdev_free_txq_bounce(&netdev->tx_queues[q]);
	}

	if (netdev->adapter) {
		ena_netdev_cleanup_adapter_rings(netdev->adapter);

		ena_intr_msix_fini(netdev->adapter);

		/* Destroy the AQ, ACQ and AENQ and release the host
		 * info buffer. Safe to call twice. */
		ena_admin_fini(netdev->adapter);
	}

	free(netdev);
}

int ena_netdev_register(struct uk_netdev *netdev)
{
	if (!netdev || !netdev->adapter)
		return -EINVAL;

	netdev->ops = &ena_ops;
	return 0;
}

bool ena_netdev_link_get(struct uk_netdev *dev)
{
	if (!dev || !dev->adapter)
		return false;

	return dev->adapter->link_up;
}

int ena_netdev_link_state_get(struct uk_netdev *dev)
{
	if (!dev)
		return 0;

	return ena_netdev_link_get(dev) ? 1 : 0;
}

#endif /* !__Unikraft__ */

void ena_netdev_dump_queue(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;
	struct uk_netdev_rx_queue *rxq = NULL;
	struct uk_netdev_tx_queue *txq = NULL;

	if (!dev)
		return;

#ifdef __Unikraft__
	struct ena_uk_device *edev = to_enadevice(dev);

	adapter = &edev->adapter;
	if (qid < ENA_NETDEV_MAX_QUEUES) {
		rxq = &edev->rx_queues[qid];
		txq = &edev->tx_queues[qid];
	}
#else
	adapter = dev->adapter;
	if (qid < ENA_NETDEV_MAX_QUEUES) {
		rxq = &dev->rx_queues[qid];
		txq = &dev->tx_queues[qid];
	}
#endif

	if (!adapter)
		return;

	if (adapter->rx_rings && qid < adapter->num_rx_rings &&
	    adapter->rx_rings[qid]) {
		ena_ring_dump_state(adapter->rx_rings[qid]);
		if (rxq && rxq->bounce_buf) {
			ena_info("netdev rxq%u bounce: free=%u/%u",
				 (unsigned int)qid,
				 (unsigned int)rxq->bounce_free_count,
				 (unsigned int)rxq->nb_desc);
		}
	}

	if (adapter->tx_rings && qid < adapter->num_tx_rings &&
	    adapter->tx_rings[qid]) {
		ena_ring_dump_state(adapter->tx_rings[qid]);
		if (txq && txq->bounce_buf) {
			ena_info("netdev txq%u bounce: free=%u/%u in_use=%d "
				 "wait_polls=%u",
				 (unsigned int)qid,
				 (unsigned int)txq->bounce_free_count,
				 (unsigned int)txq->nb_desc,
				 (int)txq->bounce_in_use,
				 (unsigned int)txq->bounce_wait_polls);
		}
	}
}

/*
 * Return the cumulative receive packet count for queue qid.
 * Used by the httpreply-mc ACCEPTED log line to show whether accepted
 * connections follow the RSS queue distribution. [Ticket ba82aec88b]
 */
/*
 * Diagnostics: last device keep-alive report (AEN). [Ticket 1152cbcaca]
 */
void ena_netdev_aen_report(struct uk_netdev *dev, uint32_t *count,
			   uint64_t *rx_drops, uint64_t *tx_drops)
{
	struct ena_adapter *adapter;

	if (count)
		*count = 0;
	if (rx_drops)
		*rx_drops = 0;
	if (tx_drops)
		*tx_drops = 0;
	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter)
		return;
	if (count)
		*count = adapter->aen_keepalives;
	if (rx_drops)
		*rx_drops = adapter->aen_rx_drops;
	if (tx_drops)
		*tx_drops = adapter->aen_tx_drops;
}

/*
 * Read the device-side counters with the GET_STATS admin command.
 * Basic counters (rx_drops, tx_drops, packet totals) are always read.
 * ENI counters are read only when the device advertises the ENI_STATS
 * capability (device attributes bit 0). [Ticket 1152cbcaca]
 */
int ena_netdev_dev_stats(struct uk_netdev *dev, uint64_t *rx_drops,
			 uint64_t *tx_drops, uint64_t *rx_pkts,
			 uint64_t *tx_pkts, uint64_t *eni, int *eni_valid)
{
	struct ena_adapter *adapter;
	struct ena_admin_basic_stats basic;
	int ret;

	if (eni_valid)
		*eni_valid = 0;

	if (!dev)
		return -EINVAL;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter)
		return -EINVAL;

	memset(&basic, 0, sizeof(basic));
	ret = ena_admin_get_basic_stats(adapter, &basic);
	if (ret)
		return ret;

	if (rx_drops)
		*rx_drops =
		    ((uint64_t)basic.rx_drops_high << 32) | basic.rx_drops_low;
	if (tx_drops)
		*tx_drops =
		    ((uint64_t)basic.tx_drops_high << 32) | basic.tx_drops_low;
	if (rx_pkts)
		*rx_pkts =
		    ((uint64_t)basic.rx_pkts_high << 32) | basic.rx_pkts_low;
	if (tx_pkts)
		*tx_pkts =
		    ((uint64_t)basic.tx_pkts_high << 32) | basic.tx_pkts_low;

	if (eni && (adapter->attr_caps & (1u << 0))) {
		struct ena_admin_eni_stats eni_stats;

		memset(&eni_stats, 0, sizeof(eni_stats));
		if (ena_admin_get_eni_stats(adapter, &eni_stats) == 0) {
			eni[0] = eni_stats.bw_in_allowance_exceeded;
			eni[1] = eni_stats.bw_out_allowance_exceeded;
			eni[2] = eni_stats.pps_allowance_exceeded;
			eni[3] = eni_stats.conntrack_allowance_exceeded;
			eni[4] = eni_stats.linklocal_allowance_exceeded;
			if (eni_valid)
				*eni_valid = 1;
		}
	}

	return 0;
}

/*
 * Diagnostics: RX descriptors posted but not yet consumed, and refill
 * errors, for one receive queue. A posted count near zero while the
 * link is idle means the host stopped offering buffers.
 * [Ticket 1152cbcaca]
 */
uint32_t ena_netdev_rx_posted(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;
	struct ena_ring *ring;

	if (!dev)
		return 0xFFFFFFFFu;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return 0xFFFFFFFFu;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return 0xFFFFFFFFu;

	ring = adapter->rx_rings[qid];
	return (uint32_t)((ring->sq_tail - ring->sq_head) &
			  (uint16_t)(ring->sq_depth - 1));
}

/*
 * Diagnostics: raw TX ring accounting. [Ticket 1152cbcaca]
 */
void ena_netdev_tx_ring_state(struct uk_netdev *dev, uint16_t qid,
			      uint32_t *free_reqs, uint32_t *inflight,
			      uint32_t *sq_tail, uint32_t *cq_head)
{
	struct ena_adapter *adapter;
	struct ena_ring *ring;
	uint32_t i, inf = 0;

	if (free_reqs)
		*free_reqs = 0;
	if (inflight)
		*inflight = 0;
	if (sq_tail)
		*sq_tail = 0;
	if (cq_head)
		*cq_head = 0;
	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->tx_rings)
		return;
	if (qid >= adapter->num_tx_rings || !adapter->tx_rings[qid])
		return;

	ring = adapter->tx_rings[qid];
	if (ring->req_in_flight) {
		for (i = 0; i < ring->sq_depth; i++)
			if (ring->req_in_flight[i])
				inf++;
	}
	if (free_reqs)
		*free_reqs = ring->free_req_count;
	if (inflight)
		*inflight = inf;
	if (sq_tail)
		*sq_tail = ring->sq_tail;
	if (cq_head)
		*cq_head = ring->cq_head;
}

/*
 * Keep a quiet receive queue visible to the device. The device defers
 * delivery on queues whose driver has been silent; rewriting the RX
 * submission-queue doorbell with the current producer index tells the
 * device the host buffers are still live. [Ticket 1152cbcaca]
 */
void ena_netdev_rx_kick(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;
	struct ena_ring *ring;

	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return;

	ring = adapter->rx_rings[qid];
	if (ring->hw_valid && ring->sq_db)
		ena_reg_write32(ring->sq_db, ring->sq_tail);
}

/*
 * Diagnostics: raw RX ring accounting. [Ticket 1152cbcaca]
 */
void ena_netdev_rx_ring_state(struct uk_netdev *dev, uint16_t qid,
			      uint32_t *free_reqs, uint32_t *inflight,
			      uint32_t *sq_tail, uint32_t *sq_head,
			      uint32_t *cq_head)
{
	struct ena_adapter *adapter;
	struct ena_ring *ring;
	uint32_t i, inf = 0;

	if (free_reqs)
		*free_reqs = 0;
	if (inflight)
		*inflight = 0;
	if (sq_tail)
		*sq_tail = 0;
	if (sq_head)
		*sq_head = 0;
	if (cq_head)
		*cq_head = 0;
	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return;

	ring = adapter->rx_rings[qid];
	if (ring->req_in_flight) {
		for (i = 0; i < ring->sq_depth; i++)
			if (ring->req_in_flight[i])
				inf++;
	}
	if (free_reqs)
		*free_reqs = ring->free_req_count;
	if (inflight)
		*inflight = inf;
	if (sq_tail)
		*sq_tail = ring->sq_tail;
	if (sq_head)
		*sq_head = ring->sq_head;
	if (cq_head)
		*cq_head = ring->cq_head;
}

uint64_t ena_netdev_rx_dropped(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return 0;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return 0;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return 0;

	return adapter->rx_rings[qid]->rx_dropped;
}

uint64_t ena_netdev_rx_refill_err(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return 0;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return 0;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return 0;

	return adapter->rx_rings[qid]->rx_refill_err;
}

unsigned long ena_netdev_rxq_pkts(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return 0;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return 0;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return 0;

	return (unsigned long)adapter->rx_rings[qid]->rx_packets;
}

/*
 * The CQ interrupt unmask register offset reported by CREATE_CQ
 * for the given RX queue. Zero means the device reported no
 * unmask register, so the driver never armed the queue interrupt.
 */
uint32_t ena_netdev_cq_unmask_off(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return 0xFFFFFFFFu;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->rx_rings)
		return 0xFFFFFFFFu;
	if (qid >= adapter->num_rx_rings || !adapter->rx_rings[qid])
		return 0xFFFFFFFFu;

	return adapter->rx_rings[qid]->cq_unmask_db_offset;
}

/*
 * Re-arm the CQ interrupt for the given RX queue (vector qid + 1).
 * The sample heartbeat calls this while no MSI has been observed,
 * to test whether a later unmask write latches when the write at
 * ring creation does not.
 */
void ena_netdev_rearm_cq_intr(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->irq_vectors)
		return;
	if ((uint32_t)qid + 1u >= adapter->num_irq_vectors)
		return;

	ena_intr_unmask_vector(adapter, (uint32_t)qid + 1u);
}

void ena_netdev_ring_stats(struct uk_netdev *dev, uint16_t qid,
			   uint32_t *tx_free, uint32_t *rx_posted,
			   uint32_t *bounce_free)
{
	struct ena_adapter *adapter;

	if (tx_free)
		*tx_free = 0;
	if (rx_posted)
		*rx_posted = 0;
	if (bounce_free)
		*bounce_free = 0;
	if (!dev)
		return;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter)
		return;
	if (tx_free && adapter->tx_rings && qid < adapter->num_tx_rings &&
	    adapter->tx_rings[qid])
		*tx_free = adapter->tx_rings[qid]->free_req_count;
	if (rx_posted && adapter->rx_rings && qid < adapter->num_rx_rings &&
	    adapter->rx_rings[qid]) {
		struct ena_ring *r = adapter->rx_rings[qid];

		*rx_posted = (uint32_t)(r->sq_tail - r->cq_head);
	}
}

unsigned long ena_netdev_txq_pkts(struct uk_netdev *dev, uint16_t qid)
{
	struct ena_adapter *adapter;

	if (!dev)
		return 0;

#ifdef __Unikraft__
	adapter = &to_enadevice(dev)->adapter;
#else
	adapter = dev->adapter;
#endif

	if (!adapter || !adapter->tx_rings)
		return 0;
	if (qid >= adapter->num_tx_rings || !adapter->tx_rings[qid])
		return 0;

	return (unsigned long)adapter->tx_rings[qid]->tx_packets;
}
