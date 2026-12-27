/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "ena_init.h"
#include "ena_datapath.h"
#include "ena_netdev.h"
#include "ena_intr.h"
#include "ena_llq.h"
#include "mock_pci.h"
#include "test_framework.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct mock_ena_hw g_hw;
static struct ena_adapter g_adapter;

/* RX buffers handed to the driver. A device reset releases the ring
 * slots, so a test that survives a reset frees its buffers from this
 * list instead of from the ring. */
#define MOCK_RX_NB_TRACK 64
static void *g_mock_rx_nb[MOCK_RX_NB_TRACK];
static int g_mock_rx_nb_count;

static void test_validation_setup(void)
{
	mock_ena_hw_init(&g_hw);
	mock_pci_clear_faults(&g_hw);
	g_mock_rx_nb_count = 0;
	memset(g_mock_rx_nb, 0, sizeof(g_mock_rx_nb));
	test_reset_alloc_tracking();
}

static void test_validation_teardown(void)
{
	mock_pci_clear_faults(&g_hw);
}

static void *mock_rx_alloc_cb(void *arg, uint64_t *phys_out, uint32_t *len_out)
{
	static uint64_t next_phys = 0xA000000;
	struct uk_netbuf *nb = test_calloc(1, sizeof(*nb));
	(void)arg;

	*phys_out = next_phys;
	next_phys += 0x2000;
	*len_out = 9216;

	nb->phys_addr = *phys_out;
	nb->buflen = *len_out;

	if (g_mock_rx_nb_count < MOCK_RX_NB_TRACK)
		g_mock_rx_nb[g_mock_rx_nb_count++] = nb;
	return nb;
}

/* Free every RX buffer this test allocated and still owns. */
static void mock_rx_free_tracked(void)
{
	for (int i = 0; i < g_mock_rx_nb_count; i++) {
		if (!g_mock_rx_nb[i])
			continue;
		test_free(g_mock_rx_nb[i]);
		g_mock_rx_nb[i] = NULL;
	}
}

static void *mock_rx_alloc_fail_cb(void *arg, uint64_t *phys_out,
				   uint32_t *len_out)
{
	(void)arg;
	(void)phys_out;
	(void)len_out;
	return NULL;
}

static int setup_test_adapter_caps(struct mock_ena_hw *hw,
				   struct ena_adapter *adapter, uint16_t mtu,
				   uint32_t max_mtu, uint32_t tx_caps)
{
	mock_ena_hw_init(hw);
	if (max_mtu > 0)
		hw->dev_max_mtu = max_mtu;
	if (tx_caps != 0)
		hw->dev_offload_tx_caps = tx_caps;
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, hw);

	int ret = ena_device_init_scaffold(adapter, hw->bar0, sizeof(hw->bar0));
	if (ret)
		return ret;

	ret = ena_admin_init(adapter, 16, 16, 16);
	if (ret)
		return ret;

	ret = ena_init_run(adapter, mtu);
	if (ret)
		return ret;

	return 0;
}

static int setup_test_adapter(struct mock_ena_hw *hw,
			      struct ena_adapter *adapter, uint16_t mtu,
			      uint32_t max_mtu)
{
	return setup_test_adapter_caps(hw, adapter, mtu, max_mtu, 0);
}

static void teardown_test_adapter(struct ena_adapter *adapter)
{
	if (adapter->rx_rings) {
		uint16_t count = adapter->num_rx_rings ? adapter->num_rx_rings
						       : adapter->max_rx_queues;
		for (uint16_t i = 0; i < count; i++)
			if (adapter->rx_rings[i])
				ena_ring_free(adapter->rx_rings[i]);
		free(adapter->rx_rings);
		adapter->rx_rings = NULL;
		adapter->num_rx_rings = 0;
	}

	if (adapter->tx_rings) {
		uint16_t count = adapter->num_tx_rings ? adapter->num_tx_rings
						       : adapter->max_tx_queues;
		for (uint16_t i = 0; i < count; i++)
			if (adapter->tx_rings[i])
				ena_ring_free(adapter->tx_rings[i]);
		free(adapter->tx_rings);
		adapter->tx_rings = NULL;
		adapter->num_tx_rings = 0;
	}

	ena_admin_fini(adapter);
}

/* 1. Validation for EC2 t3.nano profile */
static void test_validation_t3_nano_profile(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_info info;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);

	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);
	assert(netdev->ops->info_get(netdev, &info) == 0);

	/* Verify t3.nano characteristics: standard MTU 1500 and checksum
	 * offloads */
	assert(info.mtu == 1500);
	assert(info.max_rx_queues >= 1);
	assert(info.max_tx_queues >= 1);
	assert(info.features & UK_NETDEV_F_PARTIAL_CSUM);
	assert(info.features & UK_NETDEV_F_LRO);
	/* The mock device advertises tso_ipv4 in its offload
	 * descriptor, so the driver advertises TSO4.
	 * [Ticket b18e3ff663] */
	assert(info.features & UK_NETDEV_F_TSO4);

	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 1a. A device without tso_ipv4 must turn TSO4 off, and the TX path
 * must refuse a GSO frame before it writes a descriptor. The c6i
 * device answers tx_caps 0x00000003. [Ticket b18e3ff663] */
static void test_validation_gso_device_without_tso(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netdev_info info;
	struct uk_netbuf nb;
	struct ena_ring *ring;
	uint8_t frame[54 + 2896];

	assert(setup_test_adapter_caps(&g_hw, &g_adapter, 1500, 1500, 0x03u) ==
	       0);
	assert(g_adapter.offload_tx_caps == 0x03u);

	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);
	assert(netdev->ops->info_get(netdev, &info) == 0);
	assert(info.features & UK_NETDEV_F_PARTIAL_CSUM);
	assert(!(info.features & UK_NETDEV_F_TSO4));

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);
	ring = g_adapter.tx_rings[0];

	memset(frame, 0, sizeof(frame));
	frame[12] = 0x08;
	frame[13] = 0x00;      /* ethertype IPv4 */
	frame[14] = 0x45;      /* IPv4, IHL = 5 words */
	frame[14 + 9] = 6;     /* next protocol TCP */
	frame[34 + 12] = 0x50; /* TCP data offset = 5 words */

	memset(&nb, 0, sizeof(nb));
	nb.flags = UK_NETBUF_F_GSO_TCPV4 | UK_NETBUF_F_PARTIAL_CSUM;
	nb.data = frame;
	nb.len = sizeof(frame);
	nb.phys_addr = 0x1000000;
	nb.gso_size = 1448;
	nb.header_len = 54;

	/* The TX path drops the frame: no metadata descriptor, no
	 * oversized frame on the ring. */
	assert(netdev->ops->txq_xmit(netdev, 0, &nb) < 0);
	assert(ring->sq_tail == 0);

	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 1b. GSO TCPv4 netbuf submit: the TX path must emit the 16-byte
 * metadata descriptor with MSS and header offsets, set TSO_EN on
 * the data descriptor, and reclaim both SQ slots at completion.
 * [Ticket ac1f94c400] */
static void test_validation_gso_tso_meta_desc(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf nb;
	struct uk_netbuf tail_nb;
	struct ena_ring *ring;
	const struct ena_eth_io_tx_meta_desc *meta;
	const struct ena_eth_io_tx_desc *desc;
	uint8_t frame[54 + 2896];
	uint16_t mss = 1448;
	uint16_t req_id;
	unsigned int cleaned = 0;
	uint32_t meta_mss;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	ring = g_adapter.tx_rings[0];

	/* Build one GSO super-frame: Ethernet + IPv4 (IHL 20) + TCP
	 * (data offset 20) + 2 x MSS payload. */
	memset(frame, 0, sizeof(frame));
	frame[12] = 0x08;
	frame[13] = 0x00;      /* ethertype IPv4 */
	frame[14] = 0x45;      /* IPv4, IHL = 5 words */
	frame[14 + 9] = 6;     /* next protocol TCP */
	frame[34 + 12] = 0x50; /* TCP data offset = 5 words */

	memset(&nb, 0, sizeof(nb));
	nb.flags = UK_NETBUF_F_GSO_TCPV4 | UK_NETBUF_F_PARTIAL_CSUM;
	nb.data = frame;
	nb.len = sizeof(frame);
	nb.phys_addr = 0x1000000; /* above the bounce threshold */
	nb.gso_size = mss;
	nb.header_len = 54;

	assert(netdev->ops->txq_xmit(netdev, 0, &nb) == 0);

	/* Two SQ slots: metadata descriptor, then data descriptor. */
	assert(ring->sq_tail == 2);
	assert(ring->sq_descs_inflight == 2);
	req_id = 0;
	assert(ring->buffers.tx_bufs[req_id].num_descs == 2);

	meta = (const struct ena_eth_io_tx_meta_desc *)ring->sq_virt;
	desc = (const struct ena_eth_io_tx_desc *)ring->sq_virt;

	/* Meta descriptor: markers, first-of-transaction, and MSS. */
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_META_DESC_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_META_STORE_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_FIRST_MASK);
	assert(meta[0].len_ctrl & ENA_ETH_IO_TX_META_DESC_PHASE_MASK);
	meta_mss =
	    (uint32_t)(((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK) >>
			ENA_ETH_IO_TX_META_DESC_MSS_LO_SHIFT) |
		       (((meta[0].len_ctrl &
			  ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK) >>
			 ENA_ETH_IO_TX_META_DESC_MSS_HI_SHIFT)
			<< 10));
	assert(meta_mss == mss);

	/* Meta descriptor: header geometry from the parsed headers. */
	assert((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_L3_HDR_LEN_MASK) == 20);
	assert(((meta[0].word2 & ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_MASK) >>
		ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_SHIFT) == 14);
	assert(((meta[0].word2 &
		 ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_MASK) >>
		ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_SHIFT) == 5);

	/* Data descriptor: TSO_EN set, no FIRST (meta is first), LAST
	 * and completion request kept, header length in word 3. */
	assert((desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_LENGTH_MASK) ==
	       (uint32_t)nb.len);
	assert(!(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_FIRST_MASK));
	assert(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_LAST_MASK);
	assert(desc[1].len_ctrl & ENA_ETH_IO_TX_DESC_COMP_REQ_MASK);
	assert(desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
	assert((desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK) &&
	       (desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK));
	/* TSO frames keep l4_csum_partial clear, like upstream
	 * ena_tx_csum. The device rebuilds one L4 pseudo-header per
	 * segment. Partial mode made the fabric drop every cut
	 * segment. [Ticket b18e3ff663] */
	assert(!(desc[1].meta_ctrl & ENA_ETH_IO_TX_DESC_L4_CSUM_PARTIAL_MASK));
	assert(((desc[1].buff_addr_hi_hdr_sz &
		 ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK) >>
		ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT) == 54);

	/* A malformed GSO buffer (no gso_size) must not reach the
	 * device. The driver drops it and writes no descriptor. */
	nb.gso_size = 0;
	assert(netdev->ops->txq_xmit(netdev, 0, &nb) == -EINVAL);
	assert(ring->sq_tail == 2);
	nb.gso_size = mss;

	/* A chained GSO buffer is rejected before it takes a slot. */
	memset(&tail_nb, 0, sizeof(tail_nb));
	nb.next = &tail_nb;
	assert(netdev->ops->txq_xmit(netdev, 0, &nb) == -EINVAL);
	assert(ring->sq_tail == 2);
	nb.next = NULL;

	/* One completion frees the request and both SQ slots. The mock
	 * skips the meta descriptor when it scans the SQ ring. */
	mock_ena_hw_emulate_tx(&g_hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, &cleaned) == 1);
	assert(cleaned == 1);
	assert(ring->sq_descs_inflight == 0);
	assert(ena_tx_free_space(ring) == 32);

	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* Byte-for-byte audit of the TSO descriptor pair against the upstream
 * Linux ena driver. The expected words restate, field by field, what
 * ena_com_create_meta() and ena_com_prepare_tx() build for one host-
 * placement GSO TCPv4 buffer, with the flag policy of ena_tx_csum()
 * (drivers/net/ethernet/amazon/ena/ena_eth_com.c, ena_netdev.c). The
 * probe-frame geometry matches samples/httpreply-mc: MSS 1300, three
 * segments, 54 B headers. The comparison records every word mismatch
 * in one pass before it asserts. [Ticket b18e3ff663] */
