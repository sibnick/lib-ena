/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "ena_datapath.h"
#include "mock_pci.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int setup_adapter(struct mock_ena_hw *hw, struct ena_adapter *adapter)
{
	mock_ena_hw_init(hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, hw);

	int ret = ena_device_init_scaffold(adapter, hw->bar0, sizeof(hw->bar0));
	if (ret)
		return ret;

	return ena_admin_init(adapter, 8, 8, 8);
}

static void *mock_alloc_netbuf_helper(void *arg, uint64_t *phys_out,
				      uint32_t *len_out)
{
	static uint64_t next_phys = 0x1000000;
	(void)arg;

	*phys_out = next_phys;
	next_phys += 0x1000;
	*len_out = 2048;
	return (void *)(uintptr_t)*phys_out;
}

static void test_rx_submit_one_basic(void)
{
	printf("[TEST] Running test_rx_submit_one_basic...\n");

	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	uint16_t req_id = 999;
	const struct ena_eth_io_rx_desc *desc;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 16, 16, &ring) ==
	       0);
	assert(ena_rx_free_space(ring) == 16);

	assert(ena_rx_submit_one(ring, (void *)0xCAFEBABE,
				 0x0000000240008000ULL, 2048, &req_id) == 0);
	assert(req_id == 0);
	assert(ring->sq_tail == 1);
	assert(ena_rx_free_space(ring) == 15);

	/* Verify RX descriptor */
	desc = (const struct ena_eth_io_rx_desc *)ring->sq_virt;
	assert(desc[0].length == 2048);
	assert(desc[0].ctrl & ENA_ETH_IO_RX_DESC_PHASE_MASK);
	assert(desc[0].ctrl & ENA_ETH_IO_RX_DESC_FIRST_MASK);
	assert(desc[0].ctrl & ENA_ETH_IO_RX_DESC_LAST_MASK);
	assert(desc[0].ctrl & ENA_ETH_IO_RX_DESC_COMP_REQ_MASK);
	assert(desc[0].req_id == 0);
	assert(desc[0].buff_addr_lo == 0x40008000U);
	assert(desc[0].buff_addr_hi == 2U);

	/* Verify software buffer tracking */
	assert(ring->buffers.rx_bufs[0].netbuf == (void *)0xCAFEBABE);
	assert(ring->buffers.rx_bufs[0].phys_addr == 0x0000000240008000ULL);
	assert(ring->buffers.rx_bufs[0].data_len == 2048);
	assert(ring->buffers.rx_bufs[0].req_id == 0);

	ena_ring_free(ring);
	printf("[PASS] test_rx_submit_one_basic passed\n");
}

