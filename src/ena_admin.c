/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"

#include <errno.h>
#include <string.h>

#ifdef __Unikraft__
#include <uk/netbuf.h>
#endif

#ifndef __Unikraft__
static ena_admin_db_hook *s_db_hook;
static void *s_db_cookie;

void ena_admin_set_db_hook(ena_admin_db_hook *hook, void *cookie)
{
	s_db_hook = hook;
	s_db_cookie = cookie;
}
#endif

/* Reset the driver-side software state of one ring to a fresh condition.
 * Buffers still held by outstanding requests are released first. Then
 * the request pool is re-armed, in-flight flags cleared, and all indices,
 * phase bits, queue ids, and doorbell pointers zeroed. The caller holds
 * the ring lock. */
static void ena_ring_reset_sw_state(struct ena_ring *ring)
{
	uint16_t i;

	ring->hw_valid = false;
	ring->sq_tail = 0;
	ring->sq_head = 0;
	ring->cq_head = 0;
	ring->sq_phase = 1;
	ring->cq_phase = 1;
	ring->sq_descs_inflight = 0;
	ring->sq_idx = 0;
	ring->cq_idx = 0;
	ring->sq_db = NULL;
	ring->cq_db = NULL;

	/* The reset drops every outstanding request without a completion.
	 * Release the buffer each slot still holds, then clear the slot,
	 * so the reset does not leak a netbuf. [Ticket ed4a65fc89] */
	if (ring->buffers.raw_bufs) {
		for (i = 0; i < ring->sq_depth; i++) {
			void *netbuf = (ring->ring_type == ENA_RING_TYPE_TX)
					   ? ring->buffers.tx_bufs[i].netbuf
					   : ring->buffers.rx_bufs[i].netbuf;

			if (!netbuf)
				continue;

			if (ring->drop_netbuf_cb)
				ring->drop_netbuf_cb(ring->drop_netbuf_arg,
						     netbuf);
#ifdef __Unikraft__
			else
				uk_netbuf_free((struct uk_netbuf *)netbuf);
#endif
			ena_ring_slot_clear(ring, i);
		}
	}

	if (ring->free_req_ids) {
		for (i = 0; i < ring->sq_depth; i++)
			ring->free_req_ids[i] = i;
		ring->free_req_head = 0;
		ring->free_req_tail = 0;
		ring->free_req_count = ring->sq_depth;
	}

	if (ring->req_in_flight)
		memset(ring->req_in_flight, 0, ring->sq_depth);

	/* Request ids are all back in the pool, so the ownership marks
	 * must say the same. A stale mark makes the next release of that
	 * id a no-op and the id is lost. [Ticket ed4a65fc89] */
	if (ring->req_allocated)
		memset(ring->req_allocated, 0, ring->sq_depth);

	/* The reset also drops every deferred buffer release. Its request
	 * id is back in the pool now, so the next owner poll must not
	 * read the entry again: that release would return an id that a
	 * new request already holds. [Ticket 858c34b035] */
	ring->tx_foreign_count = 0;
}

void ena_adapter_invalidate_io_rings(struct ena_adapter *adapter)
{
	uint16_t q;

	if (!adapter)
		return;

	if (adapter->tx_rings) {
		for (q = 0; q < adapter->num_tx_rings; q++) {
			if (adapter->tx_rings[q]) {
				ena_ring_lock(adapter->tx_rings[q]);
				ena_ring_reset_sw_state(adapter->tx_rings[q]);
				ena_ring_unlock(adapter->tx_rings[q]);
			}
		}
	}

	if (adapter->rx_rings) {
		for (q = 0; q < adapter->num_rx_rings; q++) {
			if (adapter->rx_rings[q]) {
				ena_ring_lock(adapter->rx_rings[q]);
				ena_ring_reset_sw_state(adapter->rx_rings[q]);
				ena_ring_unlock(adapter->rx_rings[q]);
			}
		}
	}
}

/*
 * Re-create the hardware state of the IO rings after a device reset.
 * A reset deletes every SQ and CQ on the device. The software rings keep
 * their configuration, so this repeats the hardware part of the device
 * start: create the CQ and SQ, map the doorbells, and refill the RX
 * buffer pool. IO queue q is bound to MSI-X vector q+1, the same binding
 * the start path uses. A device without an MSI-X table uses vector 0 for
 * every ring. Rings that are still valid in hardware are left alone.
 *
 * The caller must not hold the admin lock. Queue creation runs admin
 * commands, and the admin lock is not recursive.
 *
 * Only RX queue 0 is refilled here. Each run-to-completion core refills
 * its own queue on its first poll, so buffers stay on the heap of the
 * core that owns the queue. Returns the first create error, or 0 when
 * every ring is live again.
 *
 * When this re-creates a queue, the device lost its feature settings at
 * the same reset. The function then re-applies those settings through
 * ena_init_reapply_device_features. A ring that is still valid in
 * hardware saw no reset, so its settings still stand. [Ticket
 * f51ac5d736] [Ticket 775997c726]
 */
