/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"
#include "mock_pci.h"

#include <assert.h>
#include <errno.h>
#ifndef __Unikraft__
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* AENQ handler that records the events it is dispatched. */
struct aenq_log {
	int count;
	uint16_t groups[8];
	uint16_t syndromes[8];
};

static int test_aenq_handler(void *arg, uint16_t group, uint16_t syndrome,
			     const struct ena_admin_aenq_entry *entry)
{
	struct aenq_log *log = (struct aenq_log *)arg;

	(void)entry;
	if (log->count < 8) {
		log->groups[log->count] = group;
		log->syndromes[log->count] = syndrome;
	}
	log->count++;
	return 0;
}

/* Ring drop callback that records the buffers it is asked to release. */
struct drop_log {
	int count;
	void *bufs[8];
};

static void test_drop_netbuf_cb(void *arg, void *netbuf)
{
	struct drop_log *log = (struct drop_log *)arg;

	if (log->count < 8)
		log->bufs[log->count] = netbuf;
	log->count++;
}

static void test_admin_init_success(void)
{
	printf("[TEST] Running test_admin_init_success...\n");

	/* Wire layout must match the 64-byte ENA entry size. */
	assert(sizeof(struct ena_admin_aq_entry) == 64);
	assert(sizeof(struct ena_admin_acq_entry) == 64);
	assert(sizeof(struct ena_admin_aenq_entry) == 64);

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));

	int ret = ena_admin_init(&adapter, 8, 8, 8);
	assert(ret == 0);
	assert(adapter.state == ENA_STATE_ADMIN_READY);
	assert(adapter.aq_base != NULL);
	assert(adapter.acq_base != NULL);
	assert(adapter.aenq_base != NULL);
	assert(adapter.aq_depth == 8);
	assert(adapter.acq_depth == 8);
	assert(adapter.aenq_depth == 8);
	assert(adapter.acq_phase == 1);
	assert(adapter.aenq_phase == 1);

	/* BAR0 base registers must hold the (identity) physical base. */
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AQ_BASE_LO_OFF) ==
	       (uint32_t)(uintptr_t)adapter.aq_base);
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AQ_BASE_HI_OFF) ==
	       (uint32_t)(((uint64_t)(uintptr_t)adapter.aq_base) >> 32));
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_ACQ_BASE_LO_OFF) ==
	       (uint32_t)(uintptr_t)adapter.acq_base);
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AENQ_BASE_LO_OFF) ==
	       (uint32_t)(uintptr_t)adapter.aenq_base);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_init_success passed\n");
}

static void test_admin_init_bad_depth(void)
{
	printf("[TEST] Running test_admin_init_bad_depth...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));

	/* 6 is not a power of two. */
	assert(ena_admin_init(&adapter, 6, 8, 8) == -EINVAL);
	/* 3 is below the minimum depth of 4. */
	assert(ena_admin_init(&adapter, 8, 8, 3) == -EINVAL);
	/* 0 is invalid. */
	assert(ena_admin_init(&adapter, 0, 8, 8) == -EINVAL);
	/* No ring must have been left allocated. */
	assert(adapter.aq_base == NULL);
	assert(adapter.acq_base == NULL);
	assert(adapter.aenq_base == NULL);
	printf("[PASS] test_admin_init_bad_depth passed\n");
}

static void test_admin_cmd_roundtrip(void)
{
	printf("[TEST] Running test_admin_cmd_roundtrip...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	uint16_t command_id = 0xFFFF;
	uint32_t resp[14];
	memset(resp, 0, sizeof(resp));

	int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				     resp, sizeof(resp), &command_id, 100);
	assert(ret == 0);
	assert(command_id == 1);
	assert(hw.last_opcode == ENA_ADMIN_GET_FEATURE);
	assert(hw.last_command_id == 1);
	/* The device fills the response with a known pattern. */
	assert(resp[0] == 0x5E5E0000u);
	assert(resp[13] == 0x5E5E000Du);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_cmd_roundtrip passed\n");
}

static void test_admin_cmd_error_status(void)
{
	printf("[TEST] Running test_admin_cmd_error_status...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	mock_ena_hw_set_admin_status(&hw, 5);

	uint16_t command_id = 0;
	int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				     NULL, 0, &command_id, 100);
	assert(ret == -5);
	assert(command_id == 1);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_cmd_error_status passed\n");
}

static void test_admin_cmd_timeout(void)
{
	printf("[TEST] Running test_admin_cmd_timeout...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	mock_ena_hw_hang_admin(&hw);

	uint16_t command_id = 0;
	int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				     NULL, 0, &command_id, 50);
	assert(ret == -ETIMEDOUT);

	/* After timeout and reset, adapter is in error state */
	assert(adapter.state == ENA_STATE_ERROR);
	ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0, NULL,
				 0, &command_id, 100);
	assert(ret == -ENODEV);

	/* Clear the hang and re-initialize admin queue; the next command must
	 * succeed. */
	mock_ena_hw_clear_admin_hang(&hw);
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0, NULL,
				 0, &command_id, 100);
	assert(ret == 0);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_cmd_timeout passed\n");
}

