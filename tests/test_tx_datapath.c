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

static void test_tx_submit_basic(void)
{
	printf("[TEST] Running test_tx_submit_basic...\n");

	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id = 999;
	const struct ena_eth_io_tx_desc *desc;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 16, 16, &ring) ==
	       0);
	assert(ena_tx_free_space(ring) == 16);

	memset(&pkt, 0, sizeof(pkt));
	pkt.netbuf = (void *)0xDEADBEEF;
	pkt.phys_addr = 0x0000000180002000ULL;
	pkt.len = 128;

	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(req_id == 0);
	assert(ring->sq_tail == 1);
	assert(ring->tx_packets == 1);
	assert(ring->tx_bytes == 128);
	assert(ena_tx_free_space(ring) == 15);

	/* Verify descriptor fields */
	desc = (const struct ena_eth_io_tx_desc *)ring->sq_virt;
	assert((desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_LENGTH_MASK) == 128);
	assert(desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_PHASE_MASK);
	assert(desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_FIRST_MASK);
	assert(desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_LAST_MASK);
	assert(desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_COMP_REQ_MASK);
	assert(desc[0].buff_addr_lo == 0x80002000U);
	assert(desc[0].buff_addr_hi_hdr_sz == 1U);

	/* Verify software tracking buffer */
	assert(ring->buffers.tx_bufs[0].netbuf == (void *)0xDEADBEEF);
	assert(ring->buffers.tx_bufs[0].phys_addr == 0x0000000180002000ULL);
	assert(ring->buffers.tx_bufs[0].data_len == 128);
	assert(ring->buffers.tx_bufs[0].req_id == 0);

	ena_ring_free(ring);
	printf("[PASS] test_tx_submit_basic passed\n");
}

static void test_tx_submit_checksum_flags(void)
{
	printf("[TEST] Running test_tx_submit_checksum_flags...\n");

	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	const struct ena_eth_io_tx_desc *desc;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 16, 16, &ring) ==
	       0);

	/* 1. IPv4 TCP packet with checksum offload and DF */
	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x4000;
	pkt.len = 256;
	pkt.l3_proto = ENA_ETH_IO_L3_PROTO_IPV4;
	pkt.l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
	pkt.l3_csum_en = true;
	pkt.l4_csum_en = true;
	pkt.df = true;

	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	desc = &((const struct ena_eth_io_tx_desc *)ring->sq_virt)[0];

	assert((desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK) ==
	       ENA_ETH_IO_L3_PROTO_IPV4);
	assert(((desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK) >>
		ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_SHIFT) ==
	       ENA_ETH_IO_L4_PROTO_TCP);
	assert(desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK);
	assert(desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK);
	assert(desc->meta_ctrl & ENA_ETH_IO_TX_DESC_DF_MASK);

	/* 2. IPv6 UDP packet with checksum offload */
	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x5000;
	pkt.len = 512;
	pkt.l3_proto = ENA_ETH_IO_L3_PROTO_IPV6;
	pkt.l4_proto = ENA_ETH_IO_L4_PROTO_UDP;
	pkt.l4_csum_en = true;

	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	desc = &((const struct ena_eth_io_tx_desc *)ring->sq_virt)[1];

	assert((desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L3_PROTO_IDX_MASK) ==
	       ENA_ETH_IO_L3_PROTO_IPV6);
	assert(((desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_MASK) >>
		ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_SHIFT) ==
	       ENA_ETH_IO_L4_PROTO_UDP);
	assert(!(desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK));
	assert(desc->meta_ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK);

	ena_ring_free(ring);
	printf("[PASS] test_tx_submit_checksum_flags passed\n");
}

static void test_tx_queue_full(void)
{
	printf("[TEST] Running test_tx_queue_full...\n");

	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	int i;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &ring) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x1000;
	pkt.len = 64;

	for (i = 0; i < 8; i++) {
		assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
		assert(req_id == (uint16_t)i);
	}

	assert(ena_tx_free_space(ring) == 0);
	assert(ena_tx_submit(ring, &pkt, &req_id) == -EBUSY);

	ena_ring_free(ring);
	printf("[PASS] test_tx_queue_full passed\n");
}

static void test_tx_doorbell(void)
{
	printf("[TEST] Running test_tx_doorbell...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 16, 16, &ring) ==
	       0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x2000;
	pkt.len = 100;

	/* Submit 3 packets */
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ring->sq_tail == 3);

	ena_tx_doorbell(ring);
	assert(mock_ena_hw_get_reg32(&hw, ring->sq_db_offset) == 3);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_doorbell passed\n");
}