int ena_adapter_recover_io_rings(struct ena_adapter *adapter)
{
	uint16_t q;
	uint16_t tx_created = 0;
	uint16_t rx_created = 0;
	bool needs_recreate = false;
	int ret = 0;

	if (!adapter)
		return -EINVAL;

	/* A reset clears the LLQ feature setting in the device. When a
	 * ring needs re-creation, re-negotiate LLQ first, so a TX ring
	 * that used the BAR2 push path gets an LLQ queue again.
	 * [Ticket 270874160b] */
	for (q = 0; q < adapter->num_tx_rings; q++) {
		struct ena_ring *ring =
		    (adapter->tx_rings) ? adapter->tx_rings[q] : NULL;

		if (ring && !ring->hw_valid) {
			needs_recreate = true;
			break;
		}
	}
	if (!needs_recreate) {
		for (q = 0; q < adapter->num_rx_rings; q++) {
			struct ena_ring *ring =
			    (adapter->rx_rings) ? adapter->rx_rings[q] : NULL;

			if (ring && !ring->hw_valid) {
				needs_recreate = true;
				break;
			}
		}
	}
	if (needs_recreate) {
		int lr = ena_init_config_llq(adapter);

		if (lr != 0)
			ena_warn("recover: LLQ re-negotiation failed (%d)", lr);
	}

	for (q = 0; q < adapter->num_tx_rings; q++) {
		struct ena_ring *ring;
		uint32_t vector;
		int r;

		ring = (adapter->tx_rings) ? adapter->tx_rings[q] : NULL;
		if (ring == NULL || ring->hw_valid)
			continue;

		vector = (adapter->irq_vectors) ? (uint32_t)(q + 1) : 0u;
		r = ena_ring_create_hw(ring, vector);
		if (r != 0) {
			ena_err("recover: create tx queue %u failed (%d)",
				(unsigned)q, r);
			if (ret == 0)
				ret = r;
			continue;
		}
		tx_created++;
	}

	for (q = 0; q < adapter->num_rx_rings; q++) {
		struct ena_ring *ring;
		uint32_t vector;
		int r;

		ring = (adapter->rx_rings) ? adapter->rx_rings[q] : NULL;
		if (ring == NULL || ring->hw_valid)
			continue;

		vector = (adapter->irq_vectors) ? (uint32_t)(q + 1) : 0u;
		r = ena_ring_create_hw(ring, vector);
		if (r != 0) {
			ena_err("recover: create rx queue %u failed (%d)",
				(unsigned)q, r);
			if (ret == 0)
				ret = r;
			continue;
		}
		rx_created++;

		if (q == 0 && ring->refill_netbuf != NULL) {
			int posted = ena_rx_refill(
			    ring, (unsigned int)(ring->sq_depth - 1),
			    ring->refill_netbuf, ring->refill_arg, NULL);

			if (posted < 0)
				ena_warn("recover: rx queue 0 refill failed "
					 "(%d)",
					 posted);
		}
	}

	if (tx_created || rx_created) {
		int fret;

		ena_info("recover: %u tx / %u rx queues re-created after reset",
			 (unsigned)tx_created, (unsigned)rx_created);

		/* The reset cleared every feature setting in the device.
		 * Send the negotiated settings again, so the recovered
		 * queues run with the MTU, MAC, AENQ groups, and RSS the
		 * driver configured at bring-up. The queues exist now, so
		 * the RSS table can name their ids. [Ticket 775997c726] */
		fret = ena_init_reapply_device_features(adapter);
		if (fret != 0) {
			ena_err("recover: device feature re-apply failed (%d)",
				fret);
			if (ret == 0)
				ret = fret;
		}
	}

	return ret;
}

static int ena_depth_ok(uint16_t depth)
{
	return (depth >= 4) && ((depth & (depth - 1)) == 0);
}

/* Serialize concurrent admin command execution.
 *
 * Design choice: a test-and-set busy flag built from the compiler atomic
 * builtins (__sync_lock_test_and_set / __sync_lock_release), with a
 * bounded spin while the flag is held. The same code runs on the host
 * test harness and under Unikraft, so no threading library is needed
 * (pthread is not available under Unikraft, and uk_spinlock would add a
 * platform dependency for a section that only ever lasts a bounded poll
 * loop). The flag lives in struct ena_adapter, so two different
 * adapters do not block each other.
 */