static void test_admin_timeout_invalidates_io_queues(void)
{
	printf("[TEST] Running test_admin_timeout_invalidates_io_queues...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&adapter, 1500) == 0);

	/* Attach one TX and one RX ring so the reset has queues to invalidate
	 */
	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);
	assert(tx_ring->hw_valid == true);
	assert(rx_ring->hw_valid == true);

	adapter.tx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.rx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring;
	adapter.num_tx_rings = 1;
	adapter.rx_rings[0] = rx_ring;
	adapter.num_rx_rings = 1;

	/* Leave a request in flight so invalidation has state to clear */
	struct ena_tx_pkt pkt;
	char pkt_data[32];
	uint16_t req_id = 0;

	memset(&pkt, 0, sizeof(pkt));
	pkt.len = sizeof(pkt_data);
	pkt.phys_addr = 0x50001000;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);
	assert(tx_ring->req_in_flight[req_id] == 1);

	/* Hang the admin queue: the command times out and the driver issues a
	 * device reset. The mock does not complete the reset, so the adapter
	 * stays in the error state. */
	mock_ena_hw_hang_admin(&hw);
	uint16_t cmd_id = 0;
	assert(ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				  NULL, 0, &cmd_id, 50) == -ETIMEDOUT);
	mock_ena_hw_clear_admin_hang(&hw);

	/* The reset destroyed the IO queues. The driver-side rings are
	 * invalid, the request pool is re-armed, and indices are zero. */
	assert(adapter.state == ENA_STATE_ERROR);
	assert(tx_ring->hw_valid == false);
	assert(rx_ring->hw_valid == false);
	assert(tx_ring->free_req_count == 8);
	assert(tx_ring->req_in_flight[req_id] == 0);
	assert(tx_ring->sq_tail == 0);
	assert(tx_ring->cq_head == 0);
	assert(tx_ring->sq_db == NULL);

	/* The data path returns a clean error instead of touching dead
	 * hardware: no submit, no completion consumed. The doorbell pointer
	 * is NULL, so ena_tx_doorbell cannot write to a dead queue. */
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == -ENODEV);
	assert(ena_rx_submit_one(rx_ring, pkt_data, 0x50001000,
				 sizeof(pkt_data), NULL) == -ENODEV);
	ena_tx_doorbell(tx_ring);
	assert(ena_tx_poll_completions(tx_ring, 8, NULL) == 0);
	{
		struct ena_rx_pkt pkts[4];
		assert(ena_rx_poll(rx_ring, pkts, 4, NULL) == 0);
	}

	/* Recovery: the reset completes (the device re-initializes its
	 * admin queue state), the admin queue is re-initialized, and the
	 * queues are re-created. The rings become valid again and
	 * transmit works. */
	hw.reset_polls_to_finish = 2;
	assert(ena_device_wait_reset_complete(&adapter, 100) == 0);
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(adapter.state == ENA_STATE_ADMIN_READY);
	/* The driver-side restart of the queues is the same one the
	 * fatal-error AENQ path runs. [Ticket f51ac5d736] */
	assert(ena_adapter_recover_io_rings(&adapter) == 0);
	assert(tx_ring->hw_valid == true);
	assert(rx_ring->hw_valid == true);
	/* Rings that are already valid are left alone, so a second call
	 * changes nothing. */
	assert(ena_adapter_recover_io_rings(&adapter) == 0);
	req_id = 0;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);
	free(adapter.tx_rings);
	free(adapter.rx_rings);
	ena_admin_fini(&adapter);
	ena_device_set_reset_poll_hook(NULL, NULL);

	printf("[PASS] test_admin_timeout_invalidates_io_queues passed\n");
}

/* A device reset drops outstanding requests without a completion. The
 * reset must release the buffers those requests still hold and clear the
 * request-ID ownership marks. [Ticket ed4a65fc89] */
static void test_admin_reset_frees_held_netbufs(void)
{
	printf("[TEST] Running test_admin_reset_frees_held_netbufs...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);

	/* The reset path walks the adapter ring arrays. */
	adapter.tx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.rx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring;
	adapter.rx_rings[0] = rx_ring;
	adapter.num_tx_rings = 1;
	adapter.num_rx_rings = 1;

	/* The drop callback is how the netdev layer returns a buffer.
	 * Record what the reset releases. */
	struct drop_log log;
	memset(&log, 0, sizeof(log));
	tx_ring->drop_netbuf_cb = test_drop_netbuf_cb;
	tx_ring->drop_netbuf_arg = &log;
	rx_ring->drop_netbuf_cb = test_drop_netbuf_cb;
	rx_ring->drop_netbuf_arg = &log;

	/* Put one TX and one RX request in flight. The driver treats the
	 * netbuf as an opaque pointer, so plain objects stand in for it. */
	char tx_nb[64];
	char rx_nb[64];
	struct ena_tx_pkt pkt;
	uint16_t tx_req = 0;
	uint16_t rx_req = 0;

	memset(&pkt, 0, sizeof(pkt));
	pkt.netbuf = tx_nb;
	pkt.len = sizeof(tx_nb);
	pkt.phys_addr = 0x50001000;
	assert(ena_tx_submit(tx_ring, &pkt, &tx_req) == 0);
	assert(ena_rx_submit_one(rx_ring, rx_nb, 0x50002000, sizeof(rx_nb),
				 &rx_req) == 0);
	assert(tx_ring->req_allocated[tx_req] == 1);
	assert(rx_ring->req_allocated[rx_req] == 1);

	/* Reset the rings, as the device reset path does. */
	ena_adapter_invalidate_io_rings(&adapter);

	/* Both buffers went through the drop callback, and the slots are
	 * empty. */
	assert(log.count == 2);
	assert(log.bufs[0] == &tx_nb || log.bufs[1] == &tx_nb);
	assert(log.bufs[0] == &rx_nb || log.bufs[1] == &rx_nb);
	assert(tx_ring->buffers.tx_bufs[tx_req].netbuf == NULL);
	assert(rx_ring->buffers.rx_bufs[rx_req].netbuf == NULL);

	/* Ownership marks and the in-flight flags are clear, and the pool
	 * is whole again, so the ids stay usable. */
	for (int i = 0; i < 8; i++) {
		assert(tx_ring->req_allocated[i] == 0);
		assert(rx_ring->req_allocated[i] == 0);
		assert(tx_ring->req_in_flight[i] == 0);
		assert(rx_ring->req_in_flight[i] == 0);
	}
	assert(tx_ring->free_req_count == 8);
	assert(rx_ring->free_req_count == 8);

	/* A released id is handed out again and its slot is free. */
	uint16_t reuse = 0;
	assert(ena_ring_req_id_alloc(tx_ring, &reuse) == 0);
	assert(ena_ring_req_id_free(tx_ring, reuse) == 0);
	assert(tx_ring->free_req_count == 8);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);
	free(adapter.tx_rings);
	free(adapter.rx_rings);
	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_reset_frees_held_netbufs passed\n");
}

/* A device reset drops the deferred buffer releases of a foreign core
 * along with the outstanding requests. The reset must clear the count
 * of those entries. A stale entry makes the next owner poll release a
 * request id that a new transmit already owns. [Ticket 858c34b035] */