static void test_rx_refill_batch(void)
{
	printf("[TEST] Running test_rx_refill_batch...\n");

	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	unsigned int refilled = 0;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);

	assert(ena_rx_refill(ring, 8, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 8);
	assert(refilled == 8);
	assert(ring->sq_tail == 8);
	assert((ring->sq_tail & (ring->sq_depth - 1)) == 0);
	assert(ring->sq_phase == 0); /* flipped phase on ring wrap */
	assert(ena_rx_free_space(ring) == 0);

	/* Further refill returns 0 (ring full) */
	assert(ena_rx_refill(ring, 8, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 0);
	assert(refilled == 0);

	ena_ring_free(ring);
	printf("[PASS] test_rx_refill_batch passed\n");
}

static void test_rx_doorbell(void)
{
	printf("[TEST] Running test_rx_doorbell...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	uint16_t req_id;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 16, 16, &ring) ==
	       0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	/* Submit 5 buffers */
	assert(ena_rx_submit_one(ring, (void *)1, 0x1000, 1500, &req_id) == 0);
	assert(ena_rx_submit_one(ring, (void *)2, 0x2000, 1500, &req_id) == 0);
	assert(ena_rx_submit_one(ring, (void *)3, 0x3000, 1500, &req_id) == 0);
	assert(ena_rx_submit_one(ring, (void *)4, 0x4000, 1500, &req_id) == 0);
	assert(ena_rx_submit_one(ring, (void *)5, 0x5000, 1500, &req_id) == 0);
	assert(ring->sq_tail == 5);

	ena_rx_doorbell(ring);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == 5);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_doorbell passed\n");
}

static void test_rx_poll_completions(void)
{
	printf("[TEST] Running test_rx_poll_completions...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[8];
	unsigned int refilled;
	int count;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	/* Populate 4 buffers */
	assert(ena_rx_refill(ring, 4, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 4);
	assert(ena_rx_free_space(ring) == 4);

	/* Mock receives 2 packets */
	mock_ena_hw_emulate_rx(&hw, ring, 2, 512, 0xABCDEF01, 0);

	count = ena_rx_poll(ring, pkts, 8, NULL);
	assert(count == 2);
	assert(pkts[0].len == 512);
	assert(pkts[0].hash == 0xABCDEF01);
	assert(pkts[0].req_id == 0);
	assert(pkts[1].len == 512);
	assert(pkts[1].hash == 0xABCDEF01);
	assert(pkts[1].req_id == 1);

	assert(ring->cq_head == 2);
	assert(ring->rx_packets == 2);
	assert(ring->rx_bytes == 1024);
	assert(ena_rx_free_space(ring) == 6); /* 2 IDs recycled */

	/* Mock receives remaining 2 packets */
	mock_ena_hw_emulate_rx(&hw, ring, 2, 1024, 0x99887766, 0);

	count = ena_rx_poll(ring, pkts, 8, NULL);
	assert(count == 2);
	assert(pkts[0].len == 1024);
	assert(pkts[0].hash == 0x99887766);
	assert(pkts[0].req_id == 2);
	assert(pkts[1].len == 1024);
	assert(pkts[1].hash == 0x99887766);
	assert(pkts[1].req_id == 3);

	assert(ring->cq_head == 4);
	assert(ring->rx_packets == 4);
	assert(ring->rx_bytes == 3072);
	assert(ena_rx_free_space(ring) == 8); /* All 4 IDs recycled */

	/* No more packets */
	assert(ena_rx_poll(ring, pkts, 8, NULL) == 0);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_poll_completions passed\n");
}

static void test_rx_checksum_and_frag_flags(void)
{
	printf("[TEST] Running test_rx_checksum_and_frag_flags...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	unsigned int refilled;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	/* Populate 3 buffers */
	assert(ena_rx_refill(ring, 3, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 3);

	/* Packet 1: Checksum checked and OK */
	mock_ena_hw_emulate_rx(&hw, ring, 1, 64, 0,
			       ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].l4_csum_checked == true);
	assert(pkts[0].l4_csum_err == false);
	assert(pkts[0].l3_csum_err == false);
	assert(pkts[0].frag == false);

	/* Packet 2: L3 & L4 Checksum error */
	mock_ena_hw_emulate_rx(
	    &hw, ring, 1, 128, 0,
	    ENA_ETH_IO_RX_CDESC_BASE_L3_CSUM_ERR_MASK |
		ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_ERR_MASK |
		ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].l3_csum_err == true);
	assert(pkts[0].l4_csum_err == true);
	assert(pkts[0].l4_csum_checked == true);
	assert(pkts[0].frag == false);

	/* Packet 3: Fragmented packet */
	mock_ena_hw_emulate_rx(&hw, ring, 1, 256, 0,
			       ENA_ETH_IO_RX_CDESC_BASE_IPV4_FRAG_MASK);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].frag == true);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_checksum_and_frag_flags passed\n");
}

static void test_rx_phase_flip_multicycle(void)
{
	printf("[TEST] Running test_rx_phase_flip_multicycle...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	unsigned int refilled;
	const struct ena_eth_io_rx_desc *desc;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 4, 4, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	/* Cycle 1: Submit 4 buffers (phase = 1) */
	assert(ena_rx_refill(ring, 4, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 4);
	assert(ring->sq_tail == 4);
	assert((ring->sq_tail & (ring->sq_depth - 1)) == 0);
	assert(ring->sq_phase == 0); /* flipped */

	/* Complete 4 packets (phase = 1) */
	mock_ena_hw_emulate_rx(&hw, ring, 4, 100, 0, 0);
	assert(ena_rx_poll(ring, pkts, 4, NULL) == 4);
	assert(ring->cq_head == 4);
	assert((ring->cq_head & (ring->cq_depth - 1)) == 0);
	assert(ring->cq_phase == 0); /* flipped */

	/* Cycle 2: Submit 4 buffers (phase = 0) */
	assert(ena_rx_refill(ring, 4, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 4);
	desc = (const struct ena_eth_io_rx_desc *)ring->sq_virt;
	assert(!(desc[0].ctrl & ENA_ETH_IO_RX_DESC_PHASE_MASK)); /* Phase 0 */
	assert(ring->sq_tail == 8);
	assert((ring->sq_tail & (ring->sq_depth - 1)) == 0);
	assert(ring->sq_phase == 1); /* flipped back to 1 */

	/* Complete 4 packets (phase = 0) */
	mock_ena_hw_emulate_rx(&hw, ring, 4, 200, 0, 0);
	assert(ena_rx_poll(ring, pkts, 4, NULL) == 4);
	assert(ring->cq_head == 8);
	assert((ring->cq_head & (ring->cq_depth - 1)) == 0);
	assert(ring->cq_phase == 1); /* flipped back to 1 */

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_phase_flip_multicycle passed\n");
}

static void test_rx_invalid_args(void)
{
	printf("[TEST] Running test_rx_invalid_args...\n");

	struct ena_adapter adapter;
	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	struct ena_rx_pkt pkts[4];
	uint16_t req_id;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 1, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);

	/* Null ring or buffer */
	assert(ena_rx_submit_one(NULL, (void *)1, 0x1000, 1500, &req_id) ==
	       -EINVAL);
	assert(ena_rx_submit_one(rx_ring, NULL, 0x1000, 1500, &req_id) ==
	       -EINVAL);

	/* Invalid length */
	assert(ena_rx_submit_one(rx_ring, (void *)1, 0x1000, 0, &req_id) ==
	       -EINVAL);
	assert(ena_rx_submit_one(rx_ring, (void *)1, 0x1000, 0x10000,
				 &req_id) == -EINVAL);

	/* Wrong ring type */
	assert(ena_rx_submit_one(tx_ring, (void *)1, 0x1000, 1500, &req_id) ==
	       -EINVAL);
	assert(ena_rx_refill(tx_ring, 4, mock_alloc_netbuf_helper, NULL,
			     NULL) == -EINVAL);
	assert(ena_rx_poll(tx_ring, pkts, 4, NULL) == -EINVAL);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);

	printf("[PASS] test_rx_invalid_args passed\n");
}

static void test_rx_multi_descriptor_flags(void)
{
	printf("[TEST] Running test_rx_multi_descriptor_flags...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	unsigned int refilled;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	assert(ena_rx_refill(ring, 2, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 2);

	/* First segment of multi-descriptor packet */
	mock_ena_hw_emulate_rx(&hw, ring, 1, 1500, 0,
			       ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].first == true);
	assert(pkts[0].last == false);

	/* Last segment of multi-descriptor packet */
	mock_ena_hw_emulate_rx(&hw, ring, 1, 500, 0,
			       ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].first == false);
	assert(pkts[0].last == true);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_multi_descriptor_flags passed\n");
}

static void test_rx_doorbell_rearm_across_wrap_and_idle(void)
{
	printf(
	    "[TEST] Running test_rx_doorbell_rearm_across_wrap_and_idle...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[8];
	unsigned int refilled;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	/* Fill the ring. The doorbell must carry the submission pointer. */
	assert(ena_rx_refill(ring, 8, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 8);
	assert(ring->sq_tail == 8);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == 8);

	/* Drain all eight, then refill across the ring wrap. The
	 * doorbell value tracks the unmasked submission pointer. */
	mock_ena_hw_emulate_rx(&hw, ring, 8, 100, 0, 0);
	assert(ena_rx_poll(ring, pkts, 8, NULL) == 8);
	assert(ena_rx_refill(ring, 8, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 8);
	assert(ring->sq_tail == 16);
	assert(ring->sq_phase == 1);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == 16);

	/* Idle: the ring is full, so no buffer can be posted. The
	 * driver must still re-publish the submission pointer, or the
	 * device never re-arms its RX fetch after the idle period.
	 * The sentinel shows whether a doorbell write happened. */
	mock_ena_hw_set_reg32(&hw, ring->sq_db_offset, 0xDEADBEEFu);
	assert(ena_rx_refill(ring, 0, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 0);
	assert(refilled == 0);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == ring->sq_tail);

	/* Resume: one completion arrives, the driver consumes it and
	 * posts the freed slot. The doorbell stays equal to the
	 * submission pointer. */
	mock_ena_hw_emulate_rx(&hw, ring, 1, 120, 0, 0);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(ena_rx_refill(ring, 1, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 1);
	assert(ring->sq_tail == 17);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == 17);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_doorbell_rearm_across_wrap_and_idle passed\n");
}

/*
 * The RX completion descriptor carries the byte offset inside the buffer
 * where the device wrote the packet data. ena_rx_poll must report it in
 * the received-packet structure, or the stack reads shifted bytes.
 * [Ticket bd0a825551]
 */
static void test_rx_poll_reports_buffer_offset(void)
{
	printf("[TEST] Running test_rx_poll_reports_buffer_offset...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	unsigned int refilled;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	assert(ena_rx_refill(ring, 2, mock_alloc_netbuf_helper, NULL,
			     &refilled) == 2);

	/* Device writes the packet 64 bytes into the buffer */
	hw.rx_cdesc_offset = 64;
	mock_ena_hw_emulate_rx(&hw, ring, 1, 512, 0, 0);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].offset == 64);
	assert(pkts[0].len == 512);

	/* A normal completion reports offset 0 */
	hw.rx_cdesc_offset = 0;
	mock_ena_hw_emulate_rx(&hw, ring, 1, 300, 0, 0);
	assert(ena_rx_poll(ring, pkts, 1, NULL) == 1);
	assert(pkts[0].offset == 0);
	assert(pkts[0].len == 300);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_poll_reports_buffer_offset passed\n");
}