static void ena_admin_lock_take(uint32_t *lock)
{
	while (__sync_lock_test_and_set(lock, 1u) != 0u)
		ena_delay_us(1);
}

static void ena_admin_lock_drop(uint32_t *lock)
{
	__sync_lock_release(lock);
}

static void ena_admin_ring_aq_db(struct ena_adapter *adapter, uint16_t idx)
{
	ena_wmb();
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AQ_DB_OFF, idx);
	ena_mb();

#ifndef __Unikraft__
	if (s_db_hook)
		s_db_hook(s_db_cookie, idx);
#endif
}

int ena_admin_init(struct ena_adapter *adapter, uint16_t aq_depth,
		   uint16_t acq_depth, uint16_t aenq_depth)
{
	uint64_t aq_phys = 0, acq_phys = 0, aenq_phys = 0;
	void *aq, *acq, *aenq;

	if (!adapter || !adapter->bar0_base)
		return -EINVAL;

	if (adapter->aq_base || adapter->acq_base || adapter->aenq_base)
		ena_admin_fini(adapter);

	if (!ena_depth_ok(aq_depth) || !ena_depth_ok(acq_depth) ||
	    !ena_depth_ok(aenq_depth)) {
		ena_err("admin init: invalid ring depth");
		return -EINVAL;
	}

	aq = ena_dma_alloc((size_t)aq_depth * sizeof(struct ena_admin_aq_entry),
			   &aq_phys);
	if (!aq) {
		ena_err("admin init: AQ alloc failed");
		return -ENOMEM;
	}

	acq = ena_dma_alloc(
	    (size_t)acq_depth * sizeof(struct ena_admin_acq_entry), &acq_phys);
	if (!acq) {
		ena_err("admin init: ACQ alloc failed");
		ena_dma_free(aq, aq_phys);
		return -ENOMEM;
	}

	aenq = ena_dma_alloc((size_t)aenq_depth *
				 sizeof(struct ena_admin_aenq_entry),
			     &aenq_phys);
	if (!aenq) {
		ena_err("admin init: AENQ alloc failed");
		ena_dma_free(aq, aq_phys);
		ena_dma_free(acq, acq_phys);
		return -ENOMEM;
	}

	memset(aq, 0, (size_t)aq_depth * sizeof(struct ena_admin_aq_entry));
	memset(acq, 0, (size_t)acq_depth * sizeof(struct ena_admin_acq_entry));
	memset(aenq, 0,
	       (size_t)aenq_depth * sizeof(struct ena_admin_aenq_entry));

	adapter->aq_base = aq;
	adapter->aq_phys = aq_phys;
	adapter->aq_depth = aq_depth;
	adapter->aq_tail = 0;
	adapter->aq_phase = 1;
	adapter->next_command_id = 1;

	adapter->acq_base = acq;
	adapter->acq_phys = acq_phys;
	adapter->acq_depth = acq_depth;
	adapter->acq_head = 0;
	adapter->acq_phase = 1;

	adapter->aenq_base = aenq;
	adapter->aenq_phys = aenq_phys;
	adapter->aenq_depth = aenq_depth;
	/* The head is a monotonic consumer counter, and the doorbell
	 * starts at the depth. Match the software counter to it, so the
	 * first poll writes depth+1 and the value never goes back.
	 * Masking the head still selects slot 0, the first slot the
	 * device posts to. [Ticket f3cf310548] */
	adapter->aenq_head = aenq_depth;
	adapter->aenq_phase = 1;

	adapter->aenq_handler = NULL;
	adapter->aenq_handler_arg = NULL;

	/* CAPS registers pack the queue depth in bits 15:0 and the entry
	 * size in bytes in bits 31:16. The entry size is derived from the
	 * actual wire descriptor structs. */
	uint32_t aq_caps =
	    ((uint32_t)sizeof(struct ena_admin_aq_entry)
	     << ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_SHIFT) |
	    (uint32_t)(aq_depth & ENA_REGS_AQ_CAPS_AQ_DEPTH_MASK);
	uint32_t acq_caps =
	    ((uint32_t)sizeof(struct ena_admin_acq_entry)
	     << ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_SHIFT) |
	    (uint32_t)(acq_depth & ENA_REGS_ACQ_CAPS_ACQ_DEPTH_MASK);
	uint32_t aenq_caps =
	    ((uint32_t)sizeof(struct ena_admin_aenq_entry)
	     << ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_SHIFT) |
	    (uint32_t)(aenq_depth & ENA_REGS_AENQ_CAPS_AENQ_DEPTH_MASK);

	/* Publish the ring bases, depths, and entry sizes to the device. */
	ena_wmb();
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AQ_BASE_LO_OFF,
			(uint32_t)(aq_phys & 0xFFFFFFFFu));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AQ_BASE_HI_OFF,
			(uint32_t)((aq_phys >> 32) & 0xFFFFu));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AQ_CAPS_OFF, aq_caps);

	ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_BASE_LO_OFF,
			(uint32_t)(acq_phys & 0xFFFFFFFFu));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_BASE_HI_OFF,
			(uint32_t)(acq_phys >> 32));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_CAPS_OFF, acq_caps);
	ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_TAIL_OFF, 0);

	ena_reg_write32(adapter->bar0_base + ENA_REGS_AENQ_BASE_LO_OFF,
			(uint32_t)(aenq_phys & 0xFFFFFFFFu));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AENQ_BASE_HI_OFF,
			(uint32_t)(aenq_phys >> 32));
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AENQ_CAPS_OFF, aenq_caps);
	/* The head doorbell starts at the depth, as upstream does.
	 * Writing 0 leaves the AENQ ring looking full to the device,
	 * and the device never posts events. */
	ena_reg_write32(adapter->bar0_base + ENA_REGS_AENQ_HEAD_DB_OFF,
			aenq_depth);
	ena_mb();

	adapter->state = ENA_STATE_ADMIN_READY;
	ena_info("admin ready: aq=%u acq=%u aenq=%u", aq_depth, acq_depth,
		 aenq_depth);
	return 0;
}