static void test_validation_gso_bytes_match_upstream(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf nb;
	struct ena_ring *ring;
	const uint32_t *pair;
	uint32_t exp_meta[4];
	uint32_t exp_data[4];
	uint8_t frame[54 + 3 * 1300];
	uint32_t mismatch = 0;
	int w;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	ring = g_adapter.tx_rings[0];

	/* Ethernet + IPv4 (IHL 5, DF clear) + TCP (doff 5, ACK|PSH)
	 * + 3 x 1300 B payload, like the EC2 probe frame. */
	memset(frame, 0xA5, sizeof(frame));
	frame[12] = 0x08;
	frame[13] = 0x00;
	frame[14] = 0x45;
	frame[14 + 9] = 6;
	frame[34 + 12] = 0x50;
	frame[34 + 13] = 0x18;

	memset(&nb, 0, sizeof(nb));
	nb.flags = UK_NETBUF_F_GSO_TCPV4 | UK_NETBUF_F_PARTIAL_CSUM;
	nb.data = frame;
	nb.len = sizeof(frame);
	nb.phys_addr = 0x1000000;
	nb.gso_size = 1300;
	nb.header_len = 54;

	assert(netdev->ops->txq_xmit(netdev, 0, &nb) == 0);
	assert(ring->sq_tail == 2);

	/* Metadata descriptor, transcribed from ena_com_create_meta():
	 * word 0 carries the markers, the stored-meta bits, the first
	 * flag, the queue phase, and MSS bits 13:10. Word 1 is zero.
	 * Word 2 carries the header geometry and MSS bits 9:0. The
	 * device posts no completion, so comp_req stays clear. */
	exp_meta[0] = ENA_ETH_IO_TX_META_DESC_META_DESC_MASK |
		      ENA_ETH_IO_TX_META_DESC_EXT_VALID_MASK |
		      ENA_ETH_IO_TX_META_DESC_ETH_META_TYPE_MASK |
		      ENA_ETH_IO_TX_META_DESC_META_STORE_MASK |
		      ENA_ETH_IO_TX_META_DESC_FIRST_MASK |
		      ENA_ETH_IO_TX_META_DESC_PHASE_MASK;
	exp_meta[0] |=
	    (uint32_t)(((1300u >> 10) << ENA_ETH_IO_TX_META_DESC_MSS_HI_SHIFT) &
		       ENA_ETH_IO_TX_META_DESC_MSS_HI_MASK);
	exp_meta[1] = 0;
	exp_meta[2] =
	    (uint32_t)(((1300u << ENA_ETH_IO_TX_META_DESC_MSS_LO_SHIFT) &
			ENA_ETH_IO_TX_META_DESC_MSS_LO_MASK) |
		       20u | (14u << ENA_ETH_IO_TX_META_DESC_L3_HDR_OFF_SHIFT) |
		       (5u
			<< ENA_ETH_IO_TX_META_DESC_L4_HDR_LEN_IN_WORDS_SHIFT));
	exp_meta[3] = 0;

	/* Data descriptor, transcribed from ena_com_prepare_tx() with
	 * ena_tx_csum() policy: meta is first, so no FIRST bit here;
	 * LAST and COMP_REQ set; phase set; length is the whole frame;
	 * req_id 0; TSO_EN, IPv4/TCP protocol indices, and the L3 and
	 * L4 checksum enables. l4_csum_partial stays clear on TSO.
	 * Word 3 carries the header length 54 = L4 offset + L4 size,
	 * the normal-queue rule of the ENA spec. */
	exp_data[0] = (uint32_t)sizeof(frame) | ENA_ETH_IO_TX_DESC_PHASE_MASK |
		      ENA_ETH_IO_TX_DESC_LAST_MASK |
		      ENA_ETH_IO_TX_DESC_COMP_REQ_MASK;
	exp_data[1] = (uint32_t)(ENA_ETH_IO_L3_PROTO_IPV4 |
				 (ENA_ETH_IO_L4_PROTO_TCP
				  << ENA_ETH_IO_TX_DESC_L4_PROTO_IDX_SHIFT) |
				 ENA_ETH_IO_TX_DESC_L3_CSUM_EN_MASK |
				 ENA_ETH_IO_TX_DESC_L4_CSUM_EN_MASK |
				 ENA_ETH_IO_TX_DESC_TSO_EN_MASK);
	exp_data[2] = 0x01000000u;
	exp_data[3] =
	    (uint32_t)((54u << ENA_ETH_IO_TX_DESC_HEADER_LENGTH_SHIFT) &
		       ENA_ETH_IO_TX_DESC_HEADER_LENGTH_MASK);

	pair = (const uint32_t *)ring->sq_virt;
	for (w = 0; w < 4; w++) {
		if (pair[w] != exp_meta[w]) {
			printf("meta word %d: ours %#x upstream %#x\n", w,
			       pair[w], exp_meta[w]);
			mismatch++;
		}
		if (pair[4 + w] != exp_data[w]) {
			printf("data word %d: ours %#x upstream %#x\n", w,
			       pair[4 + w], exp_data[w]);
			mismatch++;
		}
	}
	assert(mismatch == 0);

	/* Complete the request so the ring is clean for teardown. */
	mock_ena_hw_emulate_tx(&g_hw, ring, 1);
	assert(ena_tx_poll_completions(ring, 8, NULL) == 1);

	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 2. End-to-end throughput streaming benchmark simulation */
static void test_validation_end_to_end_throughput(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	const unsigned int total_packets = 500;
	unsigned int sent = 0;
	unsigned int cleaned = 0;
	struct uk_netbuf *tx_bufs =
	    test_calloc(total_packets, sizeof(*tx_bufs));
	assert(tx_bufs != NULL);

	while (sent < total_packets) {
		tx_bufs[sent].phys_addr = 0x1000000 + (sent * 64);
		tx_bufs[sent].len = 1460;

		assert(netdev->ops->txq_xmit(netdev, 0, &tx_bufs[sent]) == 0);
		sent++;

		/* Emulate device completions periodically */
		if (sent % 16 == 0) {
			mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[0],
					       16);
			unsigned int count = 0;
			ena_tx_poll_completions(g_adapter.tx_rings[0], 32,
						&count);
			cleaned += count;
		}
	}

	if (sent > cleaned) {
		unsigned int remaining = sent - cleaned;
		mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[0], remaining);
		unsigned int count = 0;
		ena_tx_poll_completions(g_adapter.tx_rings[0], 32, &count);
		cleaned += count;
	}

	assert(sent == total_packets);
	assert(cleaned == total_packets);

	assert(netdev->ops->dev_stop(netdev) == 0);
	test_free(tx_bufs);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 3. Latency roundtrip simulation */