static void test_admin_reset_clears_tx_foreign_frees(void)
{
	printf("[TEST] Running test_admin_reset_clears_tx_foreign_frees...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&adapter, 1500) == 0);

	struct ena_ring *tx_ring = NULL;
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);

	/* The reset path walks the adapter ring arrays. */
	adapter.tx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring;
	adapter.num_tx_rings = 1;

	/* CPU 1 sends a buffer and CPU 2 reaps it. CPU 2 leaves the
	 * buffer release for its owner, so one entry waits in the
	 * deferred array and its request id stays out of the pool. */
	struct ena_tx_pkt pkt;
	char netbuf[32];
	uint16_t req_id = 0;
	unsigned int cleaned = 0;

	memset(&pkt, 0, sizeof(pkt));
	pkt.netbuf = netbuf;
	pkt.len = sizeof(netbuf);
	pkt.phys_addr = 0x50001000;

	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);
	ena_plat_set_mock_cpu_id(2);
	mock_ena_hw_emulate_tx(&hw, tx_ring, 1);
	assert(ena_tx_poll_completions(tx_ring, 8, &cleaned) == 1);
	assert(tx_ring->tx_foreign_count == 1);
	assert(tx_ring->free_req_count == 7);

	/* The device reset runs. It re-arms the request pool, so the id
	 * in the deferred entry is free again. */
	ena_adapter_invalidate_io_rings(&adapter);
	assert(tx_ring->tx_foreign_count == 0);
	assert(tx_ring->free_req_count == 8);

	/* Recovery re-creates the queue. Clearing the completion ring
	 * leaves the poll with no completion to read, so only the
	 * deferred array can change the ring state. */
	assert(ena_adapter_recover_io_rings(&adapter) == 0);
	memset(tx_ring->cq_virt, 0,
	       (size_t)tx_ring->cq_depth * tx_ring->cq_elem_size);

	/* CPU 1 transmits again and gets the same id. The stale entry
	 * must not release it: the request is in flight. */
	ena_plat_set_mock_cpu_id(1);
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);
	assert(tx_ring->free_req_count == 7);
	assert(ena_tx_poll_completions(tx_ring, 8, &cleaned) == 0);
	assert(tx_ring->free_req_count == 7);
	assert(tx_ring->buffers.tx_bufs[req_id].netbuf == (void *)netbuf);

	ena_plat_set_mock_cpu_id(0);
	ena_ring_free(tx_ring);
	free(adapter.tx_rings);
	ena_admin_fini(&adapter);
	ena_device_set_reset_poll_hook(NULL, NULL);
	printf("[PASS] test_admin_reset_clears_tx_foreign_frees passed\n");
}

/* RX buffers handed to the recovery refill hook. The pool is static, so
 * the test leak check does not see it. */
struct test_rx_pool {
	int count;
	char buf[16][64];
};

static struct test_rx_pool s_rx_pool;

static void *test_rx_alloc_cb(void *arg, uint64_t *phys_out, uint32_t *len_out)
{
	char *b;

	(void)arg;
	if (s_rx_pool.count >= 16)
		return NULL;
	b = s_rx_pool.buf[s_rx_pool.count];
	s_rx_pool.count++;
	if (phys_out)
		*phys_out = (uint64_t)(uintptr_t)b;
	if (len_out)
		*len_out = 64u;
	return b;
}

/* A fatal-error event resets the device and deletes every IO queue. The
 * driver must re-create the queues and refill the RX buffer pool, so
 * traffic resumes without a reboot. [Ticket f51ac5d736] */
static void test_aenq_fatal_recovers_io_queues(void)
{
	printf("[TEST] Running test_aenq_fatal_recovers_io_queues...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&adapter, 1500) == 0);

	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);

	adapter.tx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.rx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring;
	adapter.num_tx_rings = 1;
	adapter.rx_rings[0] = rx_ring;
	adapter.num_rx_rings = 1;

	/* The netdev layer owns the RX allocator. The test plays that part
	 * through the refill hook stored on the ring. */
	memset(&s_rx_pool, 0, sizeof(s_rx_pool));
	rx_ring->refill_netbuf = test_rx_alloc_cb;
	rx_ring->refill_arg = NULL;
	assert(ena_rx_refill(rx_ring, 4, test_rx_alloc_cb, NULL, NULL) == 4);
	assert(rx_ring->free_req_count == 4);

	/* Traffic runs before the event. */
	struct ena_tx_pkt pkt;
	char pkt_data[32];
	uint16_t req_id = 0;

	memset(&pkt, 0, sizeof(pkt));
	pkt.len = sizeof(pkt_data);
	pkt.phys_addr = 0x50001000;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);

	/* The default handler owns fatal-error recovery. */
	assert(ena_admin_aenq_register(&adapter, ena_aenq_default_handler,
				       &adapter) == 0);

	/* The device finishes its reset on the first poll. */
	hw.reset_polls_to_finish = 1;

	/* Recovery re-applies the device features after it re-creates the
	 * queues, so the last admin command is not a queue command. Count
	 * the created queues instead, so the check does not depend on the
	 * order of the recovery steps. */
	uint32_t sq_before = hw.sq_created_count;
	uint32_t cq_before = hw.cq_created_count;

	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_FATAL_ERROR, 0);
	assert(ena_admin_aenq_poll(&adapter, 4) == 1);

	/* The reset ran, and the driver re-created both queues. */
	assert(hw.reset_polls >= 1);
	assert(tx_ring->hw_valid == true);
	assert(rx_ring->hw_valid == true);
	assert(tx_ring->sq_db != NULL);
	assert(rx_ring->sq_db != NULL);
	assert(hw.sq_created_count == sq_before + 2);
	assert(hw.cq_created_count == cq_before + 2);

	/* The RX buffer pool of queue 0 is refilled: seven buffers for a
	 * ring of eight slots, the same depth the start path posts. The
	 * pool also holds the four buffers posted before the reset. */
	assert(s_rx_pool.count == 11);
	assert(rx_ring->free_req_count == 1);
	assert(rx_ring->req_allocated[0] == 1);

	/* The handler is registered again, so later events still arrive. */
	assert(adapter.aenq_handler == ena_aenq_default_handler);

	/* Traffic resumes without a reboot. */
	req_id = 0;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);
	free(adapter.tx_rings);
	free(adapter.rx_rings);
	ena_admin_fini(&adapter);
	ena_device_set_reset_poll_hook(NULL, NULL);

	printf("[PASS] test_aenq_fatal_recovers_io_queues passed\n");
}

/* A fatal-error reset clears the feature settings of the device. The
 * recovery must send them again, or the recovered queues run with the
 * device defaults. [Ticket 775997c726] */