void ena_admin_fini(struct ena_adapter *adapter)
{
	if (!adapter)
		return;

	if (adapter->aq_base) {
		ena_dma_free(adapter->aq_base, adapter->aq_phys);
		adapter->aq_base = NULL;
	}
	if (adapter->acq_base) {
		ena_dma_free(adapter->acq_base, adapter->acq_phys);
		adapter->acq_base = NULL;
	}
	if (adapter->aenq_base) {
		ena_dma_free(adapter->aenq_base, adapter->aenq_phys);
		adapter->aenq_base = NULL;
	}

	adapter->aq_phys = 0;
	adapter->acq_phys = 0;
	adapter->aenq_phys = 0;
	adapter->aq_depth = 0;
	adapter->acq_depth = 0;
	adapter->aenq_depth = 0;
	adapter->aq_tail = 0;
	adapter->aq_phase = 0;
	adapter->next_command_id = 0;
	adapter->acq_head = 0;
	adapter->acq_phase = 0;
	adapter->aenq_head = 0;
	adapter->aenq_phase = 0;
	adapter->aenq_handler = NULL;
	adapter->aenq_handler_arg = NULL;

	/* Free the Phase 3 host info buffer. */
	if (adapter->host_info_base) {
		ena_dma_free(adapter->host_info_base, adapter->host_info_phys);
		adapter->host_info_base = NULL;
	}
	adapter->host_info_phys = 0;

	adapter->state = ENA_STATE_STOPPED;
}

/* Submit one admin command and wait for its completion.
 * The caller must hold adapter->admin_lock. */