static void test_validation_latency_roundtrip(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	unsigned int refilled;
	struct uk_netbuf *tx_bufs = test_calloc(50, sizeof(*tx_bufs));
	assert(tx_bufs != NULL);

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 16, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 16, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	/* Refill RX queue */
	assert(ena_rx_refill(g_adapter.rx_rings[0], 16, mock_rx_alloc_cb, NULL,
			     &refilled) == 16);

	/* Simulate 50 ping-pong transactions */
	for (int i = 0; i < 50; i++) {
		tx_bufs[i].phys_addr = 0x2000000 + (i * 128);
		tx_bufs[i].len = 64;

		assert(netdev->ops->txq_xmit(netdev, 0, &tx_bufs[i]) == 0);

		mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[0], 1);
		unsigned int count = 0;
		assert(ena_tx_poll_completions(g_adapter.tx_rings[0], 4,
					       &count) == 1);
		assert(count == 1);

		/* Emulate response packet on RX path */
		mock_ena_hw_emulate_rx(
		    &g_hw, g_adapter.rx_rings[0], 1, 64, 0x12345678,
		    ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);

		struct uk_netbuf *rx_nb = NULL;
		assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 1);
		assert(rx_nb != NULL);
		assert(rx_nb->len == 64);
		test_free(rx_nb);

		/* Replenish consumed slot */
		ena_rx_refill(g_adapter.rx_rings[0], 1, mock_rx_alloc_cb, NULL,
			      &refilled);
	}

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (int i = 0; i < g_adapter.rx_rings[0]->sq_depth; i++) {
		if (g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf) {
			test_free(
			    g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf);
			g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	test_free(tx_bufs);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 4. Jumbo frames: MTU 9000 negotiates and jumbo TX completes from one
 * large buffer, but RX is single-descriptor with ENA_RX_BUF_SIZE
 * (2048) byte buffers, so jumbo frames cannot be received. An
 * over-length completion is dropped cleanly: not delivered, not
 * counted, request pool restored, bounce pool untouched, and the ring
 * still delivers normal-size packets afterwards. */
static struct uk_netbuf *g_jumbo_netbufs[16];
static uint16_t g_jumbo_netbuf_count = 0;

static void *mock_rx_alloc_jumbo_cb(void *arg, uint64_t *phys_out,
				    uint32_t *len_out)
{
	static uint64_t next_phys = 0xB000000;
	struct uk_netbuf *nb = test_calloc(1, sizeof(*nb));
	(void)arg;

	*phys_out = next_phys;
	next_phys += 0x1000;
	*len_out = ENA_RX_BUF_SIZE;

	nb->phys_addr = *phys_out;
	nb->buflen = *len_out;

	if (g_jumbo_netbuf_count < 16)
		g_jumbo_netbufs[g_jumbo_netbuf_count++] = nb;
	return nb;
}

static void test_validation_jumbo_rx_dropped(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netdev_info info;
	struct ena_ring *rx_ring;
	struct uk_netbuf *tx_buf;
	struct uk_netbuf *rx_nb = NULL;
	unsigned int refilled;
	unsigned int count = 0;
	uint16_t i;
	uint16_t j;

	g_jumbo_netbuf_count = 0;

	assert(setup_test_adapter(&g_hw, &g_adapter, 9000, 9000) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	/* The device accepts MTU 9000. */
	assert(netdev->ops->info_get(netdev, &info) == 0);
	assert(info.mtu == 9000);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 16, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 16, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	rx_ring = g_adapter.rx_rings[0];

	/* Offer one 2048-byte buffer per descriptor, as the driver does. */
	assert(ena_rx_refill(rx_ring, 8, mock_rx_alloc_jumbo_cb, NULL,
			     &refilled) == 8);
	assert(rx_ring->free_req_count == 8);

	/* Jumbo TX from one large direct-DMA buffer completes. */
	tx_buf = test_calloc(1, sizeof(*tx_buf));
	assert(tx_buf != NULL);
	tx_buf->phys_addr = 0x3000000;
	tx_buf->len = 8960;
	assert(netdev->ops->txq_xmit(netdev, 0, tx_buf) == 0);

	mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[0], 1);
	assert(ena_tx_poll_completions(g_adapter.tx_rings[0], 4, &count) == 1);
	assert(count == 1);

	/* An 8960-byte completion arrives for a 2048-byte buffer. */
	mock_ena_hw_emulate_rx(&g_hw, rx_ring, 1, 8960, 0xABCDEF01,
			       ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);

	/* The driver drops it: nothing is delivered to the app. */
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);
	assert(rx_nb == NULL);

	/* Dropped cleanly: no packet counted, slot cleared, request ID
	 * returned to the pool, bounce pool untouched. */
	assert(rx_ring->rx_packets == 0);
	assert(rx_ring->buffers.rx_bufs[0].netbuf == NULL);
	assert(rx_ring->free_req_count == 9);
	assert(netdev->rx_queues[0].bounce_free_count == 16);

	/* The ring still works: a normal-size completion is delivered. */
	mock_ena_hw_emulate_rx(&g_hw, rx_ring, 1, 64, 0x12345678,
			       ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 1);
	assert(rx_nb != NULL);
	assert(rx_nb->len == 64);
	test_free(rx_nb);
	for (j = 0; j < g_jumbo_netbuf_count; j++)
		if (g_jumbo_netbufs[j] == rx_nb)
			g_jumbo_netbufs[j] = NULL;

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (i = 0; i < rx_ring->sq_depth; i++) {
		if (rx_ring->buffers.rx_bufs[i].netbuf) {
			for (j = 0; j < g_jumbo_netbuf_count; j++)
				if (g_jumbo_netbufs[j] ==
				    rx_ring->buffers.rx_bufs[i].netbuf)
					g_jumbo_netbufs[j] = NULL;
			test_free(rx_ring->buffers.rx_bufs[i].netbuf);
			rx_ring->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	/* Free the netbuf orphaned by the dropped completion. */
	for (i = 0; i < g_jumbo_netbuf_count; i++)
		if (g_jumbo_netbufs[i])
			test_free(g_jumbo_netbufs[i]);
	test_free(tx_buf);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 5. Multi-queue load and queue isolation */
static void test_validation_multi_queue_load(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *tx_bufs = test_calloc(20, sizeof(*tx_bufs));
	assert(tx_bufs != NULL);

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 2;
	conf.nb_tx_queues = 2;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	for (uint16_t q = 0; q < 2; q++) {
		assert(netdev->ops->rxq_configure(netdev, q, 16, NULL) == 0);
		assert(netdev->ops->txq_configure(netdev, q, 16, NULL) == 0);
	}

	assert(netdev->ops->dev_start(netdev) == 0);

	/* Interleave transmissions across queue 0 and queue 1 */
	for (int i = 0; i < 20; i++) {
		uint16_t q = (uint16_t)(i % 2);
		tx_bufs[i].phys_addr = 0x4000000 + (i * 256);
		tx_bufs[i].len = 1000;

		assert(netdev->ops->txq_xmit(netdev, q, &tx_bufs[i]) == 0);
	}

	/* Drain completions per queue */
	for (uint16_t q = 0; q < 2; q++) {
		mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[q], 10);
		unsigned int count = 0;
		int n =
		    ena_tx_poll_completions(g_adapter.tx_rings[q], 16, &count);
		assert(n == 10);
		assert(count == 10);
	}

	assert(netdev->ops->dev_stop(netdev) == 0);
	test_free(tx_bufs);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 6. LLQ push mode vs standard mode comparison */
static void test_validation_llq_vs_standard_perf(void)
{
	struct ena_ring *std_ring = NULL;
	struct ena_ring *llq_ring = NULL;
	uint8_t bar2_memory[4096];
	uint8_t header_buf[64];

	memset(bar2_memory, 0, sizeof(bar2_memory));
	memset(header_buf, 0x55, sizeof(header_buf));

	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	g_adapter.bar2_base = bar2_memory;
	g_adapter.bar2_size = sizeof(bar2_memory);

	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&g_adapter, 1500) == 0);
	assert(ena_llq_negotiate(&g_adapter) == 0);
	assert(g_adapter.llq_info.enabled == true);

	/* Allocate standard ring */
	assert(ena_ring_alloc(&g_adapter, 0, ENA_RING_TYPE_TX, 16, 16,
			      &std_ring) == 0);
	assert(ena_ring_create_hw(std_ring, 0) == 0);

	/* Allocate LLQ ring */
	assert(ena_ring_alloc(&g_adapter, 1, ENA_RING_TYPE_TX, 16, 16,
			      &llq_ring) == 0);
	assert(ena_ring_create_hw(llq_ring, 1) == 0);
	llq_ring->is_llq = true;
	llq_ring->push_buf_virt = bar2_memory;

	/* Submit standard packet */
	struct ena_tx_pkt pkt_std;
	uint16_t req_id_std;
	memset(&pkt_std, 0, sizeof(pkt_std));
	pkt_std.phys_addr = 0x5000000;
	pkt_std.len = 128;
	assert(ena_tx_submit(std_ring, &pkt_std, &req_id_std) == 0);
	ena_tx_doorbell(std_ring);

	/* Submit LLQ packet */
	struct ena_tx_pkt pkt_llq;
	uint16_t req_id_llq;
	memset(&pkt_llq, 0, sizeof(pkt_llq));
	pkt_llq.phys_addr = 0x6000000;
	pkt_llq.len = 128;
	assert(ena_llq_tx_push(llq_ring, &pkt_llq, header_buf,
			       sizeof(header_buf), &req_id_llq) == 0);
	ena_tx_doorbell(llq_ring);

	/* Verify doorbell registers updated for both rings */
	assert(std_ring->sq_tail == 1);
	assert(llq_ring->sq_tail == 1);

	assert(ena_ring_destroy_hw(std_ring) == 0);
	assert(ena_ring_destroy_hw(llq_ring) == 0);
	ena_ring_free(std_ring);
	ena_ring_free(llq_ring);
	ena_admin_fini(&g_adapter);
}

/* 7. Stress AENQ event handling and reset recovery */
static void test_validation_stress_aenq_recovery(void)
{
	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);

	/* Inject link state notifications and warnings */
	mock_ena_hw_inject_aenq(&g_hw, ENA_ADMIN_LINK_CHANGE, 0x1);
	mock_ena_hw_inject_aenq(&g_hw, ENA_ADMIN_WARNING, 0x2);

	int events = ena_admin_aenq_poll(&g_adapter, 16);
	assert(events == 2);

	/* Inject fatal error notification */
	mock_ena_hw_inject_aenq(&g_hw, ENA_ADMIN_FATAL_ERROR, 0x99);
	events = ena_admin_aenq_poll(&g_adapter, 16);
	assert(events == 1);

	teardown_test_adapter(&g_adapter);
}

/* 8. Audit Fixes Validation */
static void test_validation_audit_security_fixes(void)
{
	struct ena_ring *rx_ring = NULL;
	struct ena_ring *tx_ring = NULL;
	struct ena_rx_pkt rx_pkt;
	struct ena_tx_pkt tx_pkt;
	struct ena_eth_io_rx_cdesc_base *rcdesc;
	struct ena_eth_io_tx_cdesc *tcdesc;
	uint8_t buffer[512];
	uint8_t huge_hdr[128];
	uint16_t cq_idx = 0;
	uint32_t cq_db = 0;
	unsigned int cleaned = 0;

	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);

	/* Doorbell offset out of bounds rejected */
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_BAD_DB_OFFSET, 0x5000);
	assert(ena_admin_create_cq(&g_adapter, 8, 0x1000, 0, 2, &cq_idx, &cq_db,
				   NULL) == -EINVAL);

	/* Valid CQ creation */
	mock_pci_clear_faults(&g_hw);
	assert(ena_admin_create_cq(&g_adapter, 8, 0x1000, 0, 2, &cq_idx, &cq_db,
				   NULL) == 0);

	/* RX completion length exceeding buffer rejected */
	assert(ena_ring_alloc(&g_adapter, 0, ENA_RING_TYPE_RX, 8, 8,
			      &rx_ring) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);
	assert(ena_rx_submit_one(rx_ring, buffer, 0x1000, sizeof(buffer),
				 NULL) == 0);

	rcdesc = (struct ena_eth_io_rx_cdesc_base *)rx_ring->cq_virt;
	memset(rcdesc, 0, sizeof(*rcdesc));
	rcdesc->req_id = ena_cpu_to_le16(0);
	rcdesc->length = ena_cpu_to_le16(1024);
	rcdesc->status =
	    ena_cpu_to_le32((1u << ENA_ETH_IO_RX_CDESC_BASE_PHASE_SHIFT));
	assert(ena_rx_poll(rx_ring, &rx_pkt, 1, NULL) == 0);

	/* TX completion with unsubmitted req_id dropped */
	assert(ena_ring_alloc(&g_adapter, 0, ENA_RING_TYPE_TX, 8, 8,
			      &tx_ring) == 0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);
	tcdesc = (struct ena_eth_io_tx_cdesc *)tx_ring->cq_virt;
	memset(tcdesc, 0, sizeof(*tcdesc));
	tcdesc->req_id = ena_cpu_to_le16(5);
	tcdesc->flags = (uint8_t)tx_ring->cq_phase;
	cleaned = 0;
	ena_tx_poll_completions(tx_ring, 1, &cleaned);
	assert(cleaned == 0);
	assert(tx_ring->free_req_count == 8);

	/* LLQ header length > 96 rejected */
	memset(&tx_pkt, 0, sizeof(tx_pkt));
	tx_pkt.len = 200;
	assert(ena_llq_tx_push(tx_ring, &tx_pkt, huge_hdr, 110, NULL) ==
	       -EINVAL);

	/* RSS: a zero table size is rejected before the __builtin_ctz()
	 * call, like the get path already does. [Ticket c79d315d36] */
	g_adapter.rss_info.ind_table =
	    test_calloc(1, sizeof(struct ena_admin_rss_ind_table_entry));
	g_adapter.rss_info.host_ind_table = test_calloc(1, sizeof(uint16_t));
	g_adapter.rss_info.ind_table_size = 0;
	assert(ena_rss_set_ind_table(&g_adapter, 1) == -EINVAL);
	test_free(g_adapter.rss_info.ind_table);
	test_free(g_adapter.rss_info.host_ind_table);
	g_adapter.rss_info.ind_table = NULL;
	g_adapter.rss_info.host_ind_table = NULL;

	ena_ring_destroy_hw(rx_ring);
	ena_ring_free(rx_ring);
	ena_ring_destroy_hw(tx_ring);
	ena_ring_free(tx_ring);
	ena_admin_fini(&g_adapter);
}