static void test_aenq_fatal_reapplies_device_features(void)
{
	printf("[TEST] Running test_aenq_fatal_reapplies_device_features...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&adapter, 1500) == 0);

	/* Bring-up set the MTU and read the MAC address. */
	assert(hw.negotiated_mtu == 1500);
	assert(hw.attrs_read == 1);
	assert(memcmp(adapter.mac_addr, hw.dev_mac, 6) == 0);

	/* Two RX queues, so recovery also has to re-apply RSS. The mock
	 * rejects an indirection table that names an RX queue the device
	 * has not created, so this also checks the order of the steps. */
	struct ena_ring *tx_ring[2] = {NULL, NULL};
	struct ena_ring *rx_ring[2] = {NULL, NULL};

	for (int q = 0; q < 2; q++) {
		assert(ena_ring_alloc(&adapter, (uint16_t)q, ENA_RING_TYPE_TX,
				      8, 8, &tx_ring[q]) == 0);
		assert(ena_ring_alloc(&adapter, (uint16_t)q, ENA_RING_TYPE_RX,
				      8, 8, &rx_ring[q]) == 0);
		assert(ena_ring_create_hw(tx_ring[q], 0) == 0);
		assert(ena_ring_create_hw(rx_ring[q], 0) == 0);
	}
	adapter.tx_rings = calloc(2, sizeof(struct ena_ring *));
	adapter.rx_rings = calloc(2, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring[0];
	adapter.tx_rings[1] = tx_ring[1];
	adapter.rx_rings[0] = rx_ring[0];
	adapter.rx_rings[1] = rx_ring[1];
	adapter.num_tx_rings = 2;
	adapter.num_rx_rings = 2;

	/* The device reports a new MAC address after the reset. Only a
	 * fresh attributes read brings the driver cache back in line. */
	hw.dev_mac[5] = 0x99;

	/* The default handler owns fatal-error recovery. */
	assert(ena_admin_aenq_register(&adapter, ena_aenq_default_handler,
				       &adapter) == 0);
	hw.reset_polls_to_finish = 1;
	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_FATAL_ERROR, 0);
	assert(ena_admin_aenq_poll(&adapter, 4) == 1);

	/* The reset cleared the settings. The recovery re-read the device
	 * attributes and set the MTU again. */
	assert(tx_ring[0]->hw_valid == true);
	assert(rx_ring[1]->hw_valid == true);
	assert(hw.attrs_read == 1);
	assert(hw.negotiated_mtu == 1500);
	assert(adapter.mtu == 1500);
	assert(memcmp(adapter.mac_addr, hw.dev_mac, 6) == 0);

	/* RSS is programmed again over the re-created queues. The table
	 * names the queue ids the device assigned when recovery created
	 * them. */
	assert(hw.rss_set_ind_count == 1);
	assert(hw.rss_ind_table_size >= 2);
	assert(hw.rss_ind_table[0] == rx_ring[0]->sq_idx);
	assert(hw.rss_ind_table[1] == rx_ring[1]->sq_idx);

	ena_rss_fini(&adapter);
	for (int q = 0; q < 2; q++) {
		ena_ring_free(tx_ring[q]);
		ena_ring_free(rx_ring[q]);
	}
	free(adapter.tx_rings);
	free(adapter.rx_rings);
	ena_admin_fini(&adapter);
	ena_device_set_reset_poll_hook(NULL, NULL);
	printf("[PASS] test_aenq_fatal_reapplies_device_features passed\n");
}

#ifndef __Unikraft__
/* One timed-out admin command, run in a worker so the caller can tell a slow
 * path from a stuck one. */
struct timeout_run {
	struct ena_adapter *adapter;
	int ret;
	volatile int done;
};

static void *timeout_cmd_worker(void *arg)
{
	struct timeout_run *run = (struct timeout_run *)arg;
	uint16_t command_id = 0;

	run->ret = ena_admin_exec_cmd(run->adapter, ENA_ADMIN_GET_FEATURE, NULL,
				      0, NULL, 0, &command_id, 50);
	run->done = 1;
	return NULL;
}

/* An admin command that times out must reset the device and rebuild what the
 * reset cleared: the admin queues, the AENQ groups, and the IO queues. The
 * old code restored the AENQ groups while it held the non-recursive admin
 * lock, so it never returned, and it left the IO queues deleted.
 * [Ticket 2d9483d1f0] [Ticket 59b0ba7409] */
static void test_admin_timeout_recovers_after_reset(void)
{
	printf("[TEST] Running test_admin_timeout_recovers_after_reset...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_set_reset_poll_hook(mock_ena_hw_reset_poll_hook, &hw);

	/* Report AENQ groups, so bring-up enables them and recovery has
	 * something to restore. */
	hw.dev_supported_features |= (1u << ENA_ADMIN_AENQ_CONFIG);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_init_run(&adapter, 1500) == 0);

	/* Bring-up enabled the event groups. */
	assert(adapter.aenq_enabled_groups != 0);
	assert(hw.aenq_set_count == 1);

	struct ena_ring *tx_ring = NULL;
	struct ena_ring *rx_ring = NULL;
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_TX, 8, 8, &tx_ring) ==
	       0);
	assert(ena_ring_alloc(&adapter, 0, ENA_RING_TYPE_RX, 8, 8, &rx_ring) ==
	       0);
	assert(ena_ring_create_hw(tx_ring, 0) == 0);
	assert(ena_ring_create_hw(rx_ring, 0) == 0);

	adapter.tx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.rx_rings = calloc(1, sizeof(struct ena_ring *));
	adapter.tx_rings[0] = tx_ring;
	adapter.num_tx_rings = 1;
	adapter.rx_rings[0] = rx_ring;
	adapter.num_rx_rings = 1;

	memset(&s_rx_pool, 0, sizeof(s_rx_pool));
	rx_ring->refill_netbuf = test_rx_alloc_cb;
	rx_ring->refill_arg = NULL;

	assert(ena_admin_aenq_register(&adapter, ena_aenq_default_handler,
				       &adapter) == 0);

	struct ena_tx_pkt pkt;
	char pkt_data[32];
	uint16_t req_id = 0;

	memset(&pkt, 0, sizeof(pkt));
	pkt.len = sizeof(pkt_data);
	pkt.phys_addr = 0x50001000;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);

	/* The device finishes its reset on the first poll and answers again
	 * afterwards. */
	hw.reset_polls_to_finish = 1;

	uint32_t sq_before = hw.sq_created_count;
	uint32_t cq_before = hw.cq_created_count;
	uint32_t aenq_before = hw.aenq_set_count;

	/* Stop the device from answering, then run one command. Recovery runs
	 * inside that call. */
	mock_ena_hw_hang_admin(&hw);

	struct timeout_run run;
	pthread_t worker;

	memset(&run, 0, sizeof(run));
	run.adapter = &adapter;
	assert(pthread_create(&worker, NULL, timeout_cmd_worker, &run) == 0);

	/* Wait a bounded time. The old code spun on the admin lock forever,
	 * so this is the check that turns the deadlock into a failure. */
	for (int waited = 0; !run.done && waited < 1000; waited++) {
		struct timespec nap = {0, 10 * 1000 * 1000}; /* 10 ms */

		nanosleep(&nap, NULL);
	}
	assert(run.done == 1);
	assert(pthread_join(worker, NULL) == 0);

	/* The command still reports its own failure. */
	assert(run.ret == -ETIMEDOUT);

	/* No lock is left held, and the recovery guard is clear. */
	assert(adapter.admin_lock == 0);
	assert(adapter.recover_active == 0);

	/* The device was reset and the admin queues were rebuilt. */
	assert(hw.reset_polls >= 1);
	assert(adapter.state == ENA_STATE_ADMIN_READY);
	assert(adapter.aq_base != NULL);

	/* The AENQ groups were sent again. [Ticket 2d9483d1f0] */
	assert(hw.aenq_set_count >= aenq_before + 1);
	assert(hw.aenq_enabled_groups == adapter.aenq_enabled_groups);

	/* The IO queues exist again, and the handler is registered for later
	 * events. [Ticket 59b0ba7409] */
	assert(tx_ring->hw_valid == true);
	assert(rx_ring->hw_valid == true);
	assert(tx_ring->sq_db != NULL);
	assert(hw.sq_created_count == sq_before + 2);
	assert(hw.cq_created_count == cq_before + 2);
	assert(adapter.aenq_handler == ena_aenq_default_handler);

	/* The reset cleared the device settings, and recovery sent them
	 * again. */
	assert(hw.attrs_read == 1);
	assert(hw.negotiated_mtu == 1500);

	/* RX queue 0 is refilled, so receive can run. */
	assert(rx_ring->free_req_count > 0);

	/* The control plane answers, and traffic resumes. */
	uint16_t command_id = 0;
	assert(ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				  NULL, 0, &command_id, 100) == 0);
	req_id = 0;
	assert(ena_tx_submit(tx_ring, &pkt, &req_id) == 0);

	ena_ring_free(tx_ring);
	ena_ring_free(rx_ring);
	free(adapter.tx_rings);
	free(adapter.rx_rings);
	ena_admin_fini(&adapter);
	ena_device_set_reset_poll_hook(NULL, NULL);

	printf("[PASS] test_admin_timeout_recovers_after_reset passed\n");
}
#endif /* !__Unikraft__ */