static int ena_admin_exec_locked(struct ena_adapter *adapter, uint8_t opcode,
				 const void *req, size_t req_len, void *resp,
				 size_t resp_cap, uint16_t *out_command_id,
				 unsigned int max_polls)
{
	uint16_t aq_mask;
	uint16_t acq_mask;
	uint16_t idx;
	uint16_t command_id;
	bool found = false;
	struct ena_admin_aq_entry *entry;
	struct ena_admin_acq_entry *acq;
	uint8_t flags = 0;

	/* Inline requests copy after the 4-byte common descriptor (max 60
	 * bytes). Full entries must be exactly 64 bytes. Reject 61..63 and
	 * anything above 64 so the copy never writes past the entry.
	 * [Ticket fb845b7639] */
	if (req && req_len > ENA_ADMIN_AQ_INLINE_DATA_SIZE &&
	    req_len != sizeof(struct ena_admin_aq_entry)) {
		ena_err("exec_cmd: invalid request size (%zu)", req_len);
		return -EINVAL;
	}

	if (max_polls == 0)
		max_polls = 1;

	aq_mask = adapter->aq_depth - 1;
	acq_mask = adapter->acq_depth - 1;

	/* Build the AQ entry. */
	idx = adapter->aq_tail & aq_mask;
	entry = (struct ena_admin_aq_entry *)adapter->aq_base + idx;

	/* Command ids occupy a 12-bit space (1..4095). Skip 0 before assigning.
	 */
	if (adapter->next_command_id == 0)
		adapter->next_command_id = 1;
	command_id = adapter->next_command_id;
	adapter->next_command_id = (uint16_t)((adapter->next_command_id + 1) &
					      ENA_ADMIN_COMMAND_ID_MASK);
	if (adapter->next_command_id == 0)
		adapter->next_command_id = 1;

	memset(entry, 0, sizeof(*entry));

	/* Copy the request payload. If caller passed full 64-byte command
	 * struct, copy starting from offset 0, otherwise copy into inline data
	 * area. */
	if (req && req_len > 0) {
		if (req_len >= sizeof(struct ena_admin_aq_entry)) {
			memcpy(entry, req, sizeof(struct ena_admin_aq_entry));
			flags = entry->aq_common_desc.flags &
				(uint8_t)~ENA_ADMIN_AQ_PHASE_MASK;
		} else {
			memcpy((uint8_t *)entry +
				   sizeof(struct ena_admin_aq_common_desc),
			       req, req_len);
		}
	}

	entry->aq_common_desc.command_id = command_id;
	entry->aq_common_desc.opcode = opcode;
	if (entry->u.control_buffer.length > 0)
		flags |= ENA_ADMIN_AQ_COMMON_DESC_CTRL_DATA_INDIRECT_MASK;
	entry->aq_common_desc.flags =
	    (uint8_t)(flags | (adapter->aq_phase & ENA_ADMIN_AQ_PHASE_MASK));

	/* Prepare the ACQ entry pointer. */
	acq = (struct ena_admin_acq_entry *)adapter->acq_base +
	      (adapter->acq_head & acq_mask);

	if (command_id == 1 && adapter->acq_head > 0) {
		/* When next_command_id wraps back to 1, reset expected ACQ
		 * phase and update ACQ tail register to current head.
		 * Invalidate the ACQ entry so a late completion from an earlier
		 * cycle cannot match. */
		if (adapter->acq_depth > 0)
			adapter->acq_phase =
			    (uint8_t)(1 ^ ((adapter->acq_head /
					    adapter->acq_depth) &
					   1));
		ena_wmb();
		ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_TAIL_OFF,
				adapter->acq_head);
		ena_mb();
		memset(acq, 0, sizeof(*acq));
	}

	/* Reserve the slot and ring the doorbell. */
	adapter->aq_tail++;
	if ((adapter->aq_tail & aq_mask) == 0)
		adapter->aq_phase ^= 1;

	ena_admin_ring_aq_db(adapter, adapter->aq_tail);

	for (unsigned int i = 0; i < max_polls; i++) {
		volatile const uint8_t *flags_ptr =
		    (volatile const uint8_t *)&acq->acq_common_desc.flags;
		if ((*flags_ptr & ENA_ADMIN_ACQ_PHASE_MASK) ==
		    adapter->acq_phase) {
			ena_rmb();
			found = true;
			break;
		}
		ena_delay_us(100);
	}

	if (!found) {
		/* Recovery runs in ena_admin_exec_cmd, outside the admin
		 * lock. Every recovery step issues an admin command, and the
		 * admin lock is not recursive. [Ticket 2d9483d1f0] */
		ena_err("exec_cmd: timeout after %u polls (recovering device)",
			max_polls);
		adapter->state = ENA_STATE_ERROR;
		return -ETIMEDOUT;
	}

	/* Consume the slot: advance the ACQ head, flip the phase on wrap,
	 * and release the slot to the device via the ACQ tail register. */
	adapter->acq_head++;
	if ((adapter->acq_head & acq_mask) == 0)
		adapter->acq_phase ^= 1;
	ena_wmb();
	ena_reg_write32(adapter->bar0_base + ENA_REGS_ACQ_TAIL_OFF,
			adapter->acq_head);
	ena_mb();

	/* Reject a stale completion that does not match the command id of
	 * the request we submitted. */
	if ((acq->acq_common_desc.command & ENA_ADMIN_COMMAND_ID_MASK) !=
	    command_id) {
		ena_err("exec_cmd: completion id %u does not match "
			"command id %u",
			(unsigned)(acq->acq_common_desc.command &
				   ENA_ADMIN_COMMAND_ID_MASK),
			(unsigned)command_id);
		return -EIO;
	}

	/* Capture the response. */
	if (out_command_id)
		*out_command_id =
		    acq->acq_common_desc.command & ENA_ADMIN_COMMAND_ID_MASK;

	if (resp && resp_cap > 0) {
		size_t n = sizeof(acq->response_specific_data);

		if (n > resp_cap)
			n = resp_cap;
		memcpy(resp, acq->response_specific_data, n);
	}

	if (acq->acq_common_desc.status != 0) {
		if (opcode == ENA_ADMIN_GET_FEATURE &&
		    acq->acq_common_desc.status ==
			ENA_ADMIN_UNSUPPORTED_OPCODE) {
			ena_debug("exec_cmd: feature not supported (status %u) "
				  "for opcode %u command %u",
				  acq->acq_common_desc.status, opcode,
				  acq->acq_common_desc.command &
				      ENA_ADMIN_COMMAND_ID_MASK);
		} else {
			ena_err("exec_cmd: device status %u, ext_status %u for "
				"opcode %u command %u",
				acq->acq_common_desc.status,
				acq->acq_common_desc.extended_status, opcode,
				acq->acq_common_desc.command &
				    ENA_ADMIN_COMMAND_ID_MASK);
		}
		return -(int)acq->acq_common_desc.status;
	}

	return 0;
}