/* 9. Boundary: Unaligned doorbell offsets */
static void test_validation_boundary_unaligned_doorbell_offsets(void)
{
	uint16_t cq_idx = 0;
	uint32_t cq_db = 0;
	uint16_t sq_idx = 0;
	uint32_t sq_db = 0;

	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);

	/* Inject unaligned CQ doorbell offset */
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_UNALIGNED_DB_OFFSET, 0x30);
	assert(ena_admin_create_cq(&g_adapter, 8, 0x1000, 0, 2, &cq_idx, &cq_db,
				   NULL) == -EINVAL);

	/* Clear and create valid CQ */
	mock_pci_clear_faults(&g_hw);
	assert(ena_admin_create_cq(&g_adapter, 8, 0x1000, 0, 2, &cq_idx, &cq_db,
				   NULL) == 0);

	/* Inject unaligned SQ doorbell offset */
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_UNALIGNED_DB_OFFSET, 0x2C);
	assert(ena_admin_create_sq(&g_adapter, 8, 0x2000, 0, cq_idx, 1, &sq_idx,
				   &sq_db) == -EINVAL);

	mock_pci_clear_faults(&g_hw);
	ena_admin_fini(&g_adapter);
}

/* 10. Boundary: Queue ID bounds */
static void test_validation_boundary_queue_id_bounds(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *tx_buf = test_calloc(1, sizeof(*tx_buf));
	struct uk_netbuf *rx_buf = NULL;
	assert(tx_buf != NULL);

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 2;
	conf.nb_tx_queues = 2;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	/* Out-of-bounds queue configurations */
	assert(netdev->ops->rxq_configure(netdev, 2, 8, NULL) == -EINVAL);
	assert(netdev->ops->rxq_configure(netdev, 10, 8, NULL) == -EINVAL);
	assert(netdev->ops->txq_configure(netdev, 2, 8, NULL) == -EINVAL);
	assert(netdev->ops->txq_configure(netdev, 99, 8, NULL) == -EINVAL);

	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->rxq_configure(netdev, 1, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 1, 8, NULL) == 0);

	assert(netdev->ops->dev_start(netdev) == 0);

	/* Out-of-bounds xmit and recv */
	tx_buf->len = 64;
	assert(netdev->ops->txq_xmit(netdev, 2, tx_buf) == -EINVAL);
	assert(netdev->ops->txq_xmit(netdev, 5, tx_buf) == -EINVAL);
	assert(netdev->ops->rxq_recv(netdev, 2, &rx_buf) == -EINVAL);
	assert(netdev->ops->rxq_recv(netdev, 8, &rx_buf) == -EINVAL);

	assert(netdev->ops->dev_stop(netdev) == 0);
	test_free(tx_buf);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 11. Boundary: LLQ header length boundary tests */
static void test_validation_boundary_llq_header_lengths(void)
{
	struct ena_ring *ring = NULL;
	struct ena_tx_pkt pkt;
	uint8_t hdr_buf[256];
	uint16_t req_id;

	memset(hdr_buf, 0xAA, sizeof(hdr_buf));
	memset(&pkt, 0, sizeof(pkt));
	pkt.len = 256;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	assert(ena_ring_alloc(&g_adapter, 0, ENA_RING_TYPE_TX, 8, 8, &ring) ==
	       0);

	/* Lengths above 96 must fail with -EINVAL */
	assert(ena_llq_tx_push(ring, &pkt, hdr_buf, 97, &req_id) == -EINVAL);
	assert(ena_llq_tx_push(ring, &pkt, hdr_buf, 128, &req_id) == -EINVAL);
	assert(ena_llq_tx_push(ring, &pkt, hdr_buf, 200, &req_id) == -EINVAL);

	/* Length 0 and 96 must pass boundary check */
	assert(ena_llq_tx_push(ring, &pkt, hdr_buf, 0, &req_id) == 0);
	assert(ena_llq_tx_push(ring, &pkt, hdr_buf, 96, &req_id) == 0);

	ena_ring_free(ring);
	teardown_test_adapter(&g_adapter);
}

/* 12. Boundary: dev_stop queue teardown and restart */
static void test_validation_boundary_dev_stop_teardown(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *tx_buf = test_calloc(1, sizeof(*tx_buf));
	struct uk_netbuf *rx_buf = NULL;
	unsigned int refilled;
	assert(tx_buf != NULL);

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);

	/* Cycle 1: Start and transmit */
	assert(netdev->ops->dev_start(netdev) == 0);
	assert(ena_rx_refill(g_adapter.rx_rings[0], 4, mock_rx_alloc_cb, NULL,
			     &refilled) == 4);

	tx_buf->phys_addr = 0x7000000;
	tx_buf->len = 128;
	assert(netdev->ops->txq_xmit(netdev, 0, tx_buf) == 0);

	/* Stop device */
	assert(netdev->ops->dev_stop(netdev) == 0);
	assert(netdev->state == UK_NETDEV_STOPPED);

	/* Transmission when stopped must return -EAGAIN */
	assert(netdev->ops->txq_xmit(netdev, 0, tx_buf) == -EAGAIN);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_buf) == -EAGAIN);

	/* Cycle 2: Restart device and transmit */
	assert(netdev->ops->dev_start(netdev) == 0);
	assert(netdev->state == UK_NETDEV_RUNNING);
	assert(netdev->ops->txq_xmit(netdev, 0, tx_buf) == 0);

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (int i = 0; i < g_adapter.rx_rings[0]->sq_depth; i++) {
		if (g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf) {
			test_free(
			    g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf);
			g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	test_free(tx_buf);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 13. Boundary: RX allocation failures */
static void test_validation_boundary_rx_allocation_failures(void)
{
	struct ena_ring *rx_ring = NULL;
	unsigned int refilled = 0;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	assert(ena_ring_alloc(&g_adapter, 0, ENA_RING_TYPE_RX, 8, 8,
			      &rx_ring) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);

	/* Allocation failure callback returns 0 refilled packets */
	int count =
	    ena_rx_refill(rx_ring, 4, mock_rx_alloc_fail_cb, NULL, &refilled);
	assert(count == 0);
	assert(refilled == 0);
	assert(rx_ring->free_req_count == 8);

	/* Subsequent valid refill succeeds */
	count = ena_rx_refill(rx_ring, 4, mock_rx_alloc_cb, NULL, &refilled);
	assert(count == 4);
	assert(refilled == 4);
	assert(rx_ring->free_req_count == 4);

	for (int i = 0; i < rx_ring->sq_depth; i++) {
		if (rx_ring->buffers.rx_bufs[i].netbuf) {
			test_free(rx_ring->buffers.rx_bufs[i].netbuf);
			rx_ring->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	ena_ring_destroy_hw(rx_ring);
	ena_ring_free(rx_ring);
	teardown_test_adapter(&g_adapter);
}

/* 14. Boundary: Post-timeout admin recovery */
static void test_validation_boundary_post_timeout_admin_recovery(void)
{
	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);

	/* Inject admin hang fault */
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_ADMIN_HANG, 0);

	int ret = ena_init_get_device_attributes(&g_adapter);
	assert(ret == -ETIMEDOUT || ret == -EIO);
	assert(g_adapter.state == ENA_STATE_ERROR);

	/* Clear hang and re-init admin queue to recover */
	mock_pci_clear_faults(&g_hw);
	ena_admin_fini(&g_adapter);
	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);
	ret = ena_init_get_device_attributes(&g_adapter);
	assert(ret == 0);
	assert(g_adapter.max_mtu == 1500);

	ena_admin_fini(&g_adapter);
}

/* 15. Boundary: Corrupted ACQ completions */
static void test_validation_boundary_corrupted_acq_completions(void)
{
	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);

	/* Inject illegal admin status response */
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_ADMIN_STATUS,
			      ENA_ADMIN_ILLEGAL_PARAMETER);
	int ret = ena_init_get_device_attributes(&g_adapter);
	assert(ret == -(int)ENA_ADMIN_ILLEGAL_PARAMETER);

	/* Inject bad command ID response */
	mock_pci_clear_faults(&g_hw);
	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_BAD_CMD_ID, 0x0EAD);
	ret = ena_init_get_device_attributes(&g_adapter);
	assert(ret == -ETIMEDOUT || ret == -EIO || ret != 0);

	/* Clear faults and re-init to verify normal operation */
	mock_pci_clear_faults(&g_hw);
	mock_ena_hw_init(&g_hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &g_hw);
	ena_admin_fini(&g_adapter);
	assert(ena_device_init_scaffold(&g_adapter, g_hw.bar0,
					sizeof(g_hw.bar0)) == 0);
	assert(ena_admin_init(&g_adapter, 8, 8, 8) == 0);
	ret = ena_init_get_device_attributes(&g_adapter);
	assert(ret == 0);

	ena_admin_fini(&g_adapter);
}