static void test_tx_poll_completions(void)
{
	printf("[TEST] Running test_tx_poll_completions...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	unsigned int cleaned = 0;
	int i;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x1000;
	pkt.len = 64;

	/* Submit 4 packets */
	for (i = 0; i < 4; i++)
		assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ena_tx_free_space(ring) == 4);

	/* Mock finishes 2 packets */
	mock_ena_hw_emulate_tx(&hw, ring, 2);

	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 2);
	assert(cleaned == 2);
	assert(ring->cq_head == 2);
	assert(ring->sq_head == 2);
	assert(ena_tx_free_space(ring) == 6);

	/* Mock finishes remaining 2 packets */
	mock_ena_hw_emulate_tx(&hw, ring, 2);

	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 2);
	assert(cleaned == 2);
	assert(ring->cq_head == 4);
	assert(ring->sq_head == 4);
	assert(ena_tx_free_space(ring) == 8);

	/* No more completions */
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 0);
	assert(cleaned == 0);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_poll_completions passed\n");
}

static void test_tx_phase_flip_wrap(void)
{
	printf("[TEST] Running test_tx_phase_flip_wrap...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	unsigned int cleaned;
	const struct ena_eth_io_tx_desc *desc;
	int i;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 4, 4, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x3000;
	pkt.len = 50;

	/* Cycle 1: Submit 4 packets (phase = 1) */
	for (i = 0; i < 4; i++)
		assert(ena_tx_submit(ring, &pkt, &req_id) == 0);

	assert(ring->sq_tail == 4);
	assert((ring->sq_tail & (ring->sq_depth - 1)) == 0);
	assert(ring->sq_phase == 0); /* flipped to 0 on wrap */

	/* Complete 4 packets */
	mock_ena_hw_emulate_tx(&hw, ring, 4);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 4);
	assert(ring->cq_head == 4);
	assert((ring->cq_head & (ring->cq_depth - 1)) == 0);
	assert(ring->cq_phase == 0); /* flipped to 0 on wrap */

	/* Cycle 2: Submit next packet with phase = 0 */
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	desc = &((const struct ena_eth_io_tx_desc *)ring->sq_virt)[0];
	assert(!(desc->len_ctrl &
		 ENA_ETH_IO_TX_DESC_PHASE_MASK)); /* Phase bit is 0 */

	/* Complete the 5th packet */
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	assert(ring->cq_head == 5);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_phase_flip_wrap passed\n");
}

static void test_tx_invalid_args(void)
{
	printf("[TEST] Running test_tx_invalid_args...\n");

	struct ena_adapter adapter;
	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;

	memset(&adapter, 0, sizeof(adapter));
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 1, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x1000;
	pkt.len = 64;

	/* Null ring or pkt */
	assert(ena_tx_submit(NULL, &pkt, &req_id) == -EINVAL);
	assert(ena_tx_submit(tx_ring, NULL, &req_id) == -EINVAL);

	/* Invalid length */
	pkt.len = 0;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == -EINVAL);
	pkt.len = 0x10000;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == -EINVAL);
	pkt.len = 64;

	/* Wrong ring type */
	assert(ena_tx_submit(rx_ring, &pkt, &req_id) == -EINVAL);
	assert(ena_tx_poll_completions(rx_ring, 8, NULL) == -EINVAL);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);

	printf("[PASS] test_tx_invalid_args passed\n");
}

/* Stand-in for a netbuf pointer. The host build never frees a netbuf,
 * so the test checks where the driver keeps the pointer, not what it
 * points at. */
static char g_foreign_netbuf[16];