/* True when the adapter owns at least one IO ring. */
static bool ena_adapter_has_io_rings(const struct ena_adapter *adapter)
{
	uint16_t q;

	if (!adapter)
		return false;

	for (q = 0; q < adapter->num_tx_rings; q++)
		if (adapter->tx_rings && adapter->tx_rings[q])
			return true;
	for (q = 0; q < adapter->num_rx_rings; q++)
		if (adapter->rx_rings && adapter->rx_rings[q])
			return true;

	return false;
}

/*
 * Reset the device and rebuild everything a reset clears: the admin queues,
 * the AENQ configuration, and the IO queues. Both recovery entry points use
 * this one path: the FATAL_ERROR event handler and an admin command that
 * times out. Before this, the timeout path restored the AENQ groups while
 * it held the non-recursive admin lock, so it spun forever, and it never
 * re-created the IO queues, so traffic stayed down. [Ticket 2d9483d1f0]
 * [Ticket 59b0ba7409]
 *
 * The caller must not hold the admin lock. Every step here issues admin
 * commands, and the admin lock is not recursive.
 *
 * Returns 0 when the device answers again and the rings are live, or the
 * first error seen. A failed reset leaves the adapter in ENA_STATE_ERROR,
 * so later admin commands return -ENODEV.
 */
static int ena_adapter_reset_and_recover(struct ena_adapter *adapter)
{
	ena_aenq_handler *handler;
	void *handler_arg;
	int rret;
	int iret = -1;

	if (!adapter)
		return -EINVAL;

	/* An admin command inside this function may time out and call the
	 * recovery again. One pass is enough: it already covers every step.
	 * [Ticket 59b0ba7409] */
	if (adapter->recover_active) {
		ena_warn(
		    "recover: a reset is already running, skipping this one");
		return -EBUSY;
	}
	adapter->recover_active = 1u;

	/* ena_admin_init clears the registered handler, so keep the caller's
	 * handler and register it again after the re-init. */
	handler = adapter->aenq_handler;
	handler_arg = adapter->aenq_handler_arg;

	adapter->state = ENA_STATE_ERROR;
	/* The reset destroys every IO queue on the device. Invalidate the
	 * driver-side rings first, so the data path stops touching stale
	 * indices and doorbells while the reset runs. */
	ena_adapter_invalidate_io_rings(adapter);

	ena_admin_lock_take(&adapter->admin_lock);
	ena_device_reset(adapter);
	rret = ena_device_wait_reset_complete(adapter, 1000);
	if (rret == 0) {
		uint16_t aq_d = adapter->aq_depth ? adapter->aq_depth : 32;
		uint16_t acq_d = adapter->acq_depth ? adapter->acq_depth : 32;
		uint16_t aenq_d =
		    adapter->aenq_depth ? adapter->aenq_depth : 32;

		iret = ena_admin_init(adapter, aq_d, acq_d, aenq_d);
		if (iret == 0 && handler)
			ena_admin_aenq_register(adapter, handler, handler_arg);
	}
	ena_admin_lock_drop(&adapter->admin_lock);

	if (rret != 0 || iret != 0) {
		ena_err("recover: device reset %d, admin re-init %d", rret,
			iret);
		adapter->recover_active = 0u;
		return (rret != 0) ? rret : iret;
	}

	/* Outside the lock from here on. Queue creation and feature setup
	 * both issue admin commands.
	 *
	 * Queue recovery re-applies the device features, and that includes
	 * the AENQ groups, when it re-creates a queue. [Ticket
	 * 775997c726] An adapter with no IO queues has no queue to
	 * re-create, so restore the event groups here instead. */
	if (!ena_adapter_has_io_rings(adapter) &&
	    adapter->aenq_enabled_groups) {
		int aret = ena_init_config_aenq(adapter);

		if (aret != 0)
			ena_warn("recover: aenq re-config failed (%d)", aret);
	}

	rret = ena_adapter_recover_io_rings(adapter);
	if (rret != 0)
		ena_err("recover: io queue recovery failed (%d)", rret);

	adapter->recover_active = 0u;
	return rret;
}