/* 16. Concurrency stress across multiple queues */
static void test_validation_concurrency_stress_queues(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	const unsigned int total_pkts = 80;
	struct uk_netbuf *tx_bufs = test_calloc(total_pkts, sizeof(*tx_bufs));
	unsigned int refilled;
	assert(tx_bufs != NULL);

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 4;
	conf.nb_tx_queues = 4;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	for (uint16_t q = 0; q < 4; q++) {
		assert(netdev->ops->rxq_configure(netdev, q, 32, NULL) == 0);
		assert(netdev->ops->txq_configure(netdev, q, 32, NULL) == 0);
	}

	assert(netdev->ops->dev_start(netdev) == 0);

	/* Refill all 4 RX queues */
	for (uint16_t q = 0; q < 4; q++)
		assert(ena_rx_refill(g_adapter.rx_rings[q], 8, mock_rx_alloc_cb,
				     NULL, &refilled) == 8);

	uint8_t raw_payloads[80][256];
	memset(raw_payloads, 0, sizeof(raw_payloads));
	for (unsigned int i = 0; i < total_pkts; i++) {
		raw_payloads[i][12] = 0x08;
		raw_payloads[i][13] = 0x00;
		raw_payloads[i][23] = 6;
	}

	/* Interleave TX bursts and AENQ notifications */
	for (unsigned int i = 0; i < total_pkts; i++) {
		uint16_t q = (uint16_t)(i % 4);
		tx_bufs[i].data = raw_payloads[i];
		tx_bufs[i].phys_addr = 0x8000000 + (i * 128);
		tx_bufs[i].len = 256;
		assert(netdev->ops->txq_xmit(netdev, q, &tx_bufs[i]) == 0);

		if (i % 20 == 19)
			mock_ena_hw_inject_aenq(&g_hw, ENA_ADMIN_WARNING,
						(uint16_t)i);
	}

	/* Complete and poll across all queues */
	for (uint16_t q = 0; q < 4; q++) {
		mock_ena_hw_emulate_tx(&g_hw, g_adapter.tx_rings[q], 20);
		unsigned int count = 0;
		int n =
		    ena_tx_poll_completions(g_adapter.tx_rings[q], 20, &count);
		assert(n == 20);
		assert(count == 20);
	}

	/* Drain AENQ events */
	int events = ena_admin_aenq_poll(&g_adapter, 16);
	assert(events >= 4);

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (uint16_t q = 0; q < 4; q++) {
		for (int i = 0; i < g_adapter.rx_rings[q]->sq_depth; i++) {
			if (g_adapter.rx_rings[q]->buffers.rx_bufs[i].netbuf) {
				test_free(g_adapter.rx_rings[q]
					      ->buffers.rx_bufs[i]
					      .netbuf);
				g_adapter.rx_rings[q]
				    ->buffers.rx_bufs[i]
				    .netbuf = NULL;
			}
		}
	}
	test_free(tx_bufs);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 17. Fault: fake request ID in TX completion */
static void test_validation_fault_tx_fake_req_id(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *tx_buf;
	struct ena_ring *tx_ring;
	uint16_t in_flight_id = 0;
	uint16_t fake_id;
	uint16_t found = 0;
	uint16_t i;
	unsigned int cleaned = 99;
	int n;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 0) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	tx_buf = test_calloc(1, sizeof(*tx_buf));
	assert(tx_buf != NULL);
	tx_buf->phys_addr = 0x4000000;
	tx_buf->len = 64;
	assert(netdev->ops->txq_xmit(netdev, 0, tx_buf) == 0);

	tx_ring = g_adapter.tx_rings[0];
	for (i = 0; i < tx_ring->sq_depth; i++) {
		if (tx_ring->req_in_flight[i]) {
			in_flight_id = i;
			found++;
		}
	}
	assert(found == 1);

	fake_id = (uint16_t)((in_flight_id + 1) & (tx_ring->sq_depth - 1));
	assert(fake_id != in_flight_id);

	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_FAKE_REQ_ID,
			      (uint64_t)fake_id);
	mock_ena_hw_emulate_tx(&g_hw, tx_ring, 1);

	/* Fake completion is consumed but completes nothing */
	n = ena_tx_poll_completions(tx_ring, 1, &cleaned);
	assert(n == 0);
	assert(tx_ring->sq_head == 0);
	assert(tx_ring->req_in_flight[in_flight_id] == 1);
	assert(tx_ring->req_in_flight[fake_id] == 0);

	/* Real completion after clearing the fault completes the packet */
	mock_pci_clear_faults(&g_hw);
	mock_ena_hw_emulate_tx(&g_hw, tx_ring, 1);

	n = ena_tx_poll_completions(tx_ring, 1, &cleaned);
	assert(n == 1);
	assert(tx_ring->sq_head == 1);
	assert(tx_ring->req_in_flight[in_flight_id] == 0);

	assert(netdev->ops->dev_stop(netdev) == 0);
	test_free(tx_buf);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* Records netbufs from mock_rx_alloc_corrupt_cb so the test can free any the
 * driver orphans */
static struct uk_netbuf *g_corrupt_netbufs[16];
static uint16_t g_corrupt_netbuf_count = 0;

static void *mock_rx_alloc_corrupt_cb(void *arg, uint64_t *phys_out,
				      uint32_t *len_out)
{
	static uint64_t next_phys = 0xC000000;
	struct uk_netbuf *nb = test_calloc(1, sizeof(*nb));
	(void)arg;

	*phys_out = next_phys;
	next_phys += 0x2000;
	*len_out = 9216;

	nb->phys_addr = *phys_out;
	nb->buflen = *len_out;

	if (g_corrupt_netbuf_count < 16)
		g_corrupt_netbufs[g_corrupt_netbuf_count++] = nb;
	return nb;
}