static void test_admin_acq_phase_flip(void)
{
	printf("[TEST] Running test_admin_acq_phase_flip...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	/* ACQ depth of 4 so a wrap happens within 5 commands. */
	assert(ena_admin_init(&adapter, 8, 4, 8) == 0);
	assert(adapter.acq_phase == 1);

	for (int i = 0; i < 5; i++) {
		uint16_t command_id = 0;
		int ret =
		    ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				       NULL, 0, &command_id, 100);
		assert(ret == 0);
	}

	/* One full wrap of the 4-deep ACQ flipped the phase to 0. */
	assert(adapter.acq_phase == 0);
	assert(hw.dev_acq_phase == 0);
	assert(adapter.acq_head == 5);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_acq_phase_flip passed\n");
}

static void test_admin_aenq_dispatch(void)
{
	printf("[TEST] Running test_admin_aenq_dispatch...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	struct aenq_log log;
	memset(&log, 0, sizeof(log));
	assert(ena_admin_aenq_register(&adapter, test_aenq_handler, &log) == 0);

	/* The device injects two events. */
	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_LINK_CHANGE, 0);
	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_FATAL_ERROR, 1);

	int n = ena_admin_aenq_poll(&adapter, 16);
	assert(n == 2);
	assert(log.count == 2);
	assert(log.groups[0] == ENA_ADMIN_LINK_CHANGE);
	assert(log.syndromes[0] == 0);
	assert(log.groups[1] == ENA_ADMIN_FATAL_ERROR);
	assert(log.syndromes[1] == 1);

	/* Events are consumed: a second poll must not re-deliver them. */
	n = ena_admin_aenq_poll(&adapter, 16);
	assert(n == 0);
	assert(log.count == 2);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_aenq_dispatch passed\n");
}

/* The AENQ head is a monotonic consumer counter. Init writes the depth
 * to the head doorbell, so the software head must start at the depth.
 * A poll then writes depth+1, never 1. [Ticket f3cf310548] */
static void test_admin_aenq_head_monotonic(void)
{
	printf("[TEST] Running test_admin_aenq_head_monotonic...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* Init publishes the depth, and the software head matches it. */
	assert(adapter.aenq_head == 8);
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AENQ_HEAD_DB_OFF) == 8);

	/* The first event sits at slot 0 and carries phase 1. The poll
	 * must find it and acknowledge with depth+1, not 1. */
	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_LINK_CHANGE, 0);
	assert(ena_admin_aenq_poll(&adapter, 16) == 1);
	assert(adapter.aenq_head == 9);
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AENQ_HEAD_DB_OFF) == 9);

	/* Later polls keep increasing. A full pass of the ring flips the
	 * expected phase, and the next slot is still delivered. */
	for (int i = 0; i < 8; i++) {
		mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_WARNING, (uint16_t)i);
		assert(ena_admin_aenq_poll(&adapter, 16) == 1);
	}
	assert(adapter.aenq_head == 17);
	assert(adapter.aenq_phase == 0);
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_AENQ_HEAD_DB_OFF) == 17);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_aenq_head_monotonic passed\n");
}