static void test_tx_completion_cross_cpu_guard(void)
{
	printf("[TEST] Running test_tx_completion_cross_cpu_guard...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	unsigned int cleaned;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 3, ENA_RING_TYPE_TX, 8, 8, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);
	assert(ring->tx_owner_cpu == ENA_CPU_ID_NONE);
	assert(ring->tx_owner_warned == false);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x1000;
	pkt.len = 64;

	/* CPU 1 submits and reaps. The ring keeps one owner, so the
	 * guard stays silent. */
	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ring->tx_owner_cpu == 1);
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 1);
	assert(ring->tx_owner_warned == false);

	/* CPU 1 submits, CPU 2 reaps. The guard reports the ring once. */
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	ena_plat_set_mock_cpu_id(2);
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 1);
	assert(ring->tx_owner_warned == true);

	/* A second foreign completion does not log again. */
	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	ena_plat_set_mock_cpu_id(2);
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 1);
	assert(ring->tx_owner_warned == true);

	/* The completion path still works after the report. */
	assert(ena_tx_free_space(ring) == 8);

	/* CPU 1 sends a buffer and CPU 2 reaps it. CPU 2 must not free
	 * a buffer that belongs to CPU 1's heap, so it queues the
	 * release for CPU 1 and keeps the request out of the free pool.
	 * [Ticket b08b6c84c1] */
	pkt.netbuf = g_foreign_netbuf;
	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ena_tx_free_space(ring) == 7);
	ena_plat_set_mock_cpu_id(2);
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 1);
	assert(cleaned == 1);
	/* CPU 2 left the buffer for its owner. */
	assert(ring->tx_foreign_count == 1);
	assert(ring->tx_foreign[0].req_id == req_id);
	assert(ring->tx_foreign[0].owner_cpu == 1);
	assert(ring->buffers.tx_bufs[req_id].netbuf ==
	       (void *)g_foreign_netbuf);
	assert(ena_tx_free_space(ring) == 7);

	/* A further poll on CPU 2 still leaves the buffer alone. */
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 0);
	assert(ring->tx_foreign_count == 1);
	assert(ring->buffers.tx_bufs[req_id].netbuf ==
	       (void *)g_foreign_netbuf);

	/* CPU 1 polls again. It reclaims the buffer and returns the
	 * request ID to the pool. */
	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 0);
	assert(ring->tx_foreign_count == 0);
	assert(ring->buffers.tx_bufs[req_id].netbuf == NULL);
	assert(ena_tx_free_space(ring) == 8);

	ena_plat_set_mock_cpu_id(0);
	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_completion_cross_cpu_guard passed\n");
}

/* TSO submit: the metadata descriptor precedes the data descriptor,
 * carries MSS and header geometry, and the data descriptor
 * carries TSO_EN without the FIRST bit. [Ticket ac1f94c400] */
static void test_tx_submit_tso_meta_desc(void)
{
	printf("[TEST] Running test_tx_submit_tso_meta_desc...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	const struct ena_eth_io_tx_meta_desc *meta;
	const struct ena_eth_io_tx_desc *desc;
	uint16_t req_id;
	unsigned int cleaned = 0;
	uint32_t meta_mss;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 16, 16, &ring) ==
	       0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x0000000180002000ULL;
	pkt.len = 2950;
	pkt.l3_proto = ENA_ETH_IO_L3_PROTO_IPV4;
	pkt.l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
	pkt.l4_csum_en = true;
	pkt.l4_csum_partial = true;
	pkt.tso_en = true;
	pkt.mss = 1448;
	pkt.header_len = 54;
	pkt.l3_hdr_off = 14;
	pkt.l3_hdr_len = 20;
	pkt.l4_hdr_len_words = 5;

	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(req_id == 0);
	assert(ring->sq_tail == 2);
	assert(ring->sq_descs_inflight == 2);
	assert(ring->buffers.tx_bufs[0].num_descs == 2);
	assert(ena_tx_free_space(ring) == 14);

	meta = (const struct ena_eth_io_tx_meta_desc *)ring->sq_virt;
	desc = (const struct ena_eth_io_tx_desc *)ring->sq_virt;

	/* Word 0: markers, phase, first-of-transaction, MSS high bits */
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_META_DESC_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_META_STORE_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_FIRST_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_PHASE_MASK);

	/* Full 14-bit MSS = word 2 low bits + word 0 high bits */
	meta_mss =
	    (uint32_t)(((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK) >>
			ENA_ETH_IO_TX_META_DESC_MSS_LO_SHIFT) |
		       (((meta[0].len_ctrl &
			  ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK) >>
			 ENA_ETH_IO_TX_META_DESC_MSS_HI_SHIFT)
			<< 10));
	assert(meta_mss == 1448);

	/* Word 2: header geometry */
	assert((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK) == 20);
	assert(((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK) >>
		ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_SHIFT) == 14);
	assert(((meta[0].word2 &
		 ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK) >>
		ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_SHIFT) == 5);

	/* Data descriptor: TSO_EN set, no FIRST (meta is first), LAST
	 * and completion request kept, length, and header length in
	 * word 3. The request ID rides on the data descriptor. */
	assert(!(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_FIRST_MASK));
	assert(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_LAST_MASK);
	assert(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_COMP_REQ_MASK);
	assert((desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_LENGTH_MASK) == 2950);
	assert(desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
	/* The submit path never pairs TSO_EN with l4_csum_partial,
	 * even when the caller asks for it. The device rebuilds one L4
	 * pseudo-header per segment, so the partial seed breaks every
	 * cut segment. [Ticket b18e3ff663] */
	assert(!(desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_PARTIAL_MASK));
	assert(((desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_REQ_ID_LO_MASK) >>
		ENA_ETH_IO_TX_DESC_REQ_ID_LO_SHIFT) == 0);
	assert(((desc[1].buff_addr_hi_hdr_sz &
		 ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK) >>
		ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT) == 54);
	assert((desc[1].buff_addr_hi_hdr_sz &
		ENA_ETH_IO_TX_DESC_ADDR_HI_MASK) == 1U);
	assert(desc[1].buff_addr_lo == 0x80002000U);

	/* One completion frees the request and both SQ slots. The mock
	 * skips the meta descriptor when it scans the SQ ring. */
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	assert(cleaned == 1);
	assert(ring->sq_descs_inflight == 0);
	assert(ena_tx_free_space(ring) == 16);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_submit_tso_meta_desc passed\n");
}