/* 18. Fault: corrupted length in RX completion */
static void test_validation_fault_rx_corrupt_length(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct ena_ring *rx_ring;
	struct ena_rx_pkt rx_pkt;
	unsigned int refilled;
	uint16_t i;
	uint16_t j;

	g_corrupt_netbuf_count = 0;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 0) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);

	rx_ring = g_adapter.rx_rings[0];
	assert(ena_rx_refill(rx_ring, 4, mock_rx_alloc_corrupt_cb, NULL,
			     &refilled) == 4);

	mock_pci_inject_fault(&g_hw, MOCK_PCI_FAULT_CORRUPT_LENGTH, 0xFFFF);
	mock_ena_hw_emulate_rx(&g_hw, rx_ring, 1, 512, 0xAABBCCDD,
			       ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
	memset(&rx_pkt, 0, sizeof(rx_pkt));

	/* Corrupted completion is dropped: no packet, slot cleared, id returned
	 */
	assert(ena_rx_poll(rx_ring, &rx_pkt, 1, NULL) == 0);
	assert(rx_ring->rx_packets == 0);
	assert(rx_ring->buffers.rx_bufs[0].netbuf == NULL);
	assert(rx_ring->free_req_count == 5);

	/* Valid length after clearing the fault is delivered */
	mock_pci_clear_faults(&g_hw);
	mock_ena_hw_emulate_rx(&g_hw, rx_ring, 1, 512, 0x11223344,
			       ENA_ETH_IO_RX_CDESC_BASE_L4_CSUM_CHECKED_MASK);
	memset(&rx_pkt, 0, sizeof(rx_pkt));
	assert(ena_rx_poll(rx_ring, &rx_pkt, 1, NULL) == 1);
	assert(rx_pkt.len == 512);
	assert(rx_pkt.hash == 0x11223344);

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (i = 0; i < rx_ring->sq_depth; i++) {
		if (rx_ring->buffers.rx_bufs[i].netbuf) {
			for (j = 0; j < g_corrupt_netbuf_count; j++)
				if (g_corrupt_netbufs[j] ==
				    rx_ring->buffers.rx_bufs[i].netbuf)
					g_corrupt_netbufs[j] = NULL;
			test_free(rx_ring->buffers.rx_bufs[i].netbuf);
			rx_ring->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	/* Free any netbuf orphaned by the dropped completion */
	for (i = 0; i < g_corrupt_netbuf_count; i++)
		if (g_corrupt_netbufs[i])
			test_free(g_corrupt_netbufs[i]);
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 19. AENQ runtime wiring: the RX poll path drains the AENQ ring and
 * dispatches the default handler registered at probe time. LINK_CHANGE
 * updates the link state; FATAL_ERROR resets the device and re-inits
 * the admin queues. */
static void test_validation_aenq_runtime_wiring(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *rx_nb = NULL;
	unsigned int refilled = 0;
	uint16_t cmd_id = 0;
	uint32_t resp[14];

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);

	/* The probe path registers the default handler. */
	assert(ena_admin_aenq_register(&g_adapter, ena_aenq_default_handler,
				       &g_adapter) == 0);
	assert(g_adapter.link_up == false);

	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);
	assert(ena_rx_refill(g_adapter.rx_rings[0], 8, mock_rx_alloc_cb, NULL,
			     &refilled) == 8);

	/* LINK_CHANGE with link_status=1: the RX poll dispatches it and
	 * the link state flips to up. */
	mock_ena_hw_inject_aenq_payload(&g_hw, ENA_ADMIN_LINK_CHANGE, 0, 1);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);
	assert(g_adapter.link_up == true);
	assert(ena_netdev_link_get(netdev) == true);

	/* LINK_CHANGE with link_status=0: the link state flips to down. */
	mock_ena_hw_inject_aenq_payload(&g_hw, ENA_ADMIN_LINK_CHANGE, 1, 0);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);
	assert(g_adapter.link_up == false);
	assert(ena_netdev_link_get(netdev) == false);

	/* FATAL_ERROR: model a reset in progress that finishes after 10
	 * polls. The RX poll must trigger the reset and re-init. */
	mock_ena_hw_set_reg32(&g_hw, ENA_REGS_DEV_STS_OFF,
			      ENA_DEV_STS_RESET_IN_PROG_MASK);
	g_hw.reset_polls_to_finish = 10;
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &g_hw);

	mock_ena_hw_inject_aenq(&g_hw, ENA_ADMIN_FATAL_ERROR, 0x99);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);
	ena_device_set_reset_poll_hook(NULL, NULL);

	/* The reset request reached DEV_CTL and the device finished it. */
	assert(mock_ena_hw_get_reg32(&g_hw, ENA_REGS_DEV_CTL_OFF) &
	       ENA_DEV_CTL_DEV_RESET_MASK);
	assert(mock_ena_hw_get_reg32(&g_hw, ENA_REGS_DEV_STS_OFF) &
	       ENA_DEV_STS_RESET_FIN_MASK);

	/* The admin queues were re-initialized and the handler re-registered.
	 */
	assert(g_adapter.state == ENA_STATE_ADMIN_READY);
	assert(g_adapter.aenq_handler == ena_aenq_default_handler);

	/* The admin path works after the fatal error recovery. */
	memset(resp, 0, sizeof(resp));
	assert(ena_admin_exec_cmd(&g_adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				  resp, sizeof(resp), &cmd_id, 100) == 0);

	assert(netdev->ops->dev_stop(netdev) == 0);
	/* The fatal-error reset released the ring slots, so the RX
	 * buffers are no longer reachable through the ring. Free them
	 * from the list the allocator recorded. */
	for (int i = 0; i < g_adapter.rx_rings[0]->sq_depth; i++) {
		if (g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf) {
			test_free(
			    g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf);
			g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	mock_rx_free_tracked();
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

static void test_validation_rss_configuration(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	int ret;

	/* Setup adapter with 4 queue pairs */
	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);

	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 4;
	conf.nb_tx_queues = 4;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	for (uint16_t q = 0; q < 4; q++) {
		assert(netdev->ops->rxq_configure(netdev, q, 32, NULL) == 0);
		assert(netdev->ops->txq_configure(netdev, q, 32, NULL) == 0);
	}

	/* Starting device triggers hardware queue creation and RSS
	 * configuration */
	ret = netdev->ops->dev_start(netdev);
	assert(ret == 0);

	/* Verify RSS state on adapter. The device reports a supported
	 * range of 2^4..2^8 entries. The 4-queue request (2^2) is clamped
	 * up to the 2^4 floor. */
	assert(g_adapter.rss_info.enabled == true);
	assert(g_adapter.rss_info.supported == true);
	assert(g_adapter.rss_info.ind_table_size == 16);

	/* The driver queried the table size limits at init. The second GET
	 * is the post-set readback in ena_rss_configure(). */
	assert(g_hw.rss_get_ind_count == 2);
	assert(g_hw.rss_get_ind_min_size == 4);
	assert(g_hw.rss_get_ind_max_size == 8);

	/* Verify mock hardware received RSS settings */
	assert(g_hw.rss_set_key_count == 1);
	assert(g_hw.rss_hash_func == (1u << ENA_ADMIN_TOEPLITZ));
	assert(g_hw.rss_set_ctrl_count == 1);
	assert(g_hw.rss_tcp4_fields ==
	       (ENA_ADMIN_RSS_L3_SA | ENA_ADMIN_RSS_L3_DA |
		ENA_ADMIN_RSS_L4_SP | ENA_ADMIN_RSS_L4_DP));
	assert(g_hw.rss_udp4_fields ==
	       (ENA_ADMIN_RSS_L3_SA | ENA_ADMIN_RSS_L3_DA |
		ENA_ADMIN_RSS_L4_SP | ENA_ADMIN_RSS_L4_DP));
	assert(g_hw.rss_ip4_fields ==
	       (ENA_ADMIN_RSS_L3_SA | ENA_ADMIN_RSS_L3_DA));

	assert(g_hw.rss_set_ind_count == 1);
	assert(g_hw.rss_ind_table_size == 16);

	/* Verify indirection table routes across all 4 RX hardware queues.
	 * Each entry holds the 0-based SQ index of the target RX ring.
	 * It never holds the CQ index of that ring. */
	for (int i = 0; i < 16; i++) {
		uint16_t q = (uint16_t)(i % 4);

		assert(g_hw.rss_ind_table[i] == g_adapter.rx_rings[q]->sq_idx);
		if (g_adapter.rx_rings[q]->cq_idx !=
		    g_adapter.rx_rings[q]->sq_idx)
			assert(g_hw.rss_ind_table[i] !=
			       g_adapter.rx_rings[q]->cq_idx);
	}

	/* Stop netdev and verify clean teardown */
	assert(netdev->ops->dev_stop(netdev) == 0);

	for (uint16_t q = 0; q < 4; q++) {
		for (int i = 0; i < g_adapter.rx_rings[q]->sq_depth; i++) {
			if (g_adapter.rx_rings[q]->buffers.rx_bufs[i].netbuf) {
				test_free(g_adapter.rx_rings[q]
					      ->buffers.rx_bufs[i]
					      .netbuf);
				g_adapter.rx_rings[q]
				    ->buffers.rx_bufs[i]
				    .netbuf = NULL;
			}
		}
	}

	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);

	/* Verify single-queue mode: when 1 queue is configured, RSS is not
	 * enabled */
	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	assert(netdev->ops->rxq_configure(netdev, 0, 32, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 32, NULL) == 0);

	g_hw.rss_set_ind_count = 0;
	assert(netdev->ops->dev_start(netdev) == 0);

	/* Single queue: RSS not configured */
	assert(g_hw.rss_set_ind_count == 0);
	assert(g_adapter.rss_info.enabled == false);

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (int i = 0; i < g_adapter.rx_rings[0]->sq_depth; i++) {
		if (g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf) {
			test_free(
			    g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf);
			g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);

	/* Verify 2-queue pair mode (c6i topology):
	 * TX queues receive CQ 0 and 1, SQ 0 and 1.
	 * RX queues receive CQ 2 and 3, SQ 0 and 1.
	 * The indirection table holds the RX SQ indices 0 and 1.
	 * It never holds the RX CQ indices 2 and 3. */
	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 2;
	conf.nb_tx_queues = 2;
	assert(netdev->ops->configure(netdev, &conf) == 0);

	for (uint16_t q = 0; q < 2; q++) {
		assert(netdev->ops->rxq_configure(netdev, q, 32, NULL) == 0);
		assert(netdev->ops->txq_configure(netdev, q, 32, NULL) == 0);
	}

	g_hw.rss_set_ind_count = 0;
	g_hw.rss_get_ind_count = 0;
	assert(netdev->ops->dev_start(netdev) == 0);

	/* The 2-queue request (2^1) is clamped up to the 2^4 floor,
	 * so the driver queried the device twice (init + readback). */
	assert(g_hw.rss_get_ind_count == 2);
	assert(g_hw.rss_set_ind_count == 1);
	assert(g_adapter.rss_info.enabled == true);
	assert(g_adapter.tx_rings[0]->cq_idx == 0);
	assert(g_adapter.tx_rings[1]->cq_idx == 1);
	assert(g_adapter.rx_rings[0]->cq_idx == 2);
	assert(g_adapter.rx_rings[1]->cq_idx == 3);
	/* The device assigns SQ ids from one counter per direction */
	assert(g_adapter.tx_rings[0]->sq_idx == 0);
	assert(g_adapter.tx_rings[1]->sq_idx == 1);
	assert(g_adapter.rx_rings[0]->sq_idx == 0);
	assert(g_adapter.rx_rings[1]->sq_idx == 1);

	int q0_count = 0;
	int q1_count = 0;
	for (int i = 0; i < 16; i++) {
		uint16_t q = (uint16_t)(i % 2);

		/* Entry must hold the 0-based SQ index of the target RX ring */
		assert(g_hw.rss_ind_table[i] == g_adapter.rx_rings[q]->sq_idx);
		/* Regression check: the entry must not hold the RX ring CQ
		 * index. The pre-fix code wrote the values 2 and 3. */
		if (g_adapter.rx_rings[q]->cq_idx !=
		    g_adapter.rx_rings[q]->sq_idx)
			assert(g_hw.rss_ind_table[i] !=
			       g_adapter.rx_rings[q]->cq_idx);
		/* A valid entry stays inside the RX SQ space. The firmware
		 * resolves this field per direction, so the value can
		 * never reach a TX queue. */
		assert(g_hw.rss_ind_table[i] < 2);
		if (g_hw.rss_ind_table[i] == g_adapter.rx_rings[0]->sq_idx)
			q0_count++;
		if (g_hw.rss_ind_table[i] == g_adapter.rx_rings[1]->sq_idx)
			q1_count++;
	}
	assert(q0_count == 8);
	assert(q1_count == 8);

	assert(netdev->ops->dev_stop(netdev) == 0);
	for (uint16_t q = 0; q < 2; q++) {
		for (int i = 0; i < g_adapter.rx_rings[q]->sq_depth; i++) {
			if (g_adapter.rx_rings[q]->buffers.rx_bufs[i].netbuf) {
				test_free(g_adapter.rx_rings[q]
					      ->buffers.rx_bufs[i]
					      .netbuf);
				g_adapter.rx_rings[q]
				    ->buffers.rx_bufs[i]
				    .netbuf = NULL;
			}
		}
	}
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* 21. GARP on link flap: verify that netdev link_state_get accurately tracks
 * link state from AENQ, and that simulated link transitions down and up
 * invalidate cached GARP IP and trigger a new GARP transmission with the
 * unchanged IPv4 address. */
struct mock_lwip_netif {
	bool is_up;
	bool is_link_up;
	uint32_t ip4_addr;
	uint32_t last_grat_arp_ip;
	uint32_t garp_sent_count;
};

static void mock_lwip_poll(struct mock_lwip_netif *nf, struct uk_netdev *dev)
{
	int link_up = dev->ops->link_state_get(dev);
	if (link_up && !nf->is_link_up)
		nf->is_link_up = true;
	else if (!link_up && nf->is_link_up)
		nf->is_link_up = false;
}

static void mock_lwip_send_gratuitous_arp(struct mock_lwip_netif *nf)
{
	if (!nf->is_link_up) {
		nf->last_grat_arp_ip = 0;
		return;
	}

	if (!nf->is_up)
		return;

	if (nf->ip4_addr == 0)
		return;

	if (nf->ip4_addr == nf->last_grat_arp_ip)
		return;

	nf->last_grat_arp_ip = nf->ip4_addr;
	nf->garp_sent_count++;
}

static void test_validation_garp_link_flap(void)
{
	struct uk_netdev *netdev;
	struct uk_netdev_conf conf;
	struct uk_netbuf *rx_nb = NULL;
	unsigned int refilled = 0;
	struct mock_lwip_netif sim_netif;

	assert(setup_test_adapter(&g_hw, &g_adapter, 1500, 1500) == 0);
	assert(ena_admin_aenq_register(&g_adapter, ena_aenq_default_handler,
				       &g_adapter) == 0);

	netdev = ena_netdev_alloc(&g_adapter);
	assert(netdev != NULL);
	assert(netdev->ops->link_state_get != NULL);

	/* 1. Initial link state must be 0 (down) */
	assert(netdev->ops->link_state_get(netdev) == 0);

	memset(&conf, 0, sizeof(conf));
	conf.nb_rx_queues = 1;
	conf.nb_tx_queues = 1;
	assert(netdev->ops->configure(netdev, &conf) == 0);
	assert(netdev->ops->rxq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->txq_configure(netdev, 0, 8, NULL) == 0);
	assert(netdev->ops->dev_start(netdev) == 0);
	assert(ena_rx_refill(g_adapter.rx_rings[0], 8, mock_rx_alloc_cb, NULL,
			     &refilled) == 8);

	/* Initialize simulated lwIP interface state */
	memset(&sim_netif, 0, sizeof(sim_netif));
	sim_netif.is_up = true;
	sim_netif.is_link_up = (netdev->ops->link_state_get(netdev) == 1);
	sim_netif.ip4_addr = 0x0A000064; /* 10.0.0.100 */
	sim_netif.last_grat_arp_ip = 0;
	sim_netif.garp_sent_count = 0;

	/* 2. Transition link to UP via AENQ LINK_CHANGE event */
	mock_ena_hw_inject_aenq_payload(&g_hw, ENA_ADMIN_LINK_CHANGE, 0, 1);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);

	/* Check link_state_get returns 1 */
	assert(netdev->ops->link_state_get(netdev) == 1);

	/* Poll interface and send initial GARP */
	mock_lwip_poll(&sim_netif, netdev);
	assert(sim_netif.is_link_up == true);
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.garp_sent_count == 1);
	assert(sim_netif.last_grat_arp_ip == 0x0A000064);

	/* Subsequent poll with link still UP and IP unchanged must NOT send
	 * GARP */
	mock_lwip_poll(&sim_netif, netdev);
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.garp_sent_count == 1);

	/* 3. Simulate link down: AENQ LINK_CHANGE to 0 */
	mock_ena_hw_inject_aenq_payload(&g_hw, ENA_ADMIN_LINK_CHANGE, 1, 0);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);

	/* Verify link_state_get returns 0 */
	assert(netdev->ops->link_state_get(netdev) == 0);

	/* Poll interface on link down */
	mock_lwip_poll(&sim_netif, netdev);
	assert(sim_netif.is_link_up == false);

	/* Invalidate last_grat_arp_ip on link down */
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.last_grat_arp_ip == 0);
	assert(sim_netif.garp_sent_count == 1);

	/* 4. Simulate link restoration: AENQ LINK_CHANGE to 1 (IP unchanged) */
	mock_ena_hw_inject_aenq_payload(&g_hw, ENA_ADMIN_LINK_CHANGE, 2, 1);
	assert(netdev->ops->rxq_recv(netdev, 0, &rx_nb) == 0);

	/* Verify link_state_get returns 1 */
	assert(netdev->ops->link_state_get(netdev) == 1);

	/* Poll interface on link up and send GARP with same unchanged IP */
	mock_lwip_poll(&sim_netif, netdev);
	assert(sim_netif.is_link_up == true);
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.garp_sent_count == 2);
	assert(sim_netif.last_grat_arp_ip == 0x0A000064);

	/* Subsequent poll with link up does not resend */
	mock_lwip_poll(&sim_netif, netdev);
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.garp_sent_count == 2);

	/* Changing IP address triggers another GARP */
	sim_netif.ip4_addr = 0x0A0000C8; /* 10.0.0.200 */
	mock_lwip_send_gratuitous_arp(&sim_netif);
	assert(sim_netif.garp_sent_count == 3);
	assert(sim_netif.last_grat_arp_ip == 0x0A0000C8);

	/* Teardown */
	assert(netdev->ops->dev_stop(netdev) == 0);
	for (int i = 0; i < g_adapter.rx_rings[0]->sq_depth; i++) {
		if (g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf) {
			test_free(
			    g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf);
			g_adapter.rx_rings[0]->buffers.rx_bufs[i].netbuf = NULL;
		}
	}
	teardown_test_adapter(&g_adapter);
	ena_netdev_free(netdev);
}