int ena_admin_exec_cmd(struct ena_adapter *adapter, uint8_t opcode,
		       const void *req, size_t req_len, void *resp,
		       size_t resp_cap, uint16_t *out_command_id,
		       unsigned int max_polls)
{
	int ret;

	if (!adapter || !adapter->aq_base || !adapter->acq_base)
		return -EINVAL;

	if (adapter->state == ENA_STATE_ERROR)
		return -ENODEV;

	/* Serialize the submit-and-wait section so concurrent control-plane
	 * callers cannot corrupt the AQ tail, ACQ head, and command id. */
	ena_admin_lock_take(&adapter->admin_lock);

	ret = ena_admin_exec_locked(adapter, opcode, req, req_len, resp,
				    resp_cap, out_command_id, max_polls);

	ena_admin_lock_drop(&adapter->admin_lock);

	/* A timeout means the device stopped answering. Reset it and rebuild
	 * what the reset cleared, outside the lock. Report the timeout to the
	 * caller either way: the command did not complete. [Ticket
	 * 2d9483d1f0] [Ticket 59b0ba7409] */
	if (ret == -ETIMEDOUT) {
		int rrec = ena_adapter_reset_and_recover(adapter);

		if (rrec != 0)
			ena_err("exec_cmd: recovery after timeout failed (%d)",
				rrec);
	}

	return ret;
}

int ena_admin_aenq_register(struct ena_adapter *adapter,
			    ena_aenq_handler *handler, void *arg)
{
	if (!adapter || !handler)
		return -EINVAL;

	adapter->aenq_handler = handler;
	adapter->aenq_handler_arg = arg;
	return 0;
}

int ena_admin_aenq_poll(struct ena_adapter *adapter, unsigned int max_events)
{
	uint16_t aenq_mask;
	uint16_t idx;
	int dispatched = 0;
	struct ena_admin_aenq_entry *entry;

	if (!adapter || !adapter->aenq_base || adapter->aenq_depth == 0)
		return -EINVAL;

	while ((unsigned int)dispatched < max_events) {
		volatile const uint8_t *flags_ptr;
		struct ena_admin_aenq_entry ev;
		void *aenq_base_before;

		if (!adapter->aenq_base || adapter->aenq_depth == 0)
			break;

		aenq_mask = adapter->aenq_depth - 1;
		idx = adapter->aenq_head & aenq_mask;
		entry = (struct ena_admin_aenq_entry *)adapter->aenq_base + idx;
		flags_ptr =
		    (volatile const uint8_t *)&entry->aenq_common_desc.flags;

		if ((*flags_ptr & ENA_ADMIN_AENQ_PHASE_MASK) !=
		    adapter->aenq_phase)
			break;

		ena_rmb();

		/* Copy the entry before ringing the doorbell so the device
		 * cannot reuse the slot while the handler reads it.
		 * [Ticket 22ecf0e72e] */
		ev = *entry;

		/* Advance the head and flip the phase on wrap. */
		adapter->aenq_head++;
		if ((adapter->aenq_head & aenq_mask) == 0)
			adapter->aenq_phase ^= 1;

		/* Acknowledge the event to the device. */
		ena_wmb();
		ena_reg_write32(adapter->bar0_base + ENA_REGS_AENQ_HEAD_DB_OFF,
				adapter->aenq_head);
		ena_mb();

		aenq_base_before = adapter->aenq_base;

		/* Dispatch to the handler (if one is registered). */
		if (adapter->aenq_handler)
			adapter->aenq_handler(adapter->aenq_handler_arg,
					      ev.aenq_common_desc.group,
					      ev.aenq_common_desc.syndrome,
					      &ev);

		dispatched++;

		/* Stop polling if the handler tore down or replaced the AENQ.
		 * [Ticket 22ecf0e72e] */
		if (!adapter->aenq_base || adapter->aenq_depth == 0 ||
		    adapter->aenq_base != aenq_base_before)
			break;
	}

	return dispatched;
}