/* A TSO frame needs two free SQ slots. When the ring depth cannot hold
 * a second metadata-plus-data pair, submit must return -EBUSY even
 * though request IDs are still free. [Ticket ac1f94c400] */
static void test_tx_submit_tso_slot_exhaustion(void)
{
	printf("[TEST] Running test_tx_submit_tso_slot_exhaustion...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint16_t req_id;
	unsigned int cleaned = 0;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 4, 4, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x2000;
	pkt.len = 2950;
	pkt.tso_en = true;
	pkt.mss = 1448;
	pkt.header_len = 54;
	pkt.l3_hdr_off = 14;
	pkt.l3_hdr_len = 20;
	pkt.l4_hdr_len_words = 5;

	/* Depth 4 keeps one slot clear of the device head, so only one
	 * TSO pair (2 slots) fits at a time. */
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ring->sq_descs_inflight == 2);
	assert(ena_tx_free_space(ring) == 2);

	/* A second TSO pair would need 4 of 3 usable slots: back off. */
	assert(ena_tx_submit(ring, &pkt, &req_id) == -EBUSY);
	assert(ring->sq_tail == 2);
	assert(ring->sq_descs_inflight == 2);

	/* The completion frees both slots, so the next pair fits. */
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	assert(ring->sq_descs_inflight == 0);
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);
	assert(ring->sq_tail == 4);
	assert(ring->sq_descs_inflight == 2);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_submit_tso_slot_exhaustion passed\n");
}

/* A TSO pair that straddles the SQ wrap must keep the phase bits right:
 * the metadata descriptor takes the old phase, the data descriptor the
 * flipped one. [Ticket ac1f94c400] */
static void test_tx_submit_tso_phase_wrap(void)
{
	printf("[TEST] Running test_tx_submit_tso_phase_wrap...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	const struct ena_eth_io_tx_meta_desc *meta;
	const struct ena_eth_io_tx_desc *desc;
	uint16_t req_id;
	unsigned int cleaned = 0;
	int i;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 4, 4, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&pkt, 0, sizeof(pkt));
	pkt.phys_addr = 0x3000;
	pkt.len = 64;

	/* Three plain frames fill slots 0..2. Tail sits at 3. */
	for (i = 0; i < 3; i++)
		assert(ena_tx_submit(ring, &pkt, &req_id) == 0);

	/* Complete two of them. One slot stays in flight, so the next
	 * TSO pair still fits the usable-slot budget. */
	mock_ena_hw_emulate_tx(&hw, ring, 2);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 2);
	assert(ring->sq_descs_inflight == 1);

	pkt.tso_en = true;
	pkt.mss = 1460;
	pkt.header_len = 54;
	pkt.l3_hdr_off = 14;
	pkt.l3_hdr_len = 20;
	pkt.l4_hdr_len_words = 5;
	assert(ena_tx_submit(ring, &pkt, &req_id) == 0);

	/* Meta lands on slot 3 with the old phase 1. The tail wraps
	 * between the two descriptors, so the data descriptor on slot 0
	 * carries the flipped phase 0. */
	meta = (const struct ena_eth_io_tx_meta_desc *)ring->sq_virt;
	desc = (const struct ena_eth_io_tx_desc *)ring->sq_virt;
	assert(meta[3].len_ctrl & ENA_ETH_IO_TX_META_DESC_META_DESC_MASK);
	assert(meta[3].len_ctrl & ENA_ETH_IO_TX_META_DESC_PHASE_MASK);
	assert(desc[0].meta_ctrl & ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
	assert(!(desc[0].len_ctrl & ENA_ETH_IO_TX_DESC_PHASE_MASK));

	/* Drain: the plain frame on slot 2, then the TSO pair. The mock
	 * skips the meta descriptor on slot 3. */
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	assert(ring->sq_descs_inflight == 0);
	assert(ena_tx_free_space(ring) == 4);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_submit_tso_phase_wrap passed\n");
}