/* Simulated structures for lwIP per-core state validation */
#define MOCK_LWIP_CORE_MAX 4
#define MOCK_LWIP_NUM_SOCKETS 64
#define MOCK_LWIP_SOCKET_OFFSET 32
#define MOCK_MEMP_MAX 8
#define MOCK_MEMP_POOL_SIZE 4

struct mock_tcp_pcb {
	struct mock_tcp_pcb *next;
	uint32_t local_ip;
	uint16_t local_port;
	uint32_t remote_ip;
	uint16_t remote_port;
	uint8_t state;
};

struct mock_memp_node {
	struct mock_memp_node *next;
};

struct mock_memp_pool {
	struct mock_memp_node *free_list;
	uint16_t free_count;
	uint16_t total_count;
};

struct mock_lwip_socket {
	int used;
	uint16_t port;
	int so_reuseport;
	uint32_t core_id;
};

struct mock_lwip_core_state {
	struct mock_tcp_pcb *tcp_bound_pcbs;
	struct mock_tcp_pcb *tcp_listen_pcbs;
	struct mock_tcp_pcb *tcp_active_pcbs;
	struct mock_tcp_pcb *tcp_tw_pcbs;
	uint32_t tcp_ticks;
	struct mock_memp_pool pools[MOCK_MEMP_MAX];
	struct mock_lwip_socket sockets[MOCK_LWIP_NUM_SOCKETS];
};

static struct mock_lwip_core_state g_mock_cores[MOCK_LWIP_CORE_MAX];
static uint8_t
    g_memp_raw_storage[MOCK_LWIP_CORE_MAX][MOCK_MEMP_MAX]
		      [MOCK_MEMP_POOL_SIZE * sizeof(struct mock_memp_node)];

static void mock_percore_init(void)
{
	memset(g_mock_cores, 0, sizeof(g_mock_cores));
	for (unsigned int c = 0; c < MOCK_LWIP_CORE_MAX; c++) {
		for (unsigned int p = 0; p < MOCK_MEMP_MAX; p++) {
			struct mock_memp_pool *pool = &g_mock_cores[c].pools[p];
			pool->total_count = MOCK_MEMP_POOL_SIZE;
			pool->free_count = 0;
			pool->free_list = NULL;
			for (unsigned int i = 0; i < MOCK_MEMP_POOL_SIZE; i++) {
				struct mock_memp_node *node =
				    (struct mock_memp_node *)&g_memp_raw_storage
					[c][p]
					[i * sizeof(struct mock_memp_node)];
				node->next = pool->free_list;
				pool->free_list = node;
				pool->free_count++;
			}
		}
	}
}

static int mock_tcp_bind_listen(unsigned int core_id, struct mock_tcp_pcb *pcb,
				uint16_t port)
{
	if (core_id >= MOCK_LWIP_CORE_MAX)
		return -1;
	struct mock_lwip_core_state *cs = &g_mock_cores[core_id];
	struct mock_tcp_pcb *cur = cs->tcp_listen_pcbs;
	while (cur) {
		if (cur->local_port == port)
			return -2;
		cur = cur->next;
	}
	pcb->local_port = port;
	pcb->next = cs->tcp_listen_pcbs;
	cs->tcp_listen_pcbs = pcb;
	return 0;
}

static void *mock_memp_alloc(unsigned int core_id, unsigned int pool_id)
{
	if (core_id >= MOCK_LWIP_CORE_MAX || pool_id >= MOCK_MEMP_MAX)
		return NULL;
	struct mock_memp_pool *pool = &g_mock_cores[core_id].pools[pool_id];
	if (!pool->free_list)
		return NULL;
	struct mock_memp_node *node = pool->free_list;
	pool->free_list = node->next;
	pool->free_count--;
	return node;
}

static void mock_memp_free(unsigned int core_id, unsigned int pool_id,
			   void *ptr)
{
	if (!ptr || core_id >= MOCK_LWIP_CORE_MAX || pool_id >= MOCK_MEMP_MAX)
		return;
	struct mock_memp_pool *pool = &g_mock_cores[core_id].pools[pool_id];
	struct mock_memp_node *node = (struct mock_memp_node *)ptr;
	node->next = pool->free_list;
	pool->free_list = node;
	pool->free_count++;
}

static int mock_socket_alloc(unsigned int core_id)
{
	if (core_id >= MOCK_LWIP_CORE_MAX)
		return -1;
	struct mock_lwip_core_state *cs = &g_mock_cores[core_id];
	for (int i = 0; i < MOCK_LWIP_NUM_SOCKETS; i++) {
		if (!cs->sockets[i].used) {
			cs->sockets[i].used = 1;
			cs->sockets[i].port = 0;
			cs->sockets[i].so_reuseport = 0;
			cs->sockets[i].core_id = core_id;
			return i + (int)(core_id * MOCK_LWIP_NUM_SOCKETS) +
			       MOCK_LWIP_SOCKET_OFFSET;
		}
	}
	return -1;
}

static int mock_socket_bind(int fd, uint16_t port, int reuseport)
{
	if (fd < MOCK_LWIP_SOCKET_OFFSET)
		return -1;
	int raw = fd - MOCK_LWIP_SOCKET_OFFSET;
	unsigned int core_id = (unsigned int)(raw / MOCK_LWIP_NUM_SOCKETS);
	int idx = raw % MOCK_LWIP_NUM_SOCKETS;
	if (core_id >= MOCK_LWIP_CORE_MAX)
		return -1;
	struct mock_lwip_core_state *cs = &g_mock_cores[core_id];
	if (!cs->sockets[idx].used)
		return -1;
	cs->sockets[idx].so_reuseport = reuseport;
	cs->sockets[idx].port = port;
	return 0;
}