static void test_admin_fini_clears(void)
{
	printf("[TEST] Running test_admin_fini_clears...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);
	assert(ena_admin_aenq_register(&adapter, test_aenq_handler, NULL) == 0);

	ena_admin_fini(&adapter);

	assert(adapter.state == ENA_STATE_STOPPED);
	assert(adapter.aq_base == NULL);
	assert(adapter.acq_base == NULL);
	assert(adapter.aenq_base == NULL);
	assert(adapter.aq_phys == 0);
	assert(adapter.acq_phys == 0);
	assert(adapter.aenq_phys == 0);
	assert(adapter.aenq_handler == NULL);
	assert(adapter.aenq_handler_arg == NULL);

	/* fini must be safe to call again. */
	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_fini_clears passed\n");
}

/* Phase 2 audit: CAPS registers must carry the 64-byte entry size. */
static void test_admin_caps_entry_size(void)
{
	printf("[TEST] Running test_admin_caps_entry_size...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	uint32_t aq_caps = mock_ena_hw_get_reg32(&hw, ENA_REGS_AQ_CAPS_OFF);
	uint32_t acq_caps = mock_ena_hw_get_reg32(&hw, ENA_REGS_ACQ_CAPS_OFF);
	uint32_t aenq_caps = mock_ena_hw_get_reg32(&hw, ENA_REGS_AENQ_CAPS_OFF);

	/* Bits 31:16 hold the entry size in bytes, bits 15:0 the depth. */
	assert((aq_caps & ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_MASK) ==
	       ((uint32_t)sizeof(struct ena_admin_aq_entry)
		<< ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_SHIFT));
	assert((aq_caps & ENA_REGS_AQ_CAPS_AQ_DEPTH_MASK) == 8);

	assert((acq_caps & ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_MASK) ==
	       ((uint32_t)sizeof(struct ena_admin_acq_entry)
		<< ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_SHIFT));
	assert((acq_caps & ENA_REGS_ACQ_CAPS_ACQ_DEPTH_MASK) == 8);

	assert((aenq_caps & ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_MASK) ==
	       ((uint32_t)sizeof(struct ena_admin_aenq_entry)
		<< ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_SHIFT));
	assert((aenq_caps & ENA_REGS_AENQ_CAPS_AENQ_DEPTH_MASK) == 8);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_caps_entry_size passed\n");
}

/* Phase 2 audit: the ACQ tail register (0x30) must be updated after
 * each consumed completion. */
static void test_admin_acq_tail_register(void)
{
	printf("[TEST] Running test_admin_acq_tail_register...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* The register starts at 0, and each expected index differs from
	 * the previous one, so each assertion proves a fresh write. */
	assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_ACQ_TAIL_OFF) == 0);

	for (int i = 1; i <= 8; i++) {
		uint16_t command_id = 0;

		assert(ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL,
					  0, NULL, 0, &command_id, 100) == 0);

		/* The driver publishes the next slot it will read. */
		assert(mock_ena_hw_get_reg32(&hw, ENA_REGS_ACQ_TAIL_OFF) ==
		       (uint32_t)i);
	}

	/* All 8 slots were released, so the device never saw a full ring. */
	assert(adapter.acq_head == 8);
	assert(mock_ena_hw_settle_acq_head(&hw) == 8);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_acq_tail_register passed\n");
}

/* Phase 2 audit: a completion with a mismatched command id is rejected. */
static void test_admin_cmd_id_mismatch(void)
{
	printf("[TEST] Running test_admin_cmd_id_mismatch...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* The device completes with a command id that does not match. */
	mock_ena_hw_inject_bad_cmd_id(&hw, 0x0AB1);

	uint16_t command_id = 0;
	int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				     NULL, 0, &command_id, 100);
	assert(ret == -EIO);

	/* The stale slot is consumed so the ring stays in lockstep. */
	assert(adapter.acq_head == 1);
	assert(adapter.next_command_id == 2);

	/* The ring still works after the rejection. */
	mock_ena_hw_clear_bad_cmd_id(&hw);
	ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0, NULL,
				 0, &command_id, 100);
	assert(ret == 0);
	assert(command_id == 2);
	assert(adapter.acq_head == 2);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_cmd_id_mismatch passed\n");
}

/* Phase 2 audit: the command id must wrap inside the 12-bit space. */
static void test_admin_cmd_id_wrap(void)
{
	printf("[TEST] Running test_admin_cmd_id_wrap...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* 4096 commands: the 12-bit id space must wrap. */
	for (int i = 1; i <= 4096; i++) {
		int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE,
					     NULL, 0, NULL, 0, NULL, 100);

		assert(ret == 0);
		/* The counter must never leave the 12-bit space. */
		assert(adapter.next_command_id <= ENA_ADMIN_COMMAND_ID_MASK);
		/* Command 4095 used the last id before the wrap. */
		if (i == 4095)
			assert(hw.last_command_id == 0x0FFF);
	}

	/* Command 4096 skipped reserved id 0 and wrapped to id 1; the next id
	 * is 2. */
	assert(hw.last_command_id == 1);
	assert(adapter.acq_head == 4096);
	assert(adapter.next_command_id == 2);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_cmd_id_wrap passed\n");
}

#ifndef __Unikraft__
struct lock_worker_arg {
	struct ena_adapter *adapter;
	uint16_t command_id;
	volatile int ret;
	volatile int done;
};

static void *lock_worker_fn(void *argp)
{
	struct lock_worker_arg *arg = (struct lock_worker_arg *)argp;

	arg->ret = ena_admin_exec_cmd(arg->adapter, ENA_ADMIN_GET_FEATURE, NULL,
				      0, NULL, 0, &arg->command_id, 100);
	arg->done = 1;
	return NULL;
}

/* Phase 2 audit: a caller must block on the held admin lock, and the
 * lock must be released when the command finishes. */