/*
 * Dropping an oversized RX completion must clear req_in_flight so a
 * duplicate completion for the same req_id is rejected before reuse.
 * [Ticket 42192dd31f]
 */
static void test_rx_oversized_drop_clears_inflight(void)
{
	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	struct ena_eth_io_rx_cdesc_base *cdescs;
	unsigned int dropped = 0;
	uint16_t req_id = 0;
	int dummy_nb = 0;

	printf("[TEST] Running test_rx_oversized_drop_clears_inflight...\n");

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	assert(ena_rx_submit_one(ring, &dummy_nb, 0x200000ULL, 1024, &req_id) ==
	       0);
	assert(ring->req_in_flight[req_id] == 1);

	cdescs = (struct ena_eth_io_rx_cdesc_base *)ring->cq_virt;
	memset(&cdescs[0], 0, sizeof(cdescs[0]));
	cdescs[0].status = ena_cpu_to_le32(ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK);
	cdescs[0].length = ena_cpu_to_le16(2048);
	cdescs[0].req_id = ena_cpu_to_le16(req_id);

	assert(ena_rx_poll(ring, pkts, 4, &dropped) == 0);
	assert(dropped == 1);
	assert(ring->rx_dropped == 1);
	assert(ring->req_in_flight[req_id] == 0);
	assert(ring->free_req_count == 8);

	/* Inject a duplicate completion for the same req_id. */
	memset(&cdescs[1], 0, sizeof(cdescs[1]));
	cdescs[1].status = ena_cpu_to_le32(ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK);
	cdescs[1].length = ena_cpu_to_le16(128);
	cdescs[1].req_id = ena_cpu_to_le16(req_id);

	assert(ena_rx_poll(ring, pkts, 4, &dropped) == 0);
	assert(dropped == 0);
	assert(ring->cq_head == 2);
	assert(ring->rx_packets == 0);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_oversized_drop_clears_inflight passed\n");
}