/* Plain TX frames must obey the SQ descriptor budget when TSO pairs are
 * in flight. On a depth-4 ring, 1 TSO pair (2 slots) plus 2 plain frames
 * fill all 4 slots while 1 req_id is still free; a 3rd plain frame must
 * return -EBUSY instead of lapping the ring. [Ticket e456291ce8] */
static void test_tx_submit_mixed_tso_plain_budget(void)
{
	printf("[TEST] Running test_tx_submit_mixed_tso_plain_budget...\n");

	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt tso_pkt, plain_pkt;
	uint16_t req_id;
	unsigned int cleaned = 0;

	assert(setup_adapter(&hw, &adapter) == 0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 4, 4, &ring) == 0);
	assert(ena_ring_create_hw(ring, 0) == 0);

	memset(&tso_pkt, 0, sizeof(tso_pkt));
	tso_pkt.phys_addr = 0x2000;
	tso_pkt.len = 2950;
	tso_pkt.tso_en = true;
	tso_pkt.mss = 1448;
	tso_pkt.header_len = 54;
	tso_pkt.l3_hdr_off = 14;
	tso_pkt.l3_hdr_len = 20;
	tso_pkt.l4_hdr_len_words = 5;

	memset(&plain_pkt, 0, sizeof(plain_pkt));
	plain_pkt.phys_addr = 0x3000;
	plain_pkt.len = 64;

	assert(ena_tx_submit(ring, &tso_pkt, &req_id) == 0);
	assert(ring->sq_descs_inflight == 2);
	assert(ena_tx_free_space(ring) == 2);

	assert(ena_tx_submit(ring, &plain_pkt, &req_id) == 0);
	assert(ring->sq_descs_inflight == 3);
	assert(ena_tx_free_space(ring) == 1);

	assert(ena_tx_submit(ring, &plain_pkt, &req_id) == 0);
	assert(ring->sq_descs_inflight == 4);
	assert(ring->free_req_count == 1);
	assert(ena_tx_free_space(ring) == 0);

	/* All 4 SQ slots are occupied even though 1 req_id is free. */
	assert(ena_tx_submit(ring, &plain_pkt, &req_id) == -EBUSY);
	assert(ring->sq_tail == 4);
	assert(ring->sq_descs_inflight == 4);

	/* Completing the TSO pair frees 2 SQ slots so plain frames fit. */
	mock_ena_hw_emulate_tx(&hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 4, &cleaned) == 1);
	assert(ring->sq_descs_inflight == 2);
	assert(ena_tx_free_space(ring) == 2);
	assert(ena_tx_submit(ring, &plain_pkt, &req_id) == 0);

	assert(ena_ring_destroy_hw(ring) == 0);
	ena_ring_free(ring);
	ena_admin_fini(&adapter);

	printf("[PASS] test_tx_submit_mixed_tso_plain_budget passed\n");
}

int main(void)
{
	printf("========================================\n");
	printf("Running Unikraft ENA Phase 5 Test Suite \n");
	printf("========================================\n");

	test_tx_submit_basic();
	test_tx_submit_checksum_flags();
	test_tx_queue_full();
	test_tx_doorbell();
	test_tx_poll_completions();
	test_tx_phase_flip_wrap();
	test_tx_invalid_args();
	test_tx_completion_cross_cpu_guard();
	test_tx_submit_tso_meta_desc();
	test_tx_submit_tso_slot_exhaustion();
	test_tx_submit_tso_phase_wrap();
	test_tx_submit_mixed_tso_plain_budget();

	printf("========================================\n");
	printf("ALL PHASE 5 TX TESTS PASSED (12/12)      \n");
	printf("========================================\n");
	return 0;
}
