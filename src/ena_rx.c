/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "ena_datapath.h"
#include "ena_netdev.h"

#ifdef __Unikraft__
#include <uk/netbuf.h>
#endif

#include <errno.h>
#include <string.h>

/* Print a per-queue datapath stats summary to the console every N
 * received packets (gated by CONFIG_LIBENA_VERBOSE_STATS). */
#define ENA_VERBOSE_STATS_INTERVAL 50000UL

uint16_t ena_rx_free_space(const struct ena_ring *ring)
{
	if (!ring || ring->ring_type != ENA_RING_TYPE_RX)
		return 0;

	return ring->free_req_count;
}

int ena_rx_submit_one(struct ena_ring *ring, void *netbuf, uint64_t phys_addr,
		      uint32_t buf_len, uint16_t *out_req_id)
{
	struct ena_eth_io_rx_desc *desc_ring;
	struct ena_eth_io_rx_desc *desc;
	struct ena_rx_buffer *rx_buf;
	uint16_t req_id;
	uint8_t ctrl;
	int ret;

	if (!ring || !netbuf || ring->ring_type != ENA_RING_TYPE_RX)
		return -EINVAL;

	/* Refuse to program a ring whose hardware was destroyed by a
	 * reset. The netdev start path recreates the queue before refill. */
	if (!ring->hw_valid)
		return -ENODEV;

	if (buf_len == 0 || buf_len > 0xFFFFu)
		return -EINVAL;

	ena_ring_lock(ring);

	if (ring->free_req_count == 0) {
		ena_ring_unlock(ring);
		return -EBUSY;
	}

	ret = ena_ring_req_id_alloc(ring, &req_id);
	if (ret) {
		ena_ring_unlock(ring);
		return ret;
	}

	/* Mark request as in-flight */
	if (ring->req_in_flight)
		ring->req_in_flight[req_id] = 1;

	/* Save receive buffer tracking metadata */
	rx_buf = &ring->buffers.rx_bufs[req_id];
	rx_buf->netbuf = netbuf;
	rx_buf->phys_addr = phys_addr;
	rx_buf->data_len = buf_len;
	rx_buf->req_id = req_id;

	/* Format RX Submission Queue descriptor */
	desc_ring = (struct ena_eth_io_rx_desc *)ring->sq_virt;
	desc = &desc_ring[ring->sq_tail & (ring->sq_depth - 1)];
	memset(desc, 0, sizeof(*desc));

	desc->length = ena_cpu_to_le16((uint16_t)buf_len);
	ctrl = (ring->sq_phase & ENA_ETH_IO_RX_DESC_PHASE_MASK);
	ctrl |= ENA_ETH_IO_RX_DESC_FIRST_MASK | ENA_ETH_IO_RX_DESC_LAST_MASK |
		ENA_ETH_IO_RX_DESC_COMP_REQ_MASK;
	desc->ctrl = ctrl;
	desc->req_id = ena_cpu_to_le16(req_id);
	desc->buff_addr_lo = ena_cpu_to_le32((uint32_t)phys_addr);
	desc->buff_addr_hi = ena_cpu_to_le16((uint16_t)(phys_addr >> 32));

	/* Advance producer tail index (monotonic unmasked counter) */
	ring->sq_tail++;
	if ((ring->sq_tail & (ring->sq_depth - 1)) == 0)
		ring->sq_phase ^= 1;

	if (out_req_id)
		*out_req_id = req_id;

	ena_ring_unlock(ring);
	return 0;
}

int ena_rx_refill(struct ena_ring *ring, unsigned int count,
		  void *(*alloc_netbuf)(void *arg, uint64_t *phys_out,
					uint32_t *len_out),
		  void *alloc_arg, unsigned int *refilled_count)
{
	unsigned int refilled = 0;
	uint64_t phys;
	uint32_t len;
	void *nb;
	int ret;

	if (!ring || !alloc_netbuf || ring->ring_type != ENA_RING_TYPE_RX)
		return -EINVAL;

	if (count == 0)
		count = ring->free_req_count;

	while (refilled < count && ring->free_req_count > 0) {
		struct uk_netdev_rx_queue *rxq =
		    (struct uk_netdev_rx_queue *)alloc_arg;
		uint16_t req_id = 0;
		phys = 0;
		len = 0;
		nb = alloc_netbuf(alloc_arg, &phys, &len);
		if (!nb)
			break;

		ret = ena_rx_submit_one(ring, nb, phys, len, &req_id);
		if (ret) {
			/* The submit failed. The ring does not own this
			 * netbuf or the bounce slot the allocator popped
			 * for it. Release both, or repeated failures
			 * drain the bounce pool. [Ticket e7a96cf374] */
			if (ring->drop_netbuf_cb)
				ring->drop_netbuf_cb(ring->drop_netbuf_arg, nb);
#ifdef __Unikraft__
			else
				uk_netbuf_free((struct uk_netbuf *)nb);
#endif
			if (rxq && rxq->pending_slot >= 0 &&
			    rxq->bounce_free_ids && rxq->nb_desc > 0) {
				rxq->bounce_free_ids[rxq->bounce_free_tail] =
				    (uint16_t)rxq->pending_slot;
				rxq->bounce_free_tail =
				    (uint16_t)((rxq->bounce_free_tail + 1) &
					       (rxq->nb_desc - 1));
				rxq->bounce_free_count++;
			}
			if (rxq)
				rxq->pending_slot = -1;
			break;
		}

		if (rxq && rxq->bounce_map && req_id < rxq->nb_desc) {
			rxq->bounce_map[req_id] = rxq->pending_slot;
			rxq->pending_slot = -1;
		}

		refilled++;
	}

	/* Always publish the current submission pointer. The device
	 * learns about available RX buffers only from this write. A
	 * full ring posts nothing new, but the write still re-arms
	 * the device RX fetch after an idle period. The value equals
	 * ring->sq_tail, so the available-buffer accounting does not
	 * change. [Ticket 6069373755] */
	ena_rx_doorbell(ring);

	if (refilled_count)
		*refilled_count = refilled;

	return (int)refilled;
}