int ena_aenq_default_handler(void *arg, uint16_t group, uint16_t syndrome,
			     const struct ena_admin_aenq_entry *entry)
{
	struct ena_adapter *adapter = (struct ena_adapter *)arg;

	if (!adapter)
		return -EINVAL;

	switch (group) {
	case ENA_ADMIN_FATAL_ERROR: {
		int rret;

		ena_err("aenq: fatal error (syndrome %u), resetting device",
			(unsigned)syndrome);
		/* The poll path does not hold the admin lock, which is what
		 * the recovery path needs. It resets the device, rebuilds the
		 * admin queues, restores the AENQ configuration, and
		 * re-creates the IO queues. [Ticket 1152cbcaca]
		 * [Ticket f51ac5d736] [Ticket 775997c726] */
		rret = ena_adapter_reset_and_recover(adapter);
		if (rret != 0)
			ena_err("aenq: reset recovery failed (%d)", rret);
		return rret;
	}

	case ENA_ADMIN_LINK_CHANGE: {
		/* The link status is bit 0 of the first inline data word. */
		uint32_t flags = entry ? entry->inline_data_w4[0] : 0;
		bool up = (flags & 1u) != 0;

		if (up != adapter->link_up) {
			adapter->link_up = up;
			ena_info("aenq: link %s", up ? "up" : "down");
		}
		return 0;
	}

	case ENA_ADMIN_WARNING:
		ena_warn("aenq: warning (syndrome %u)", (unsigned)syndrome);
		return 0;

	case ENA_ADMIN_NOTIFICATION:
		ena_info("aenq: notification (syndrome %u)",
			 (unsigned)syndrome);
		return 0;

	case ENA_ADMIN_KEEP_ALIVE: {
		/* Keep-alive payload (ena_admin_defs.h,
		 * struct ena_admin_aenq_keep_alive_desc): the device
		 * RX and TX drop counters as 64-bit low/high words.
		 * [Ticket 1152cbcaca] */
		uint32_t rx_lo = entry ? entry->inline_data_w4[0] : 0;
		uint32_t rx_hi = entry ? entry->inline_data_w4[1] : 0;
		uint32_t tx_lo = entry ? entry->inline_data_w4[2] : 0;
		uint32_t tx_hi = entry ? entry->inline_data_w4[3] : 0;

		adapter->aen_keepalives++;
		adapter->aen_rx_drops = ((uint64_t)rx_hi << 32) | rx_lo;
		adapter->aen_tx_drops = ((uint64_t)tx_hi << 32) | tx_lo;
		if ((adapter->aen_keepalives & 0x7) == 1)
			ena_info("aenq: keep alive #%u (rx_drops %llu, "
				 "tx_drops %llu)",
				 adapter->aen_keepalives,
				 (unsigned long long)adapter->aen_rx_drops,
				 (unsigned long long)adapter->aen_tx_drops);
		return 0;
	}

	default:
		ena_debug("aenq: unknown group %u (syndrome %u)",
			  (unsigned)group, (unsigned)syndrome);
		return 0;
	}
}

int ena_admin_get_device_attr(struct ena_adapter *adapter,
			      struct ena_admin_device_attr_feature_desc *attr)
{
	struct {
		struct ena_admin_ctrl_buff_info control_buffer;
		struct {
			uint8_t flags;
			uint8_t feature_id;
			uint8_t feature_version;
			uint8_t reserved8;
		} feat_common;
		uint32_t raw[11];
	} req;
	uint32_t resp[14];
	uint16_t cmd_id = 0;
	int ret;

	if (!adapter || !attr)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = 0x1;
	req.feat_common.feature_id = ENA_ADMIN_DEVICE_ATTRIBUTES;

	memset(resp, 0, sizeof(resp));
	ret = ena_admin_exec_cmd(adapter, ENA_ADMIN_GET_FEATURE, &req,
				 sizeof(req), resp, sizeof(resp), &cmd_id, 100);
	if (ret)
		return ret;

	memcpy(attr, resp, sizeof(*attr));
	return 0;
}

/* Run one GET_STATS command and return the inline response words. */
static int ena_admin_exec_get_stats(struct ena_adapter *adapter, uint8_t type,
				    uint32_t *resp, size_t resp_cap)
{
	struct ena_admin_aq_get_stats_cmd req;

	if (!adapter || !resp)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.type = type;
	req.scope = ENA_ADMIN_ETH_TRAFFIC;
	req.device_id = ENA_ADMIN_GET_STATS_DEVICE_ID_SELF;

	return ena_admin_exec_cmd(adapter, ENA_ADMIN_GET_STATS, &req,
				  sizeof(req), resp, resp_cap, NULL, 100);
}

int ena_admin_get_basic_stats(struct ena_adapter *adapter,
			      struct ena_admin_basic_stats *stats)
{
	uint32_t resp[14];
	int ret;

	if (!adapter || !stats)
		return -EINVAL;

	memset(resp, 0, sizeof(resp));
	ret = ena_admin_exec_get_stats(adapter, ENA_ADMIN_GET_STATS_TYPE_BASIC,
				       resp, sizeof(resp));
	if (ret)
		return ret;

	memcpy(stats, resp, sizeof(*stats));
	return 0;
}

int ena_admin_get_eni_stats(struct ena_adapter *adapter,
			    struct ena_admin_eni_stats *stats)
{
	uint32_t resp[14];
	int ret;

	if (!adapter || !stats)
		return -EINVAL;

	memset(resp, 0, sizeof(resp));
	ret = ena_admin_exec_get_stats(adapter, ENA_ADMIN_GET_STATS_TYPE_ENI,
				       resp, sizeof(resp));
	if (ret)
		return ret;

	memcpy(stats, resp, sizeof(*stats));
	return 0;
}