static void test_admin_exec_locking(void)
{
	printf("[TEST] Running test_admin_exec_locking...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* The lock is free before and after a successful command. */
	assert(adapter.admin_lock == 0);
	uint16_t command_id = 0;
	assert(ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				  NULL, 0, &command_id, 100) == 0);
	assert(command_id == 1);
	assert(adapter.admin_lock == 0);

	/* Hold the lock: a second caller must block, not corrupt state. */
	adapter.admin_lock = 1;

	struct lock_worker_arg arg = {&adapter, 0, -1, 0};
	pthread_t thread;
	assert(pthread_create(&thread, NULL, lock_worker_fn, &arg) == 0);

	struct timespec nap = {0, 200 * 1000 * 1000}; /* 200 ms */
	assert(nanosleep(&nap, NULL) == 0);

	/* The worker is still blocked on the held lock. */
	assert(arg.done == 0);
	assert(arg.ret == -1);
	assert(adapter.aq_tail == 1);

	/* Release the lock: the worker must complete its command. */
	adapter.admin_lock = 0;
	assert(pthread_join(thread, NULL) == 0);
	assert(arg.done == 1);
	assert(arg.ret == 0);
	assert(arg.command_id == 2);
	assert(adapter.admin_lock == 0);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_exec_locking passed\n");
}

struct worker_arg {
	struct ena_adapter *adapter;
	int count;
	int ret;
};

static void *worker_fn(void *argp)
{
	struct worker_arg *arg = (struct worker_arg *)argp;

	arg->ret = 0;
	for (int i = 0; i < arg->count; i++) {
		int ret =
		    ena_admin_exec_cmd(arg->adapter, ENA_ADMIN_GET_FEATURE,
				       NULL, 0, NULL, 0, NULL, 100);
		if (ret != 0) {
			arg->ret = ret;
			break;
		}
	}
	return NULL;
}

/* Phase 2 audit: concurrent callers must be serialized; no command may
 * be lost or duplicated and the ring state must stay consistent. */
static void test_admin_exec_concurrent(void)
{
	printf("[TEST] Running test_admin_exec_concurrent...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	enum { nthreads = 4, ncmds = 64 };
	pthread_t threads[nthreads];
	struct worker_arg args[nthreads];

	for (int i = 0; i < nthreads; i++) {
		args[i].adapter = &adapter;
		args[i].count = ncmds;
		args[i].ret = -1;
		assert(pthread_create(&threads[i], NULL, worker_fn, &args[i]) ==
		       0);
	}

	for (int i = 0; i < nthreads; i++)
		assert(pthread_join(threads[i], NULL) == 0);

	for (int i = 0; i < nthreads; i++)
		assert(args[i].ret == 0);

	/* All 256 commands completed, with no lost or double slot. */
	assert(adapter.acq_head == nthreads * ncmds);
	assert(hw.dev_acq_tail == nthreads * ncmds);
	assert(mock_ena_hw_settle_acq_head(&hw) == nthreads * ncmds);
	assert(adapter.next_command_id == nthreads * ncmds + 1);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_exec_concurrent passed\n");
}
#endif /* !__Unikraft__ */

static void test_admin_aq_phase_wrap(void)
{
	printf("[TEST] Running test_admin_aq_phase_wrap...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));

	/* Initialize with AQ depth of 4 to trigger wrap quickly */
	assert(ena_admin_init(&adapter, 4, 4, 4) == 0);
	assert(adapter.aq_phase == 1);

	/* Submit 5 commands to wrap AQ past 4 */
	for (int i = 0; i < 5; i++) {
		uint16_t command_id = 0;
		int ret =
		    ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				       NULL, 0, &command_id, 100);
		assert(ret == 0);
	}

	/* AQ wrapped once: aq_phase should now be 0 */
	assert(adapter.aq_tail == 5);
	assert(adapter.aq_phase == 0);

	/* Submit 4 more commands to wrap AQ again back to phase 1 */
	for (int i = 0; i < 4; i++) {
		uint16_t command_id = 0;
		int ret =
		    ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				       NULL, 0, &command_id, 100);
		assert(ret == 0);
	}

	assert(adapter.aq_tail == 9);
	assert(adapter.aq_phase == 1);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_aq_phase_wrap passed\n");
}

static void test_admin_error_state_rejection(void)
{
	printf("[TEST] Running test_admin_error_state_rejection...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	/* Set adapter to error state */
	adapter.state = ENA_STATE_ERROR;

	uint16_t cmd_id;
	int ret = ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, NULL, 0,
				     NULL, 0, &cmd_id, 100);
	assert(ret == -ENODEV);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_error_state_rejection passed\n");
}

static void test_admin_full_64b_entry_payload(void)
{
	printf("[TEST] Running test_admin_full_64b_entry_payload...\n");

	struct mock_ena_hw hw;
	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);

	struct ena_adapter adapter;
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	struct ena_admin_aq_entry full_entry;
	memset(&full_entry, 0, sizeof(full_entry));
	full_entry.u.inline_data_w1[0] = 0x12345678;
	/* Set feature_id = 1 (DEVICE_ATTRIBUTES) in feat_common byte 1 */
	full_entry.inline_data_w4[0] =
	    ((uint32_t)ENA_ADMIN_DEVICE_ATTRIBUTES << 8) | 0x1;

	uint16_t cmd_id;
	int ret =
	    ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, &full_entry,
			       sizeof(full_entry), NULL, 0, &cmd_id, 100);
	assert(ret == 0);

	/* Verify entry in AQ memory preserved inline data words */
	const struct ena_admin_aq_entry *aq =
	    (const struct ena_admin_aq_entry *)adapter.aq_base;
	assert(aq[0].u.inline_data_w1[0] == 0x12345678);
	assert(aq[0].inline_data_w4[0] ==
	       (((uint32_t)ENA_ADMIN_DEVICE_ATTRIBUTES << 8) | 0x1));
	assert(aq[0].aq_common_desc.opcode == ENA_ADMIN_GET_FEATURE);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_full_64b_entry_payload passed\n");
}

/* Inline admin requests must not exceed 60 bytes. Values from 61 to 63
 * would write past the 64-byte AQ entry. [Ticket fb845b7639] */
static void test_admin_reject_invalid_inline_req_len(void)
{
	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	uint8_t buf[65];
	size_t bad_lens[] = {61, 62, 63, 65};

	printf("[TEST] Running test_admin_reject_invalid_inline_req_len...\n");

	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	memset(buf, 0, sizeof(buf));
	for (size_t i = 0; i < sizeof(bad_lens) / sizeof(bad_lens[0]); i++) {
		int ret =
		    ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, buf,
				       bad_lens[i], NULL, 0, NULL, 100);
		assert(ret == -EINVAL);
	}
	assert(adapter.aq_tail == 0);
	assert(adapter.next_command_id == 1);

	/* Exact 60-byte inline request must still succeed. */
	buf[12] = 0x1;
	buf[13] = ENA_ADMIN_DEVICE_ATTRIBUTES;
	assert(ena_admin_exec_cmd(&adapter, ENA_ADMIN_GET_FEATURE, buf,
				  ENA_ADMIN_AQ_INLINE_DATA_SIZE, NULL, 0, NULL,
				  100) == 0);
	assert(adapter.aq_tail == 1);

	ena_admin_fini(&adapter);
	printf("[PASS] test_admin_reject_invalid_inline_req_len passed\n");
}