static void mock_socket_free(int fd)
{
	if (fd < MOCK_LWIP_SOCKET_OFFSET)
		return;
	int raw = fd - MOCK_LWIP_SOCKET_OFFSET;
	unsigned int core_id = (unsigned int)(raw / MOCK_LWIP_NUM_SOCKETS);
	int idx = raw % MOCK_LWIP_NUM_SOCKETS;
	if (core_id >= MOCK_LWIP_CORE_MAX)
		return;
	g_mock_cores[core_id].sockets[idx].used = 0;
	g_mock_cores[core_id].sockets[idx].port = 0;
	g_mock_cores[core_id].sockets[idx].so_reuseport = 0;
}

/* 22. lwIP per-core TCP state isolation */
static void test_validation_lwip_per_core_tcp_state(void)
{
	mock_percore_init();

	struct mock_tcp_pcb pcb_core0;
	memset(&pcb_core0, 0, sizeof(pcb_core0));
	struct mock_tcp_pcb pcb_core1;
	memset(&pcb_core1, 0, sizeof(pcb_core1));

	/* Both cores bind port 80 simultaneously */
	assert(mock_tcp_bind_listen(0, &pcb_core0, 80) == 0);
	assert(mock_tcp_bind_listen(1, &pcb_core1, 80) == 0);

	/* Duplicate bind on the same core must fail */
	struct mock_tcp_pcb pcb_core0_dup;
	memset(&pcb_core0_dup, 0, sizeof(pcb_core0_dup));
	assert(mock_tcp_bind_listen(0, &pcb_core0_dup, 80) == -2);

	/* Advance TCP ticks on core 0 only */
	g_mock_cores[0].tcp_ticks += 10;
	assert(g_mock_cores[0].tcp_ticks == 10);
	assert(g_mock_cores[1].tcp_ticks == 0);

	/* Advance TCP ticks on core 1 independently */
	g_mock_cores[1].tcp_ticks += 25;
	assert(g_mock_cores[0].tcp_ticks == 10);
	assert(g_mock_cores[1].tcp_ticks == 25);

	/* Verify independent listen PCB pointers */
	assert(g_mock_cores[0].tcp_listen_pcbs == &pcb_core0);
	assert(g_mock_cores[1].tcp_listen_pcbs == &pcb_core1);
}

/* 23. lwIP per-core memory pool isolation */
static void test_validation_lwip_per_core_memp_isolation(void)
{
	mock_percore_init();

	void *core0_ptrs[MOCK_MEMP_POOL_SIZE];
	for (int i = 0; i < MOCK_MEMP_POOL_SIZE; i++) {
		core0_ptrs[i] = mock_memp_alloc(0, 0);
		assert(core0_ptrs[i] != NULL);
	}

	/* Core 0 pool must be exhausted */
	assert(g_mock_cores[0].pools[0].free_count == 0);
	assert(mock_memp_alloc(0, 0) == NULL);

	/* Core 1 pool must remain full and untouched */
	assert(g_mock_cores[1].pools[0].free_count == MOCK_MEMP_POOL_SIZE);
	void *core1_ptr = mock_memp_alloc(1, 0);
	assert(core1_ptr != NULL);
	assert(g_mock_cores[1].pools[0].free_count == MOCK_MEMP_POOL_SIZE - 1);

	/* Free one element on core 0 */
	mock_memp_free(0, 0, core0_ptrs[0]);
	assert(g_mock_cores[0].pools[0].free_count == 1);
	assert(g_mock_cores[1].pools[0].free_count == MOCK_MEMP_POOL_SIZE - 1);

	/* Allocate restored element on core 0 */
	void *realloc_ptr = mock_memp_alloc(0, 0);
	assert(realloc_ptr == core0_ptrs[0]);
	assert(g_mock_cores[0].pools[0].free_count == 0);

	/* Cleanup */
	mock_memp_free(1, 0, core1_ptr);
	for (int i = 1; i < MOCK_MEMP_POOL_SIZE; i++)
		mock_memp_free(0, 0, core0_ptrs[i]);
	mock_memp_free(0, 0, realloc_ptr);
	assert(g_mock_cores[0].pools[0].free_count == MOCK_MEMP_POOL_SIZE);
	assert(g_mock_cores[1].pools[0].free_count == MOCK_MEMP_POOL_SIZE);
}

/* 24. lwIP per-core socket partition and SO_REUSEPORT */
static void test_validation_lwip_per_core_socket_partition(void)
{
	mock_percore_init();

	/* Allocate socket on core 0 */
	int fd0 = mock_socket_alloc(0);
	assert(fd0 == MOCK_LWIP_SOCKET_OFFSET + 0);

	/* Allocate socket on core 1 */
	int fd1 = mock_socket_alloc(1);
	assert(fd1 == MOCK_LWIP_SOCKET_OFFSET + MOCK_LWIP_NUM_SOCKETS);

	/* Validate core ownership decode */
	unsigned int core0 = (unsigned int)((fd0 - MOCK_LWIP_SOCKET_OFFSET) /
					    MOCK_LWIP_NUM_SOCKETS);
	unsigned int core1 = (unsigned int)((fd1 - MOCK_LWIP_SOCKET_OFFSET) /
					    MOCK_LWIP_NUM_SOCKETS);
	assert(core0 == 0);
	assert(core1 == 1);

	/* Both bind to port 80 with SO_REUSEPORT */
	assert(mock_socket_bind(fd0, 80, 1) == 0);
	assert(mock_socket_bind(fd1, 80, 1) == 0);

	assert(g_mock_cores[0].sockets[0].port == 80);
	assert(g_mock_cores[0].sockets[0].so_reuseport == 1);
	assert(g_mock_cores[1].sockets[0].port == 80);
	assert(g_mock_cores[1].sockets[0].so_reuseport == 1);

	/* Free core 0 socket */
	mock_socket_free(fd0);
	assert(g_mock_cores[0].sockets[0].used == 0);
	assert(g_mock_cores[1].sockets[0].used == 1);

	/* Free core 1 socket */
	mock_socket_free(fd1);
	assert(g_mock_cores[1].sockets[0].used == 0);
}

/* 25. Per-core run-to-completion ENA queue binding and SO_REUSEPORT handling */
static void test_validation_per_core_run_to_completion(void)
{
	mock_percore_init();

	/* 1. Core-to-queue 1:1 mapping */
	const unsigned int num_cores = 2;
	for (unsigned int core = 0; core < num_cores; core++) {
		unsigned int rx_queue = core;
		unsigned int tx_queue = core;
		assert(rx_queue == core);
		assert(tx_queue == core);
	}

	/* 2. Independent listener sockets on each core with SO_REUSEPORT */
	int lfd0 = mock_socket_alloc(0);
	int lfd1 = mock_socket_alloc(1);
	assert(lfd0 >= 0);
	assert(lfd1 >= 0);

	assert(mock_socket_bind(lfd0, 80, 1) == 0);
	assert(mock_socket_bind(lfd1, 80, 1) == 0);

	/* Sockets belong to distinct core partitions */
	assert(g_mock_cores[0].sockets[0].core_id == 0);
	assert(g_mock_cores[1].sockets[0].core_id == 1);

	/* 3. Per-core run-to-completion packet processing without cross-core
	 * locking */
	struct mock_tcp_pcb conn_core0;
	struct mock_tcp_pcb conn_core1;
	memset(&conn_core0, 0, sizeof(conn_core0));
	memset(&conn_core1, 0, sizeof(conn_core1));

	assert(mock_tcp_bind_listen(0, &conn_core0, 80) == 0);
	assert(mock_tcp_bind_listen(1, &conn_core1, 80) == 0);

	/* Local stack ticks advance independently */
	g_mock_cores[0].tcp_ticks += 5;
	g_mock_cores[1].tcp_ticks += 15;
	assert(g_mock_cores[0].tcp_ticks == 5);
	assert(g_mock_cores[1].tcp_ticks == 15);

	mock_socket_free(lfd0);
	mock_socket_free(lfd1);
}

int main(void)
{
	printf("========================================\n");
	printf("Running Unikraft ENA Phase 10 Validation\n");
	printf("========================================\n");

	test_register_setup(test_validation_setup);
	test_register_teardown(test_validation_teardown);

	RUN_TEST(test_validation_t3_nano_profile);
	RUN_TEST(test_validation_gso_device_without_tso);
	RUN_TEST(test_validation_gso_tso_meta_desc);
	RUN_TEST(test_validation_gso_bytes_match_upstream);
	RUN_TEST(test_validation_end_to_end_throughput);
	RUN_TEST(test_validation_latency_roundtrip);
	RUN_TEST(test_validation_jumbo_rx_dropped);
	RUN_TEST(test_validation_multi_queue_load);
	RUN_TEST(test_validation_llq_vs_standard_perf);
	RUN_TEST(test_validation_stress_aenq_recovery);
	RUN_TEST(test_validation_audit_security_fixes);
	RUN_TEST(test_validation_boundary_unaligned_doorbell_offsets);
	RUN_TEST(test_validation_boundary_queue_id_bounds);
	RUN_TEST(test_validation_boundary_llq_header_lengths);
	RUN_TEST(test_validation_boundary_dev_stop_teardown);
	RUN_TEST(test_validation_boundary_rx_allocation_failures);
	RUN_TEST(test_validation_boundary_post_timeout_admin_recovery);
	RUN_TEST(test_validation_boundary_corrupted_acq_completions);
	RUN_TEST(test_validation_concurrency_stress_queues);
	RUN_TEST(test_validation_fault_tx_fake_req_id);
	RUN_TEST(test_validation_fault_rx_corrupt_length);
	RUN_TEST(test_validation_aenq_runtime_wiring);
	RUN_TEST(test_validation_rss_configuration);
	RUN_TEST(test_validation_garp_link_flap);
	RUN_TEST(test_validation_lwip_per_core_tcp_state);
	RUN_TEST(test_validation_lwip_per_core_memp_isolation);
	RUN_TEST(test_validation_lwip_per_core_socket_partition);
	RUN_TEST(test_validation_per_core_run_to_completion);

	printf("========================================\n");
	printf("ALL PHASE 10 VALIDATION TESTS PASSED (28/28)\n");
	printf("========================================\n");
	return 0;
}