void ena_rx_doorbell(struct ena_ring *ring)
{
	if (!ring || !ring->hw_valid || !ring->sq_db)
		return;

	ena_wmb();
	ena_reg_write32(ring->sq_db, ring->sq_tail);
	ena_mb();
}

/* Ring-layer reap. cq_kick selects whether the completion-queue doorbell
 * (the write that publishes cq_head and releases CQ slots back to the
 * device) rings at the end of this call. The single-packet path keeps it
 * inline; the burst path defers it so one doorbell covers the whole batch,
 * which on real hardware is one less posted write per frame. [Ticket
 * b2eb2eeba8] */
int ena_rx_poll_core(struct ena_ring *ring, struct ena_rx_pkt *pkts,
		     unsigned int max_pkts, unsigned int *dropped_count,
		     int cq_kick)
{
	const struct ena_eth_io_rx_cdesc_base *cdesc_ring;
	const struct ena_eth_io_rx_cdesc_base *cdesc;
	struct ena_rx_buffer *rx_buf;
	unsigned int rcvd = 0;
	unsigned int dropped = 0;
	uint16_t cq_before;
	uint16_t req_id;
	uint16_t pkt_len;
	uint8_t phase;

	if (!ring || !pkts || ring->ring_type != ENA_RING_TYPE_RX ||
	    !ring->cq_virt || max_pkts == 0)
		return -EINVAL;

	if (dropped_count)
		*dropped_count = 0;

	/* After a reset the CQ memory may hold stale entries and the
	 * indices are fresh. Do not consume them until the queue is
	 * re-created. */
	if (!ring->hw_valid)
		return 0;

	ena_ring_lock(ring);
	cq_before = ring->cq_head;

	cdesc_ring = (const struct ena_eth_io_rx_cdesc_base *)ring->cq_virt;

	while (rcvd < max_pkts) {
		volatile const uint32_t *status_ptr;
		uint32_t status_val;

		cdesc = &cdesc_ring[ring->cq_head & (ring->cq_depth - 1)];
		status_ptr = (volatile const uint32_t *)&cdesc->status;
		status_val = ena_le32_to_cpu(*status_ptr);

		phase = (uint8_t)((status_val &
				   ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK) >>
				  ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT);
		if (phase != ring->cq_phase)
			break;

		ena_rmb();

		req_id = ena_le16_to_cpu(cdesc->req_id);
		if (req_id >= ring->sq_depth) {
			ena_err("rx poll: invalid req_id %u from device",
				req_id);
			break;
		}

		/* Validate in-flight request status */
		if (!ring->req_in_flight || !ring->req_in_flight[req_id]) {
			ena_err("rx poll: req_id %u not in-flight", req_id);
			ring->cq_head++;
			if ((ring->cq_head & (ring->cq_depth - 1)) == 0)
				ring->cq_phase ^= 1;
			continue;
		}

		rx_buf = &ring->buffers.rx_bufs[req_id];
		pkt_len = ena_le16_to_cpu(cdesc->length);

		/* Validate packet length against buffer capacity */
		if (pkt_len > rx_buf->data_len) {
			ena_err("rx poll: packet length %u exceeds buffer "
				"capacity %u",
				pkt_len, rx_buf->data_len);
			ring->rx_dropped++;
			/* Clear the in-flight flag so a duplicate completion
			 * for this req_id is rejected before reuse.
			 * [Ticket 42192dd31f] */
			ring->req_in_flight[req_id] = 0;
			/* Report the drop to the caller. The netdev layer
			 * keeps a partial frame, and this completion was
			 * one of its descriptors. [Ticket 664f7a0ec4] */
			dropped++;
			struct uk_netdev_rx_queue *rxq =
			    (struct uk_netdev_rx_queue *)ring->drop_netbuf_arg;
			if (rxq && rxq->bounce_map && req_id < rxq->nb_desc &&
			    rxq->bounce_map[req_id] >= 0) {
				uint16_t slot =
				    (uint16_t)rxq->bounce_map[req_id];
				rxq->bounce_map[req_id] = -1;
				if (rxq->bounce_free_ids && rxq->nb_desc > 0) {
					rxq->bounce_free_ids
					    [rxq->bounce_free_tail] = slot;
					rxq->bounce_free_tail =
					    (uint16_t)((rxq->bounce_free_tail +
							1) &
						       (rxq->nb_desc - 1));
					rxq->bounce_free_count++;
				}
			}
			if (rx_buf->netbuf) {
				/* Release the netbuf before freeing */
				if (ring->drop_netbuf_cb)
					ring->drop_netbuf_cb(
					    ring->drop_netbuf_arg,
					    rx_buf->netbuf);
#ifdef __Unikraft__
				else
					uk_netbuf_free(
					    (struct uk_netbuf *)rx_buf->netbuf);
#endif
				rx_buf->netbuf = NULL;
			}
			ena_ring_req_id_free(ring, req_id);
			ring->cq_head++;
			if ((ring->cq_head & (ring->cq_depth - 1)) == 0)
				ring->cq_phase ^= 1;
			continue;
		}

		ring->req_in_flight[req_id] = 0;

		pkts[rcvd].netbuf = rx_buf->netbuf;
		pkts[rcvd].len = pkt_len;
		/* Byte offset inside the buffer where the device wrote
		 * the packet data. The netdev layer applies it when it
		 * copies or delivers the buffer. [Ticket bd0a825551] */
		pkts[rcvd].offset = cdesc->offset;
		pkts[rcvd].hash = ena_le32_to_cpu(cdesc->hash);
		pkts[rcvd].req_id = req_id;
		pkts[rcvd].l3_csum_err =
		    !!(status_val & ENA_ETH_IO_RX_CDESC_BASE_L3_CSUM_ERR_MASK);
		pkts[rcvd].l4_csum_err =
		    !!(status_val & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_ERR_MASK);
		pkts[rcvd].l4_csum_checked = !!(
		    status_val & ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
		pkts[rcvd].frag =
		    !!(status_val & ENA_ETH_IO_RX_CDESC_BASE_IPV4_FRAG_MASK);
		pkts[rcvd].first =
		    !!(status_val & ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK);
		pkts[rcvd].last =
		    !!(status_val & ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK);

		ring->rx_packets++;
		ring->rx_bytes += pkts[rcvd].len;

		/* Return request ID back to free pool */
		ena_ring_req_id_free(ring, req_id);

		/* Advance CQ consumer head index (monotonic unmasked counter)
		 */
		ring->cq_head++;
		if ((ring->cq_head & (ring->cq_depth - 1)) == 0)
			ring->cq_phase ^= 1;

		rcvd++;
	}

	if (ring->cq_head != cq_before && cq_kick && ring->cq_db)
		ena_reg_write32(ring->cq_db, ring->cq_head);

	ena_ring_unlock(ring);

	/* Report the ring-layer drops even when no packet came back. The
	 * caller keeps frame state across polls and must end a frame
	 * whose descriptor was dropped. [Ticket 664f7a0ec4] */
	if (dropped_count)
		*dropped_count = dropped;

#ifdef CONFIG_LIBENA_VERBOSE_STATS
	if (rcvd > 0) {
		uint64_t txp = 0, txb = 0;
		struct ena_adapter *a = ring->adapter;

		ring->stats_print_acc += rcvd;

		if (a && a->tx_rings && ring->qid < a->num_tx_rings &&
		    a->tx_rings[ring->qid]) {
			txp = a->tx_rings[ring->qid]->tx_packets;
			txb = a->tx_rings[ring->qid]->tx_bytes;
		}

		if (ring->stats_print_acc >= ENA_VERBOSE_STATS_INTERVAL) {
			ring->stats_print_acc = 0;
			ena_info("verbose-stats q%u: rx_pkts=%lu rx_bytes=%lu "
				 "tx_pkts=%lu tx_bytes=%lu",
				 ring->qid, (unsigned long)ring->rx_packets,
				 (unsigned long)ring->rx_bytes,
				 (unsigned long)txp, (unsigned long)txb);
		}
	}
#endif

	return (int)rcvd;
}

int ena_rx_poll(struct ena_ring *ring, struct ena_rx_pkt *pkts,
		unsigned int max_pkts, unsigned int *dropped_count)
{
	return ena_rx_poll_core(ring, pkts, max_pkts, dropped_count, 1);
}

int ena_rx_poll_nokick(struct ena_ring *ring, struct ena_rx_pkt *pkts,
		       unsigned int max_pkts, unsigned int *dropped_count)
{
	return ena_rx_poll_core(ring, pkts, max_pkts, dropped_count, 0);
}

/* Publish the completion-queue consumer head. Counterpart of the deferred
 * poll above: the burst path calls this once after draining a batch.
 * [Ticket b2eb2eeba8] */
void ena_rx_cq_doorbell(struct ena_ring *ring)
{
	if (!ring || !ring->hw_valid || !ring->cq_db)
		return;

	ena_wmb();
	ena_reg_write32(ring->cq_db, ring->cq_head);
	ena_mb();
}