struct aenq_copy_ctx {
	struct ena_adapter *adapter;
	struct ena_admin_aenq_entry *slot_ptr;
	uint32_t db_at_dispatch;
	uint16_t group;
	uint16_t syndrome;
	uint16_t group_after_clobber;
	uint32_t calls;
	int ptr_is_copy;
};

static int test_aenq_copy_handler(void *arg, uint16_t group, uint16_t syndrome,
				  const struct ena_admin_aenq_entry *entry)
{
	struct aenq_copy_ctx *ctx = (struct aenq_copy_ctx *)arg;

	ctx->calls++;
	ctx->group = group;
	ctx->syndrome = syndrome;
	ctx->ptr_is_copy = (entry != ctx->slot_ptr);
	ctx->db_at_dispatch =
	    ena_reg_read32(ctx->adapter->bar0_base + ENA_REGS_AENQ_HEAD_DB_OFF);
	memset(ctx->slot_ptr, 0xFF, sizeof(*ctx->slot_ptr));
	ctx->group_after_clobber = entry->aenq_common_desc.group;
	return 0;
}

/* ena_admin_aenq_poll() must copy the entry before ringing the doorbell
 * and dispatching the handler. [Ticket 22ecf0e72e] */
static void test_aenq_poll_copies_entry_before_dispatch(void)
{
	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct aenq_copy_ctx ctx;

	printf(
	    "[TEST] Running test_aenq_poll_copies_entry_before_dispatch...\n");

	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	memset(&ctx, 0, sizeof(ctx));
	ctx.adapter = &adapter;
	ctx.slot_ptr = (struct ena_admin_aenq_entry *)adapter.aenq_base;
	assert(ena_admin_aenq_register(&adapter, test_aenq_copy_handler,
				       &ctx) == 0);

	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_LINK_CHANGE, 42);
	assert(ena_admin_aenq_poll(&adapter, 4) == 1);
	assert(ctx.calls == 1);
	assert(ctx.ptr_is_copy == 1);
	assert(ctx.db_at_dispatch == 9);
	assert(ctx.group == ENA_ADMIN_LINK_CHANGE);
	assert(ctx.syndrome == 42);
	assert(ctx.group_after_clobber == ENA_ADMIN_LINK_CHANGE);

	ena_admin_fini(&adapter);
	printf("[PASS] test_aenq_poll_copies_entry_before_dispatch passed\n");
}

struct aenq_teardown_ctx {
	struct ena_adapter *adapter;
	uint32_t calls;
};

static int test_aenq_teardown_handler(void *arg, uint16_t group,
				      uint16_t syndrome,
				      const struct ena_admin_aenq_entry *entry)
{
	struct aenq_teardown_ctx *ctx = (struct aenq_teardown_ctx *)arg;

	(void)group;
	(void)syndrome;
	(void)entry;
	ctx->calls++;
	ena_admin_fini(ctx->adapter);
	return 0;
}

/* If an AENQ handler tears down the admin queues (for example after a
 * failed reset), ena_admin_aenq_poll() must stop immediately.
 * [Ticket 22ecf0e72e] */
static void test_aenq_poll_stops_when_handler_tears_down_aenq(void)
{
	struct mock_ena_hw hw;
	struct ena_adapter adapter;
	struct aenq_teardown_ctx ctx;

	printf("[TEST] Running "
	       "test_aenq_poll_stops_when_handler_tears_down_aenq...\n");

	mock_ena_hw_init(&hw);
	ena_admin_set_db_hook(mock_ena_hw_aq_doorbell_hook, &hw);
	ena_device_init_scaffold(&adapter, hw.bar0, sizeof(hw.bar0));
	assert(ena_admin_init(&adapter, 8, 8, 8) == 0);

	memset(&ctx, 0, sizeof(ctx));
	ctx.adapter = &adapter;
	assert(ena_admin_aenq_register(&adapter, test_aenq_teardown_handler,
				       &ctx) == 0);

	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_FATAL_ERROR, 1);
	mock_ena_hw_inject_aenq(&hw, ENA_ADMIN_WARNING, 2);

	assert(ena_admin_aenq_poll(&adapter, 4) == 1);
	assert(ctx.calls == 1);
	assert(adapter.aenq_base == NULL);

	printf("[PASS] test_aenq_poll_stops_when_handler_tears_down_aenq "
	       "passed\n");
}

int main(void)
{
	printf("========================================\n");
	printf("Running Unikraft ENA Phase 2 Test Suite \n");
	printf("========================================\n");
	test_admin_init_success();
	test_admin_init_bad_depth();
	test_admin_cmd_roundtrip();
	test_admin_cmd_error_status();
	test_admin_cmd_timeout();
	test_admin_timeout_invalidates_io_queues();
	test_admin_reset_frees_held_netbufs();
	test_admin_reset_clears_tx_foreign_frees();
	test_admin_acq_phase_flip();
	test_admin_aenq_dispatch();
	test_admin_aenq_head_monotonic();
	test_aenq_fatal_recovers_io_queues();
	test_aenq_fatal_reapplies_device_features();
	test_admin_fini_clears();
	test_admin_caps_entry_size();
	test_admin_acq_tail_register();
	test_admin_cmd_id_mismatch();
	test_admin_cmd_id_wrap();
#ifndef __Unikraft__
	test_admin_timeout_recovers_after_reset();
	test_admin_exec_locking();
	test_admin_exec_concurrent();
#endif
	test_admin_aq_phase_wrap();
	test_admin_error_state_rejection();
	test_admin_full_64b_entry_payload();
	test_admin_reject_invalid_inline_req_len();
	test_aenq_poll_copies_entry_before_dispatch();
	test_aenq_poll_stops_when_handler_tears_down_aenq();
	printf("========================================\n");
	printf("ALL PHASE 2 ADMIN TESTS PASSED\n");
	printf("========================================\n");
	return 0;
}