/*
 * Verify deferred RX polling does not ring the CQ doorbell until
 * ena_rx_cq_doorbell() is called, and that ring-layer drops still
 * publish the CQ head. [Ticket 682da5b6c6]
 */
static void test_rx_poll_nokick_and_cq_doorbell(void)
{
	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_rx_pkt pkts[4];
	struct ena_eth_io_rx_cdesc_base *cdescs;
	unsigned int dropped = 0;
	uint16_t req_id = 0;
	int dummy_nb = 0;

	printf("[TEST] Running test_rx_poll_nokick_and_cq_doorbell...\n");

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	for (int i = 0; i < 3; i++)
		assert(ena_rx_submit_one(ring, &dummy_nb,
					 0x200000ULL + (uint64_t)i * 0x1000,
					 1024, &req_id) == 0);

	mock_ena_hw_emulate_rx(&hw, ring, 3, 256, 0, 0);
	ena_reg_write32(ring->cq_db, 0xDEADu);

	assert(ena_rx_poll_nokick(ring, pkts, 2, NULL) == 2);
	assert(ring->cq_head == 2);
	assert(ena_reg_read32(ring->cq_db) == 0xDEADu);

	assert(ena_rx_poll_nokick(ring, pkts, 2, NULL) == 1);
	assert(ring->cq_head == 3);
	assert(ena_reg_read32(ring->cq_db) == 0xDEADu);

	ena_rx_cq_doorbell(ring);
	assert(ena_reg_read32(ring->cq_db) == 3);

	/* A ring-layer drop advances cq_head with rcvd == 0.
	 * ena_rx_poll() must still publish the updated CQ head. */
	assert(ena_rx_submit_one(ring, &dummy_nb, 0x210000ULL, 1024, &req_id) ==
	       0);
	cdescs = (struct ena_eth_io_rx_cdesc_base *)ring->cq_virt;
	memset(&cdescs[3], 0, sizeof(cdescs[3]));
	cdescs[3].status = ena_cpu_to_le32(ENA_ETH_IO_RX_CDESC_BASE_PHASE_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_FIRST_MASK |
					   ENA_ETH_IO_RX_CDESC_BASE_LAST_MASK);
	cdescs[3].length = ena_cpu_to_le16(2048);
	cdescs[3].req_id = ena_cpu_to_le16(req_id);

	ena_reg_write32(ring->cq_db, 0xDEADu);
	assert(ena_rx_poll(ring, pkts, 4, &dropped) == 0);
	assert(dropped == 1);
	assert(ring->cq_head == 4);
	assert(ena_reg_read32(ring->cq_db) == 4);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_rx_poll_nokick_and_cq_doorbell passed\n");
}

int main(void)
{
	printf("========================================\n");
	printf("Running Unikraft ENA Phase 6 Test Suite \n");
	printf("========================================\n");

	test_rx_submit_one_basic();
	test_rx_refill_batch();
	test_rx_doorbell();
	test_rx_poll_completions();
	test_rx_checksum_and_frag_flags();
	test_rx_phase_flip_multicycle();
	test_rx_multi_descriptor_flags();
	test_rx_doorbell_rearm_across_wrap_and_idle();
	test_rx_poll_reports_buffer_offset();
	test_rx_invalid_args();
	test_rx_oversized_drop_clears_inflight();
	test_rx_poll_nokick_and_cq_doorbell();

	printf("========================================\n");
	printf("ALL PHASE 6 RX TESTS PASSED (12/12)       \n");
	printf("========================================\n");
	return 0;
}
