/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Unikraft HTTP Reply Multi-Core Benchmark Server (app-httpreply-mc).
 *
 * Micro-benchmark HTTP echo server running on native AWS ENA driver
 * and lwIP TCP/IP stack in multi-core run-to-completion mode.
 *
 * Each core executes an isolated run-to-completion loop. Each core
 * polls its assigned hardware queue, handles stack timers, accepts
 * incoming connections via SO_REUSEPORT, and transmits responses
 * on its dedicated TX queue. There are no locks, no inter-core queues,
 * and no shared state.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#include <uk/schedcoop.h>
#include <uk/alloc.h>
#include <uk/lcpu.h>
#include <uk/lcpu/pm.h>
#include <uk/pcpuvar.h>
#include <uk/arch.h>
#include <uk/arch/ctx.h>
#include <uk/arch/tls.h>
#include <uk/arch/x86_64.h>
#include <uk/atomic.h>
#include <uk/intctlr.h>
#include <uk/print.h>
#include <uk/netdev.h>
#include <uk/netbuf.h>
#if defined(CONFIG_LIBUKBOOT_PERCORE_HEAP) && CONFIG_LIBUKBOOT_PERCORE_HEAP
#include <uk/allocbbuddy.h>

/*
 * These live in lib/ukboot. They are declared here directly
 * to avoid including uk/boot.h in the app target.
 */
unsigned int uk_percore_heap_count(void);
int uk_percore_heap_get(unsigned int i, __uptr *base, __sz *len);
#endif

/*
 * LLQ verdict snapshot. It lives in lib-ena (src/ena_init.c).
 * Used by the DIAGNOSTIC probe-halt gate only. [Ticket da09e89ac1]
 */
const char *ena_llq_verdict_snapshot(void);

/*
 * PCI config path snapshot. It lives in lib-ena (src/ena_pci_ecam.c).
 * Used by the DIAGNOSTIC probe-halt gate only. [Ticket f0ce614b47]
 */
const char *ena_pci_config_path_snapshot(void);

/*
 * ECAM evidence snapshot: raw window dwords and the devices the dump
 * found. Same gate, same reason. [Ticket f0ce614b47]
 */
const char *ena_pci_ecam_diag_snapshot(void);

/*
 * BAR assign verdict snapshot. It lives in lib-ena
 * (src/ena_pci_bar.c). Same gate, same reason. [Ticket e6cded59ef]
 */
const char *ena_pci_bar_assign_snapshot(void);

/*
 * Bridge-tree forensic snapshot ("pci: brtree ..."). It lives in
 * lib-ena (src/ena_pci_bar.c). Same gate, same reason.
 * [Ticket 43fddb4065]
 */
const char *ena_pci_bridge_tree_snapshot(void);

/*
 * Offload caps snapshot ("offload: tx_caps=..."). It lives in
 * lib-ena (src/ena_init.c). Same gate, same reason.
 * [Ticket 50409718fd]
 */
const char *ena_offload_caps_snapshot(void);
#include <lwip/timeouts.h>
#include <lwip/netif.h>
#include <lwip/etharp.h>
#include <lwip/tcp.h>
#include <lwip/ip4_addr.h>
#include <lwip/memp.h>
#include "netif/uknetdev.h"
#include "lwip_percore.h"
#include "idlebackoff.h"
#include "tfb_http.h"
/*
 * Response-lifetime lens on top of the loop profiler: the queue
 * header timestamps each node at push and calls back when the last
 * byte goes out. Same build gate as the phase split. The clock
 * header must precede the queue header, whose push reads it.
 * [Ticket d1d7572392]
 */
#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
#include <uk/plat/time.h>
#define TFB_RESPQ_PROF 1
struct tfb_resp;
static void mc_prof_node_drained(struct tfb_resp *r);
#define TFB_RESPQ_NODE_DRAINED(r) mc_prof_node_drained(r)
#endif
#include "tfb_respq.h"

#if CONFIG_APPHTTPREPLYMC_NETLOG
#include <uk/console.h>
#include <uk/console/driver.h>
#include <uk/spinlock.h>
#endif

#define MC_MAX_WORKERS CONFIG_UKPLAT_CPU_MAXCOUNT
#define MC_RECVBUF_SIZE 4096

#ifndef TCP_NODELAY
#define TCP_NODELAY 1
#endif

#ifndef SO_REUSEPORT
#define SO_REUSEPORT 15
#endif

/* TFB general requirement #8: all requests go to a four-digit
 * port. The Kconfig default is 8080. [Ticket 1478df5bd5]
 */
#define LISTEN_PORT CONFIG_APPHTTPREPLYMC_LISTEN_PORT
/*
 * The per-core lwIP fork caps its accept box at 1024 connections.
 * Match it so a large connection burst is not trimmed by the
 * backlog. [Ticket 68b37524bb]
 */
#define BACKLOG 1024
#define MAX_EVENTS 256
#define SOCK_BUF_SIZE 32768
/*
 * The fd-indexed tables must cover every fd the kernel can assign.
 * Tie the count to the fd table size. [Ticket 68b37524bb]
 */
#define MAX_TRACKED_FDS CONFIG_LIBPOSIX_FDTAB_MAXFDS
/*
 * Bitmap of fds with output queued or partially sent. The retry
 * scan walks words, not fds, so the per-iteration cost stays flat
 * when the fd table grows. [Ticket 68b37524bb]
 */
#define MC_PENDING_WORDS ((MAX_TRACKED_FDS + 31) / 32)
/* Level-1 summary words for the queued-output bitmap. */
#define MC_SUMMARY_WORDS ((MC_PENDING_WORDS + 31) / 32)

#define MC_STATS_INTERVAL 20000UL

/*
 * Loop-phase profiling switch for the poll-cost profile. It adds
 * about six clock reads per worker-loop iteration, so it is tied to
 * the console-stats diagnostic build, not to the measurement build.
 * [Ticket 42c8bd1c99]
 */
#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
#define MC_LOOP_PROF 1
#else
#define MC_LOOP_PROF 0
#endif

static const char http_response[] =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain; charset=utf-8\r\n"
    "Content-Length: 14\r\n"
    "Connection: keep-alive\r\n"
    "Server: Unikraft-ENA-Benchmark-MC\r\n"
    "\r\n"
    "Hello, World!\n";

static const size_t http_resp_len = sizeof(http_response) - 1;

/*
 * Per-connection state for the routed (TFB) responses.
 *
 * A read may end inside a request, and a TCP read may carry several
 * pipelined requests. carry keeps the partial tail for the next
 * read. The response queue holds one composed response per parsed
 * request, in order, until the socket accepts them all. The queue
 * is capped at TFB_RESPQ_CAP per connection, and its nodes come
 * from a per-worker pool, so the heap per core stays bounded and
 * the send path never mallocs. [Ticket e1e4844702] [Ticket
 * 42d43d501d] [Ticket 0f377016a9]
 */
/* carry must hold the whole unparsed tail of one receive pass: the
 * parse loop stops at the queue cap and hands the rest to the next
 * read. 4096 covers any tail left by a 4095-byte read. [Ticket
 * 0f377016a9]
 */
#define MC_CONN_CARRY 4096

struct mc_conn {
	char carry[MC_CONN_CARRY];
	uint16_t carry_len;
	uint8_t close_after; /* close once the queue drains */
	struct tfb_respq q;
};

struct worker_ctx {
	int worker_id;
	int epoll_fd;
	int listener_fd;
	int conn_count;
	char *recv_buf;
	uint32_t *resp_pending;
	uint32_t *out_pending; /* bitmap: fd has queued or partial output */
	uint32_t out_summary[MC_SUMMARY_WORDS]; /* words with set bits */
	struct mc_conn *conns;
	struct tfb_resp_pool pool;
	struct tfb_resp *pool_slots;
	unsigned long req_count;
	unsigned long byte_count;
#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
	/*
	 * Loop-phase accounting for the low-concurrency profile. The
	 * heartbeat prints the share of loop time per phase plus a
	 * histogram of no-work iteration gaps. [Ticket 42c8bd1c99]
	 */
	struct {
		uint64_t iters;
		uint64_t t_drive;
		uint64_t t_epoll;
		uint64_t t_events;
		uint64_t t_retry;
		uint64_t t_workflag;
		uint64_t t_sleepacct;
		uint64_t last_iter_end;
		uint64_t gap_le10;
		uint64_t gap_le50;
		uint64_t gap_le200;
		uint64_t gap_gt200;
		/*
		 * Response lifetime from composed to last byte
		 * sent, microseconds: counts plus a nine-bucket
		 * histogram. Responses dropped undrained are
		 * counted apart, so the histogram holds sent
		 * responses only. [Ticket d1d7572392]
		 */
		uint64_t life_n;
		uint64_t life_sum_us;
		uint64_t life_max_us;
		uint64_t life_drop;
		uint64_t life_hist[9];
	} prof;
#endif
};

static struct worker_ctx mc_workers[MC_MAX_WORKERS];
static int mc_nworkers;

/*
 * Output-pending bitmap helpers. A bit means the fd has legacy
 * response bytes or queued composed responses the send path still
 * owes. The worker loop scans words of this bitmap to find retry
 * candidates. A stale bit only costs one extra no-op check; the
 * send path clears it then. [Ticket 68b37524bb]
 */
static inline void mc_out_bit_set(struct worker_ctx *w, int fd)
{
	uint32_t *wp = &w->out_pending[fd >> 5];

	if (*wp == 0)
		w->out_summary[fd >> 10] |= (uint32_t)1 << ((fd >> 5) & 31);
	*wp |= (uint32_t)1 << (fd & 31);
}

static inline void mc_out_bit_clear(struct worker_ctx *w, int fd)
{
	uint32_t *wp = &w->out_pending[fd >> 5];

	*wp &= ~((uint32_t)1 << (fd & 31));
	if (*wp == 0)
		w->out_summary[fd >> 10] &= ~((uint32_t)1 << ((fd >> 5) & 31));
}

static inline void mc_out_update(struct worker_ctx *w, int fd)
{
	if (fd < 0 || fd >= MAX_TRACKED_FDS)
		return;
	if (w->resp_pending[fd] > 0 || w->conns[fd].q.head != NULL)
		mc_out_bit_set(w, fd);
	else
		mc_out_bit_clear(w, fd);
}

#if defined(CONFIG_LIBUKBOOT_PERCORE_HEAP) && CONFIG_LIBUKBOOT_PERCORE_HEAP
/* Highest core index with a bound per-core allocator (cores 1..N). */
static int mc_percore_ready;
#endif

/* One-shot alloc/free stress per core, run at worker start. */
static int mc_selftest_done[MC_MAX_WORKERS];

/*
 * Bounded alloc/free stress on this core's own allocator. Proves
 * that each core only touches its own region while all cores run
 * at the same time.
 */
static void mc_percore_alloc_selftest(unsigned int core_id)
{
	unsigned int i;
	unsigned int n = 4096;

	if (mc_selftest_done[core_id])
		return;
	mc_selftest_done[core_id] = 1;

	for (i = 0; i < n; i++) {
		size_t sz = 4096 + (i * 65536) % 262144;
		void *p = malloc(sz);

		if (!p) {
			printf("httpreply-mc: [ERR] core %u alloc self-test "
			       "failed at iteration %u (size %zu)\n",
			       (unsigned)core_id, i, sz);
			return;
		}
		memset(p, 0x5A, sz);
		free(p);
	}

	printf("httpreply-mc: core %u alloc self-test passed (%u iterations)\n",
	       (unsigned)core_id, n);
}

/*
 * Create a standalone bbuddy allocator on each per-core heap
 * partition and bind it to that core's per-CPU slot. Core i uses
 * partition i - 1. Core 0 keeps the default allocator.
 */
static void mc_percore_alloc_init(void)
{
#if defined(CONFIG_LIBUKBOOT_PERCORE_HEAP) && CONFIG_LIBUKBOOT_PERCORE_HEAP
	unsigned int n = uk_percore_heap_count();
	unsigned int i;

	mc_percore_ready = 0;

	for (i = 1;
	     i <= n && i < MC_MAX_WORKERS && i < CONFIG_UKPLAT_CPU_MAXCOUNT;
	     i++) {
		__uptr base;
		__sz len;
		struct uk_alloc *a;

		if (uk_percore_heap_get(i - 1, &base, &len) < 0)
			break;

		a = uk_allocbbuddy_init((void *)base, len);
		if (!a)
			break;

		uk_pcpuvar_lval(i, uk_pcpuvar_percore_alloc) = a;
		mc_percore_ready = i;
		printf("httpreply-mc: core %u per-core allocator %p+%lu\n",
		       (unsigned)i, (void *)base, (unsigned long)len);
	}

	if (mc_percore_ready == 0)
		printf("httpreply-mc: [WARN] no per-core heap partitions "
		       "available\n");
#endif
}

/*
 * A core may run only when its per-core allocator slot is bound.
 * Core 0 always runs on the default allocator.
 */
static int mc_core_has_percore_alloc(unsigned int core)
{
#if defined(CONFIG_LIBUKBOOT_PERCORE_HEAP) && CONFIG_LIBUKBOOT_PERCORE_HEAP
	return (core == 0) || (core <= (unsigned int)mc_percore_ready);
#else
	(void)core;
	return 1;
#endif
}

/*
 * Cross-core ARP synchronization.
 *
 * The ENA RSS hardware hashes IP traffic across RX queues, but it
 * delivers non-IP frames (including ARP requests and replies) only
 * to RX queue 0.
 *
 * Core 0 processes RX queue 0, so only core 0 resolves ARP for
 * both off-subnet gateways and in-subnet benchmark clients. A
 * secondary core never receives ARP replies. If a connection is
 * steered to a secondary core by RSS, the core creates a TCP PCB
 * and attempts to send a SYN-ACK, but its ARP entry for the client
 * stays PENDING forever.
 *
 * Core 0 publishes all resolved ARP entries (both gateway and local
 * subnet clients) in mc_arp_pub. Each secondary core checks the
 * version counter in its stack drive loop at a bounded 20 ms
 * interval. The worker loop runs at over 1 M iterations/s, but the
 * ARP tables change only at connect time. A per-iteration sync is
 * pure waste, so both cores run the sync at most every 20 ms.
 * [Ticket 06e687fe99]
 * When the version advances,
 * the core copies the resolved IP/MAC pairs into its own per-core ARP
 * table as static entries. This immediately flushes any queued SYN-ACKs,
 * allowing connections across all cores to establish.
 *
 * Additionally, if a secondary core has an unresolved PENDING ARP
 * entry, it posts the IP to mc_arp_req so core 0 can solicit an ARP
 * reply on RX queue 0.
 */
#define MC_ARP_SYNC_MAX ARP_TABLE_SIZE

struct mc_arp_pub_entry {
	ip4_addr_t ipaddr;
	struct eth_addr mac;
};

struct mc_arp_pub {
	struct mc_arp_pub_entry entries[MC_ARP_SYNC_MAX];
	volatile uint32_t count;
	volatile uint32_t version;
} __align(64);

struct mc_arp_req {
	ip4_addr_t ipaddr;
	volatile uint32_t version;
} __align(64);

static struct mc_arp_pub mc_arp_pub;
static struct mc_arp_req mc_arp_req;
static uint32_t mc_arp_seen[LWIP_CORE_MAX < MC_MAX_WORKERS ? MC_MAX_WORKERS
							   : LWIP_CORE_MAX];
static uint32_t mc_arp_req_served;

/*
 * Bounded interval for the cross-core ARP sync. The worker loop
 * runs at over 1 M iterations/s. The sync only needs to react to
 * ARP changes, which happen at connect time. 20 ms adds far less
 * delay than one TCP retransmission. [Ticket 06e687fe99]
 */
#define MC_ARP_SYNC_INTERVAL_NS ukarch_time_msec_to_nsec(20)
static __nsec mc_arp_sync_last[MC_MAX_WORKERS];

/*
 * Numeric mirror of enum etharp_state from lwIP etharp.c. The
 * enumerator is internal to lwIP and the public headers do not
 * expose it.
 */
// clang-format off
#define MC_ARP_STATE_EMPTY       0
#define MC_ARP_STATE_PENDING      1
#define MC_ARP_STATE_STABLE      2
#define MC_ARP_STATE_RREQ_1      3
#define MC_ARP_STATE_RREQ_2      4
#define MC_ARP_STATE_STATIC      5
// clang-format on

static void mc_arp_publish(void)
{
	struct lwip_core_state *cs;
	unsigned int i, j;
	bool changed = false;

	if (!netif_default)
		return;

	/* Service any ARP resolution requests from secondary cores */
	if (mc_arp_req.version != mc_arp_req_served) {
		mc_arp_req_served = mc_arp_req.version;
		uk_arch_rmb();
		if (!ip4_addr_isany_val(mc_arp_req.ipaddr))
			etharp_request(netif_default, &mc_arp_req.ipaddr);
	}

	cs = lwip_get_core_state();

	for (i = 0; i < ARP_TABLE_SIZE; i++) {
		struct etharp_entry *e = &cs->arp_table[i];

		if (e->state < MC_ARP_STATE_STABLE ||
		    ip4_addr_isany_val(e->ipaddr))
			continue;

		bool found = false;
		for (j = 0; j < mc_arp_pub.count; j++) {
			if (ip4_addr_cmp(&mc_arp_pub.entries[j].ipaddr,
					 &e->ipaddr)) {
				found = true;
				if (memcmp(&mc_arp_pub.entries[j].mac,
					   &e->ethaddr,
					   sizeof(struct eth_addr)) != 0) {
					mc_arp_pub.entries[j].mac = e->ethaddr;
					changed = true;
				}
				break;
			}
		}

		if (!found && mc_arp_pub.count < MC_ARP_SYNC_MAX) {
			mc_arp_pub.entries[mc_arp_pub.count].ipaddr = e->ipaddr;
			mc_arp_pub.entries[mc_arp_pub.count].mac = e->ethaddr;
			mc_arp_pub.count++;
			changed = true;
		}
	}

	if (changed) {
		uk_arch_wmb();
		mc_arp_pub.version++;
	}
}

static void mc_arp_adopt(unsigned int core_id, __nsec now)
{
	struct lwip_core_state *cs;
	uint32_t count, i;
	struct mc_arp_pub_entry entries[MC_ARP_SYNC_MAX];

	if (!netif_default)
		return;

	/* Check if any entry in our local ARP table is PENDING */
	static __nsec last_arp_req;

	cs = lwip_get_core_state();
	for (i = 0; i < ARP_TABLE_SIZE; i++) {
		struct etharp_entry *e = &cs->arp_table[i];

		if (e->state == MC_ARP_STATE_PENDING &&
		    !ip4_addr_isany_val(e->ipaddr)) {
			if (!ip4_addr_cmp(&mc_arp_req.ipaddr, &e->ipaddr) ||
			    (now - last_arp_req >=
			     ukarch_time_msec_to_nsec(500))) {
				last_arp_req = now;
				mc_arp_req.ipaddr = e->ipaddr;
				uk_arch_wmb();
				mc_arp_req.version++;
			}
			break;
		}
	}

	if (mc_arp_pub.version == mc_arp_seen[core_id])
		return;
	mc_arp_seen[core_id] = mc_arp_pub.version;

	uk_arch_rmb();
	count = mc_arp_pub.count;
	if (count > MC_ARP_SYNC_MAX)
		count = MC_ARP_SYNC_MAX;

	for (i = 0; i < count; i++)
		entries[i] = mc_arp_pub.entries[i];

	for (i = 0; i < count; i++) {
		if (ip4_addr_isany_val(entries[i].ipaddr))
			continue;

		if (etharp_add_static_entry(&entries[i].ipaddr,
					    &entries[i].mac) != ERR_OK) {
			printf("httpreply-mc: [WARN] core %u failed to adopt "
			       "ARP for %s\n",
			       core_id, ip4addr_ntoa(&entries[i].ipaddr));
			continue;
		}

		printf("httpreply-mc: core %u adopted ARP %s MAC "
		       "%02x:%02x:%02x:%02x:%02x:%02x\n",
		       core_id, ip4addr_ntoa(&entries[i].ipaddr),
		       entries[i].mac.addr[0], entries[i].mac.addr[1],
		       entries[i].mac.addr[2], entries[i].mac.addr[3],
		       entries[i].mac.addr[4], entries[i].mac.addr[5]);
	}
}

/*
 * Scheduler of each CPU, indexed by CPU index. A secondary core
 * writes its own entry when it starts. uk_sched_head is in AP
 * registration order, so a walk by position can hand worker i the
 * scheduler of another CPU. Queue pair i then runs on two cores and
 * the lock-free per-core heap corrupts. [Ticket f47bdd0ed1]
 */
static struct uk_sched *mc_cpu_sched[MC_MAX_WORKERS];

/*
 * Get the scheduler that owns CPU idx. NULL means that CPU never
 * started a scheduler.
 */
static struct uk_sched *mc_get_sched(int idx)
{
	if (idx < 0 || idx >= MC_MAX_WORKERS)
		return NULL;

	return mc_cpu_sched[idx];
}

static void configure_socket_options(int fd)
{
	int opt = 1;
	int buf_size = SOCK_BUF_SIZE;

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
	ioctl(fd, FIONBIO, &opt);
}

void ena_netdev_dump_queue(struct uk_netdev *dev, uint16_t qid);
unsigned long ena_netdev_rxq_pkts(struct uk_netdev *dev, uint16_t qid);
uint32_t ena_netdev_rx_posted(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_aen_report(struct uk_netdev *dev, uint32_t *count,
			   uint64_t *rx_drops, uint64_t *tx_drops);
uint64_t ena_netdev_rx_refill_err(struct uk_netdev *dev, uint16_t qid);
uint64_t ena_netdev_rx_dropped(struct uk_netdev *dev, uint16_t qid);
void ena_netdev_rearm_cq_intr(struct uk_netdev *dev, uint16_t qid);
unsigned long ena_netdev_txq_pkts(struct uk_netdev *dev, uint16_t qid);
/* Armed MSI-X vector count. Zero means software polling. */
uint32_t ena_plat_msix_state(void);
uint32_t ena_plat_msix_count_get(void);

/*
 * Return netdev 0 only when the ENA driver owns it. Every ena_* call
 * above casts the netdev with to_enadevice(), which is unsafe on a
 * device from another driver. Under QEMU the app runs on virtio-net
 * (QEMU has no ENA device), so the driver name check keeps the whole
 * stats and interrupt-rearm path quiet there. [Ticket 2212657476]
 */
static struct uk_netdev *mc_ena_netdev(void)
{
	struct uk_netdev *dev = uk_netdev_get(0);
	const char *drv;

	if (!dev)
		return NULL;
	drv = uk_netdev_drv_name_get(dev);
	if (!drv || strcmp(drv, "ena") != 0)
		return NULL;
	return dev;
}

#if CONFIG_APPHTTPREPLYMC_TSO_PROBE
#include <ena_netdev.h>
/*
 * TSO probe (diagnostic variant). lwIP never emits GSO netbufs: the
 * port copies every pbuf into a fresh netbuf before transmit, so stack
 * traffic never carries GSO metadata. The probe therefore builds its
 * own GSO TCPv4 netbuf and hands it to uk_netdev_tx_one() directly.
 * Each worker core runs its own lwIP core and ARP table. A core
 * starts probing only after it served a client request, so the target
 * MAC already sits in that core's ARP table: the request response
 * used it. The core sends one frame every 250 ms until the configured
 * count, on its own TX queue. The device splits each frame into MSS
 * segments from the TX metadata descriptor, so an EC2 run can see the
 * effect of the TSO4 submission path on real hardware. The frames are
 * out-of-state segments: the client kernel ignores them, and the
 * client-side capture judges the per-segment checksums the device
 * writes. [Ticket ac1f94c400]
 */
#define MC_TSO_MSS 1300
#define MC_TSO_SEGMENTS 3
#define MC_TSO_HDR 54
#define MC_TSO_PAYLOAD (MC_TSO_MSS * MC_TSO_SEGMENTS)
#define MC_TSO_FRAME (MC_TSO_HDR + MC_TSO_PAYLOAD)
/* Full IPv4 total length of the GSO frame. The device rewrites
 * it per segment. [Ticket ac1f94c400] */
#define MC_TSO_TCP_LEN (20 + MC_TSO_PAYLOAD)
#define MC_TSO_IP_LEN (20 + MC_TSO_TCP_LEN)
#define MC_TSO_INTERVAL_NS ukarch_time_msec_to_nsec(250)
/* Print a progress line every N frames. The EC2 console ring lags,
 * so a completion line at the last frame can fall outside the last
 * console fetch. Progress lines make the send visible earlier.
 * [Ticket 50409718fd] */
#define MC_TSO_PROBE_PROGRESS_EVERY 6

static void mc_tso_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void mc_tso_put32(uint8_t *p, uint32_t v)
{
	mc_tso_put16(p, (uint16_t)(v >> 16));
	mc_tso_put16(p + 2, (uint16_t)v);
}

/* One's complement sum over bytes, read as big-endian words. The
 * caller folds and inverts the result for a wire checksum field. */
static uint32_t mc_tso_csum_add(const uint8_t *p, size_t len, uint32_t sum)
{
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		sum += ((uint32_t)p[i] << 8) | p[i + 1];
	if (i < len)
		sum += (uint32_t)p[i] << 8;
	return sum;
}

static uint16_t mc_tso_csum_finish(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xFFFFu) + (sum >> 16);
	return (uint16_t)~sum;
}

/* Read the device-side counters that the GET_STATS admin command
 * maintains. The delta across the probe burst shows what the device
 * put on the wire: 24 whole frames, 72 cut segments, or nothing.
 * [Ticket b18e3ff663] */
static void mc_tso_dev_stats(struct uk_netdev *dev, unsigned int core,
			     const char *phase)
{
	uint64_t rx_drops = 0, tx_drops = 0, rx_pkts = 0, tx_pkts = 0;
	uint64_t eni[5] = {0, 0, 0, 0, 0};
	int eni_valid = 0;
	int ret;

	ret = ena_netdev_dev_stats(dev, &rx_drops, &tx_drops, &rx_pkts,
				   &tx_pkts, eni, &eni_valid);
	if (ret != 0) {
		printf("httpreply-mc: tso-probe c%u: device stats %s:"
		       " read failed ret=%d\n",
		       core, phase, ret);
		return;
	}
	printf("httpreply-mc: tso-probe c%u: device stats %s: tx_pkts=%llu"
	       " tx_drops=%llu rx_pkts=%llu rx_drops=%llu",
	       core, phase, (unsigned long long)tx_pkts,
	       (unsigned long long)tx_drops, (unsigned long long)rx_pkts,
	       (unsigned long long)rx_drops);
	if (eni_valid)
		printf(" eni_bwout=%llu eni_pps=%llu",
		       (unsigned long long)eni[1], (unsigned long long)eni[2]);
	printf("\n");
}

static int mc_tso_probe_send(struct uk_netdev *dev, uint16_t queue_id,
			     const ip4_addr_t *dst, const struct eth_addr *dmac,
			     unsigned int n)
{
	const struct uk_hwaddr *smac;
	struct uk_netbuf *nb;
	uint8_t *f;
	int ret;

	smac = uk_netdev_hwaddr_get(dev);
	if (!smac)
		return -ENODEV;

	/* Allocate from this core's partition, like the lwIP port's
	 * output path: the default heap belongs to the boot core.
	 * uk_netbuf_alloc_buf owns the data area: buflen covers the
	 * whole frame, headroom 0, dtor NULL frees the buffer with
	 * the last reference. [Ticket ac1f94c400] */
	nb = uk_netbuf_alloc_buf(uk_alloc_get_current(), MC_TSO_FRAME, 64, 0, 0,
				 NULL);
	if (!nb)
		return -ENOMEM;
	f = (uint8_t *)nb->data;
	memset(f, 0, MC_TSO_FRAME);

	/* Ethernet header. The data pointer starts at the Ethernet
	 * header, so the driver sees a whole frame. */
	memcpy(f, dmac->addr, 6);
	memcpy(f + 6, smac->addr_bytes, 6);
	mc_tso_put16(f + 12, 0x0800);

	/* IPv4 header at offset 14: IHL 5, TTL 64, proto TCP. */
	f[14] = 0x45;
	mc_tso_put16(f + 16, MC_TSO_IP_LEN);
	mc_tso_put16(f + 18, (uint16_t)n);
	f[22] = 64;
	f[23] = 6;
	mc_tso_put32(f + 26, ip4_addr_get_u32(netif_ip4_addr(netif_default)));
	mc_tso_put32(f + 30, ip4_addr_get_u32(dst));
	mc_tso_put16(f + 24,
		     mc_tso_csum_finish(mc_tso_csum_add(f + 14, 20, 0)));

	/* TCP header at offset 34: data offset 5, ACK and PSH. */
	mc_tso_put16(f + 34, LISTEN_PORT);
	mc_tso_put16(f + 36, LISTEN_PORT);
	mc_tso_put32(f + 38, 1000u + n * MC_TSO_PAYLOAD);
	mc_tso_put32(f + 42, 1);
	f[46] = 0x50;
	f[47] = 0x18;
	mc_tso_put16(f + 48, 65535);

	/* Payload: a fixed pattern. The device computes one TCP
	 * checksum per segment. */
	memset(f + MC_TSO_HDR, 0xA5, MC_TSO_PAYLOAD);

	/* TCP checksum field stays zero. TSO turns the checksum
	 * engines on with l4_csum_partial clear, so the device
	 * computes one full L4 checksum per segment and overwrites
	 * this field. An earlier probe wrote a pseudo-header seed
	 * here for partial mode. That mode made the fabric drop
	 * every cut segment. [Ticket b18e3ff663] */
	mc_tso_put16(f + 50, 0);

	nb->len = MC_TSO_FRAME;
	nb->flags = UK_NETBUF_F_GSO_TCPV4 | UK_NETBUF_F_PARTIAL_CSUM;
	nb->gso_size = MC_TSO_MSS;
	nb->header_len = MC_TSO_HDR;
	nb->csum_start = 34;
	nb->csum_offset = 16;

	ret = uk_netdev_tx_one(dev, queue_id, nb);
	if (uk_netdev_status_successful(ret))
		return ret;

	/* The driver did not consume the buffer. Give it back. */
	uk_netbuf_free(nb);
	return (ret >= 0) ? -EIO : ret;
}

static void mc_tso_probe_tick(__nsec now, unsigned int core)
{
	static __nsec last[MC_MAX_WORKERS];
	static unsigned int sent[MC_MAX_WORKERS];
	static bool stop[MC_MAX_WORKERS];
	static bool pending[MC_MAX_WORKERS];
	static bool gate_open[MC_MAX_WORKERS];
	static bool baseline[MC_MAX_WORKERS];
	static ip4_addr_t dst[MC_MAX_WORKERS];
	const struct eth_addr *mac = NULL;
	struct uk_netdev *dev;
	struct lwip_core_state *cs;
	unsigned int i;
	int ret;

	if (core >= MC_MAX_WORKERS || stop[core])
		return;
	if (sent[core] >= (unsigned int)CONFIG_APPHTTPREPLYMC_TSO_PROBE_FRAMES)
		return;
	if (pending[core] && now - last[core] < MC_TSO_INTERVAL_NS)
		return;

	/* Probe only from a core that served a request. That core
	 * resolved the client MAC for the response, so its own ARP
	 * table holds the entry. The client capture tools attach
	 * before the gate requests, so the frames land inside the
	 * capture window. [Ticket ac1f94c400] */
	if (!mc_workers[core].req_count)
		return;
	if (!gate_open[core]) {
		gate_open[core] = true;
		printf("httpreply-mc: tso-probe c%u: gate open after %lu "
		       "requests\n",
		       core, (unsigned long)mc_workers[core].req_count);
	}

	if (!pending[core]) {
#if CONFIG_APPHTTPREPLYMC_TSO_PROBE_SELF
		/* Hairpin mode: send to the instance own IP. The fabric
		 * loops the frames back, so a capture on any peer shows
		 * exactly what the device put on the wire. No ARP is
		 * needed: the destination MAC is the NIC own MAC.
		 * [Ticket b18e3ff663] */
		dst[core] = *netif_ip4_addr(netif_default);
		printf("httpreply-mc: tso-probe c%u: self hairpin target,"
		       " %d frames, %u B\n",
		       core, CONFIG_APPHTTPREPLYMC_TSO_PROBE_FRAMES,
		       (unsigned int)MC_TSO_FRAME);
		pending[core] = true;
#else
		if (ip4addr_aton(CONFIG_APPHTTPREPLYMC_TSO_PROBE_TARGET_IP,
				 &dst[core]) == 0) {
			printf("httpreply-mc: tso-probe c%u: bad target ip"
			       " '%s'\n",
			       core, CONFIG_APPHTTPREPLYMC_TSO_PROBE_TARGET_IP);
			stop[core] = true;
			return;
		}
		pending[core] = true;
		printf("httpreply-mc: tso-probe c%u: target %s, %d frames,"
		       " %u B\n",
		       core, CONFIG_APPHTTPREPLYMC_TSO_PROBE_TARGET_IP,
		       CONFIG_APPHTTPREPLYMC_TSO_PROBE_FRAMES,
		       (unsigned int)MC_TSO_FRAME);
#endif
	}
	/* Budget the tick before the lookup. A tick that waits for ARP
	 * consumes its interval, so the loop cannot spam ARP. */
	last[core] = now;

	dev = mc_ena_netdev();
	if (!dev || !netif_default)
		return;

	/* Baseline device counters before the first frame. [Ticket
	 * b18e3ff663] */
	if (sent[core] == 0 && !baseline[core]) {
		baseline[core] = true;
		mc_tso_dev_stats(dev, core, "baseline");
	}

	cs = lwip_get_core_state();
#if CONFIG_APPHTTPREPLYMC_TSO_PROBE_SELF
	{
		/* Hairpin mode: destination MAC is the NIC own MAC. */
		static struct eth_addr self_mac;
		const struct uk_hwaddr *own = uk_netdev_hwaddr_get(dev);

		if (own) {
			memcpy(self_mac.addr, own->addr_bytes, 6);
			mac = &self_mac;
		}
	}
#else
	for (i = 0; i < ARP_TABLE_SIZE; i++) {
		struct etharp_entry *e = &cs->arp_table[i];

		if (e->state >= MC_ARP_STATE_STABLE &&
		    ip4_addr_cmp(&e->ipaddr, &dst[core])) {
			mac = &e->ethaddr;
			break;
		}
	}
#endif
	if (!mac) {
		err_t ae = etharp_request(netif_default, &dst[core]);

		if (ae != ERR_OK)
			printf("httpreply-mc: tso-probe c%u: arp request"
			       " err=%d\n",
			       core, (int)ae);
		return; /* Retry on the next tick. */
	}

	ret =
	    mc_tso_probe_send(dev, (uint16_t)core, &dst[core], mac, sent[core]);
	if (ret >= 0) {
		sent[core]++;
		if (sent[core] >=
		    (unsigned int)CONFIG_APPHTTPREPLYMC_TSO_PROBE_FRAMES) {
			printf("httpreply-mc: tso-probe c%u: sent %u GSO"
			       " frames, MSS %u, %u segments\n",
			       core, sent[core], (unsigned int)MC_TSO_MSS,
			       (unsigned int)(sent[core] * MC_TSO_SEGMENTS));
			mc_tso_dev_stats(dev, core, "done");
		} else if ((sent[core] % MC_TSO_PROBE_PROGRESS_EVERY) == 0) {
			printf("httpreply-mc: tso-probe c%u: progress %u/%u"
			       " frames\n",
			       core, sent[core],
			       (unsigned int)
				   CONFIG_APPHTTPREPLYMC_TSO_PROBE_FRAMES);
			mc_tso_dev_stats(dev, core, "progress");
		}
	} else {
		printf(
		    "httpreply-mc: tso-probe c%u: send failed ret=%d at frame"
		    " %u\n",
		    core, ret, sent[core]);
		if (sent[core] == 0)
			stop[core] = true; /* TX path rejects the frame. */
	}
}
#endif /* CONFIG_APPHTTPREPLYMC_TSO_PROBE */

#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
static unsigned int mc_count_memp_free(void *head)
{
	unsigned int count = 0;
	void **cur = (void **)head;

	while (cur && count < 65536) {
		count++;
		cur = (void **)*cur;
	}
	return count;
}
#endif

/*
 * Drive the local core network stack: receive packets from dedicated
 * RX queue and process local stack timers.
 */
static unsigned int prof_pct(uint64_t part, uint64_t total)
{
	return total ? (unsigned int)((part * 100 + total / 2) / total) : 0;
}

#if MC_LOOP_PROF
/*
 * Bucket for the response-lifetime histogram, microseconds.
 * Edges 1/5/20/50/100/500/1000/5000, then an open top bucket.
 * [Ticket d1d7572392]
 */
static int mc_prof_life_bucket(uint64_t us)
{
	static const uint64_t edges[8] = {1, 5, 20, 50, 100, 500, 1000, 5000};
	int i;

	for (i = 0; i < 8; i++)
		if (us <= edges[i])
			return i;
	return 8;
}

/*
 * Drain hook from tfb_respq.h: record the lifetime of one fully
 * sent response. The hook runs on the worker core that owns the
 * pool, so the histogram needs no lock. A lifetime far above the
 * loop period marks an app-side stall; see the heartbeat line.
 * [Ticket d1d7572392]
 */
static void mc_prof_node_drained(struct tfb_resp *r)
{
	unsigned long cpu = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	struct worker_ctx *w = &mc_workers[cpu];
	uint64_t us = (uint64_t)ukarch_time_nsec_to_usec(
	    ukplat_monotonic_clock() - r->t_prof);

	w->prof.life_n++;
	w->prof.life_sum_us += us;
	if (us > w->prof.life_max_us)
		w->prof.life_max_us = us;
	w->prof.life_hist[mc_prof_life_bucket(us)]++;
}
#endif /* MC_LOOP_PROF */

/*
 * Drive the local core network stack: receive packets from dedicated
 * RX queue and process local stack timers.
 */
static void drive_core_stack(int core_id)
{
	static __nsec last_hb[MC_MAX_WORKERS];
	static unsigned long poll_cnt[MC_MAX_WORKERS];
#if MC_LOOP_PROF
	static uint64_t prof_win_iters[MC_MAX_WORKERS];
	static uint64_t prof_win_iters_ns[MC_MAX_WORKERS];
	static uint64_t prof_gap[MC_MAX_WORKERS][4];
#endif
	__nsec now = ukplat_monotonic_clock();

	poll_cnt[core_id]++;
	if (now - last_hb[core_id] >= ukarch_time_sec_to_nsec(2)) {
		last_hb[core_id] = now;
#if MC_LOOP_PROF
		{
			struct worker_ctx *pw = &mc_workers[core_id];

			prof_win_iters[core_id] = pw->prof.iters;
			prof_win_iters_ns[core_id] =
			    pw->prof.t_drive + pw->prof.t_epoll +
			    pw->prof.t_events + pw->prof.t_retry +
			    pw->prof.t_workflag + pw->prof.t_sleepacct;
			prof_gap[core_id][0] = pw->prof.gap_le10;
			prof_gap[core_id][1] = pw->prof.gap_le50;
			prof_gap[core_id][2] = pw->prof.gap_le200;
			prof_gap[core_id][3] = pw->prof.gap_gt200;
		}
#endif

		/*
		 * MSI-X safety net: while the device is armed but no MSI
		 * has ever been observed, rewrite the completion-queue
		 * unmask registers. This is functional, not diagnostic, so
		 * it runs even when console stats are off.
		 */
		if (core_id == 0) {
			struct uk_netdev *dev = mc_ena_netdev();

			if (dev && ena_plat_msix_state() != 0 &&
			    ena_plat_msix_count_get() == 0) {
				ena_netdev_rearm_cq_intr(dev, 0);
				ena_netdev_rearm_cq_intr(dev, 1);
			}
		}

#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
		struct lwip_core_state *cs = lwip_get_core_state();
		unsigned int active_pcbs = 0;
		struct tcp_pcb *p;
		unsigned int m_pbuf = 0, m_pcb = 0, m_seg = 0;
		struct uk_netdev *dev = mc_ena_netdev();
		unsigned long rxpkts = 0, txpkts = 0;

		for (p = cs->tcp_active_pcbs; p != NULL; p = p->next)
			active_pcbs++;

		if (cs->memp_tabs[MEMP_PBUF_POOL])
			m_pbuf =
			    mc_count_memp_free(cs->memp_tabs[MEMP_PBUF_POOL]);
		if (cs->memp_tabs[MEMP_TCP_PCB])
			m_pcb = mc_count_memp_free(cs->memp_tabs[MEMP_TCP_PCB]);
		if (cs->memp_tabs[MEMP_TCP_SEG])
			m_seg = mc_count_memp_free(cs->memp_tabs[MEMP_TCP_SEG]);

		if (dev) {
			rxpkts = ena_netdev_rxq_pkts(dev, (uint16_t)core_id);
			txpkts = ena_netdev_txq_pkts(dev, (uint16_t)core_id);
		}

		{
			uint32_t aen_n = 0;
			uint64_t aen_rx = 0, aen_tx = 0;

			if (dev)
				ena_netdev_aen_report(dev, &aen_n, &aen_rx,
						      &aen_tx);
			printf(
			    "httpreply-mc: core %d heartbeat (polls=%lu, "
			    "rx=%lu, tx=%lu, active=%u, rxpost=%u refill=%llu "
			    "rxdrop=%llu, aen=%u rxdrop=%llu txdrop=%llu, "
			    "free: pbuf=%u pcb=%u seg=%u, heapfree=%lld "
			    "defheapfree=%lld)\n",
			    core_id, poll_cnt[core_id], rxpkts, txpkts,
			    active_pcbs,
			    dev ? ena_netdev_rx_posted(dev, (uint16_t)core_id)
				: 0xFFFFFFFFu,
			    dev ? (unsigned long long)ena_netdev_rx_refill_err(
				      dev, (uint16_t)core_id)
				: 0ULL,
			    dev ? (unsigned long long)ena_netdev_rx_dropped(
				      dev, (uint16_t)core_id)
				: 0ULL,
			    aen_n, (unsigned long long)aen_rx,
			    (unsigned long long)aen_tx, m_pbuf, m_pcb, m_seg,
			    (long long)uk_alloc_availmem(
				uk_alloc_get_current()),
			    (long long)uk_alloc_availmem(
				uk_alloc_get_default()));
		}

		/*
		 * pbuf pool exhaustion warning. When the free pbuf count falls
		 * below 4 the stack cannot allocate receive buffers. send()
		 * returns ENOBUFS and connections stall.
		 * [Ticket ba82aec88b]
		 */
		if (m_pbuf < 4)
			printf(
			    "httpreply-mc: [WARN] core %d pbuf pool near-empty "
			    "(free=%u) — send() will fail with ENOBUFS\n",
			    core_id, m_pbuf);

		/*
		 * Stall probe: this core has open connections but its RX
		 * counter did not move in the last interval. Dump every
		 * active TCP control block to find why they are stuck.
		 * [Ticket 1152cbcaca]
		 */
		{
			if (active_pcbs > 0) {
				for (p = cs->tcp_active_pcbs; p != NULL;
				     p = p->next) {
					unsigned int qlen;

					/*
					 * A connection is healthy when it
					 * has no retransmission pending and
					 * its retransmission timer is not
					 * running. This lwIP fork leaves
					 * rtime at -1 while idle, so the
					 * idle test must cover 0 and -1.
					 * The old test matched only 0. It
					 * flagged every healthy idle
					 * connection and buried the console
					 * in false positives. [Ticket
					 * 8ea3578639]
					 */
					if (p->nrtx == 0 && p->rtime <= 0)
						continue;
					qlen = p->snd_queuelen;
					printf("httpreply-mc: core %d STALL "
					       "pcb %u->%u state=%d nrtx=%u "
					       "rtime=%d snd.wnd=%u rcv.wnd=%u "
					       "snd.qlen=%u flags=%04x\n",
					       core_id,
					       (unsigned int)p->local_port,
					       (unsigned int)p->remote_port,
					       (int)p->state,
					       (unsigned int)p->nrtx,
					       (int)p->rtime,
					       (unsigned int)p->snd_wnd,
					       (unsigned int)p->rcv_wnd, qlen,
					       (unsigned int)p->flags);
				}
			}
		}
/*
 * Loop-phase share for the 2 s heartbeat. Percent of accounted
 * loop time per phase, plus the no-work iteration-gap
 * histogram since the last print. [Ticket 42c8bd1c99]
 */
#if MC_LOOP_PROF
		printf("httpreply-mc: core %d loopprof iters=%lu "
		       "drive=%u%% epoll=%u%% events=%u%% retry=%u%% "
		       "work=%u%% sleep=%u%% gaps <=10/50/200/>200us "
		       "%lu/%lu/%lu/%lu\n",
		       core_id, (unsigned long)prof_win_iters[core_id],
		       prof_pct(mc_workers[core_id].prof.t_drive,
				prof_win_iters_ns[core_id]),
		       prof_pct(mc_workers[core_id].prof.t_epoll,
				prof_win_iters_ns[core_id]),
		       prof_pct(mc_workers[core_id].prof.t_events,
				prof_win_iters_ns[core_id]),
		       prof_pct(mc_workers[core_id].prof.t_retry,
				prof_win_iters_ns[core_id]),
		       prof_pct(mc_workers[core_id].prof.t_workflag,
				prof_win_iters_ns[core_id]),
		       prof_pct(mc_workers[core_id].prof.t_sleepacct,
				prof_win_iters_ns[core_id]),
		       (unsigned long)prof_gap[core_id][0],
		       (unsigned long)prof_gap[core_id][1],
		       (unsigned long)prof_gap[core_id][2],
		       (unsigned long)prof_gap[core_id][3]);
		/*
		 * Response-lifetime lens. loopT is the nominal
		 * mean loop period for a 2 s window. Lifetime
		 * percent mass far right of loopT marks an
		 * app-side stall: the response waited on our
		 * side, not on the wire. [Ticket d1d7572392]
		 */
		printf(
		    "httpreply-mc: core %d resplife n=%lu drop=%lu "
		    "loopT=%luus avg=%luus max=%luus "
		    "buckets <=1/5/20/50/100/500/1000/5000/>5000us "
		    "%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
		    core_id, (unsigned long)mc_workers[core_id].prof.life_n,
		    (unsigned long)mc_workers[core_id].prof.life_drop,
		    (unsigned long)(prof_win_iters[core_id]
					? 2000000 / prof_win_iters[core_id]
					: 0),
		    (unsigned long)(mc_workers[core_id].prof.life_n
					? mc_workers[core_id].prof.life_sum_us /
					      mc_workers[core_id].prof.life_n
					: 0),
		    (unsigned long)mc_workers[core_id].prof.life_max_us,
		    (unsigned long)mc_workers[core_id].prof.life_hist[0],
		    (unsigned long)mc_workers[core_id].prof.life_hist[1],
		    (unsigned long)mc_workers[core_id].prof.life_hist[2],
		    (unsigned long)mc_workers[core_id].prof.life_hist[3],
		    (unsigned long)mc_workers[core_id].prof.life_hist[4],
		    (unsigned long)mc_workers[core_id].prof.life_hist[5],
		    (unsigned long)mc_workers[core_id].prof.life_hist[6],
		    (unsigned long)mc_workers[core_id].prof.life_hist[7],
		    (unsigned long)mc_workers[core_id].prof.life_hist[8]);
		{
			int ci;

			mc_workers[core_id].prof.iters = 0;
			mc_workers[core_id].prof.t_drive = 0;
			mc_workers[core_id].prof.t_epoll = 0;
			mc_workers[core_id].prof.t_events = 0;
			mc_workers[core_id].prof.t_retry = 0;
			mc_workers[core_id].prof.t_workflag = 0;
			mc_workers[core_id].prof.t_sleepacct = 0;
			mc_workers[core_id].prof.gap_le10 = 0;
			mc_workers[core_id].prof.gap_le50 = 0;
			mc_workers[core_id].prof.gap_le200 = 0;
			mc_workers[core_id].prof.gap_gt200 = 0;
			for (ci = 0; ci < 4; ci++)
				prof_gap[core_id][ci] = 0;
			mc_workers[core_id].prof.life_n = 0;
			mc_workers[core_id].prof.life_sum_us = 0;
			mc_workers[core_id].prof.life_max_us = 0;
			mc_workers[core_id].prof.life_drop = 0;
			for (ci = 0; ci < 9; ci++)
				mc_workers[core_id].prof.life_hist[ci] = 0;
		}
#endif
#endif
	}
	uknetdev_poll_rxqueue((uint16_t)core_id);
	sys_check_timeouts();

	/*
	 * Synchronize ARP entries across cores. Core 0 receives ARP replies
	 * from the network and publishes resolved MACs. The other cores
	 * adopt the MACs in their own ARP tables.
	 *
	 * Run the sync at most every MC_ARP_SYNC_INTERVAL_NS. The loop
	 * rate is over 1 M iterations/s; the ARP tables change only at
	 * connect time. Reuse the timestamp from the top of this function
	 * so the check costs no extra clock read. [Ticket 06e687fe99]
	 */
	if (now - mc_arp_sync_last[core_id] >= MC_ARP_SYNC_INTERVAL_NS) {
		mc_arp_sync_last[core_id] = now;
		if (core_id == 0)
			mc_arp_publish();
		else
			mc_arp_adopt((unsigned int)core_id, now);
	}

#if CONFIG_APPHTTPREPLYMC_TSO_PROBE
	/* TSO diagnostic: each core that served a request sends GSO
	 * TCPv4 frames from its own queue. [Ticket ac1f94c400] */
	mc_tso_probe_tick(now, (unsigned int)core_id);
#endif
}

static int send_pending_response(struct worker_ctx *w, int fd,
				 uint32_t base_events);
static int send_conn_responses(struct worker_ctx *w, int fd);
static int mc_queue_response(struct worker_ctx *w, int fd,
			     const struct tfb_request *req);
static const char *mc_tfb_get_date(int core_id);

#if CONFIG_APPHTTPREPLYMC_NETLOG
/*
 * Network log sink. The EC2 serial console is lossy and lags, so it
 * drops the bbuddy free-path guard and the fd-lock warnings that we
 * need to localize the c=100 fault. Register a stdout console device
 * that copies every log line into a ring, and answer GET /__log with
 * the most recent bytes. The out callback runs under the ukconsole
 * device lock, so it only does a bounded copy under our own leaf lock.
 * The /__log handler must not print, or it would feed itself.
 * [Ticket a9c6945c21]
 */
#define MC_NETLOG_SIZE CONFIG_APPHTTPREPLYMC_NETLOG_SIZE
#define MC_NETLOG_SEND 65536

static char mc_netlog_buf[MC_NETLOG_SIZE];
static size_t mc_netlog_w;
static struct uk_spinlock mc_netlog_lock = UK_SPINLOCK_INITIALIZER();

static __ssz mc_netlog_out(struct uk_console *dev, const char *buf, __sz len)
{
	__sz i;

	(void)dev;
	uk_spin_lock(&mc_netlog_lock);
	for (i = 0; i < len; i++) {
		mc_netlog_buf[mc_netlog_w & (MC_NETLOG_SIZE - 1)] = buf[i];
		mc_netlog_w++;
	}
	uk_spin_unlock(&mc_netlog_lock);
	return len;
}

static const struct uk_console_ops mc_netlog_ops = {.out = mc_netlog_out};
static struct uk_console mc_netlog_dev;

static void mc_netlog_init(void)
{
	uk_console_init(&mc_netlog_dev, "netlog", &mc_netlog_ops,
			UK_CONSOLE_FLAG_STDOUT, UK_CONSOLE_CLASS_NONE);
	uk_console_register(&mc_netlog_dev);
}

/* Copy the most recent up-to-cap bytes of the ring into out. */
static size_t mc_netlog_snapshot(char *out, size_t cap)
{
	size_t w, have, n, s, i;

	uk_spin_lock(&mc_netlog_lock);
	w = mc_netlog_w;
	have = w < (size_t)MC_NETLOG_SIZE ? w : (size_t)MC_NETLOG_SIZE;
	n = have < cap ? have : cap;
	s = w - n;
	for (i = 0; i < n; i++)
		out[i] = mc_netlog_buf[(s + i) & (MC_NETLOG_SIZE - 1)];
	uk_spin_unlock(&mc_netlog_lock);
	return n;
}

static char mc_netlog_body[MC_NETLOG_SEND];

/* Serve the log ring on this diagnostic connection, then close it. */
static void mc_netlog_send_response(struct worker_ctx *w, int fd)
{
	char hdr[128];
	size_t blen, hlen;
	size_t off;

	blen = mc_netlog_snapshot(mc_netlog_body, sizeof(mc_netlog_body));
	hlen = (size_t)snprintf(hdr, sizeof(hdr),
				"HTTP/1.1 200 OK\r\n"
				"Content-Type: text/plain; charset=utf-8\r\n"
				"Content-Length: %u\r\n"
				"Connection: close\r\n\r\n",
				(unsigned int)blen);

	for (off = 0; off < hlen;) {
		ssize_t n = send(fd, hdr + off, hlen - off, 0);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			drive_core_stack(w->worker_id);
			continue;
		}
		return;
	}
	for (off = 0; off < blen;) {
		ssize_t n = send(fd, mc_netlog_body + off, blen - off, 0);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			drive_core_stack(w->worker_id);
			continue;
		}
		return;
	}
}
#endif /* CONFIG_APPHTTPREPLYMC_NETLOG */

/*
 * Read from a connection and queue the responses. Returns -1 when
 * the connection must be dropped.
 *
 * The read path handles HTTP/1.1 pipelining. It parses every whole
 * request in the buffer and queues one response each, in order. A
 * partial tail is carried into the next read. A whole legacy "/"
 * request alone in the buffer keeps the zero-allocation static
 * response, so the wrk benchmark path is byte-for-byte unchanged.
 *
 * Flow control: while the connection's response queue is full the
 * path stops parsing and takes no new bytes from the socket. The
 * unread requests wait in the TCP window, and the path resumes when
 * the send loop drains the queue. No response is ever dropped or
 * reordered. [Ticket e1e4844702] [Ticket 42d43d501d] [Ticket
 * 0f377016a9]
 */
static int handle_readable(struct worker_ctx *w, int fd)
{
	struct mc_conn *c = (fd < MAX_TRACKED_FDS) ? &w->conns[fd] : NULL;
	char *buf = w->recv_buf;
	size_t len = 0, off = 0;
	ssize_t r;

	/* A close that waited for a queued response can fire now. */
	if (c && c->close_after && w->resp_pending[fd] == 0 && !c->q.head)
		return -1;

	/* Queue full: leave the requests in the socket until the
	 * queue drains. Reading more would only grow the parse
	 * pressure while the heap is already at its cap. */
	if (c && !tfb_respq_room(&c->q, &w->pool))
		return 0;

	if (c && c->carry_len) {
		memcpy(buf, c->carry, c->carry_len);
		len = c->carry_len;
		c->carry_len = 0;
	}

	/* A full carry already fills the read buffer: parse it as
	 * is. The r <= 0 branch then stores it back unchanged. */
	if (len >= MC_RECVBUF_SIZE - 1) {
		r = -1;
		errno = EAGAIN;
	} else {
		r = recv(fd, buf + len, MC_RECVBUF_SIZE - 1 - len, 0);
	}
	if (r <= 0) {
		if (r == 0 ||
		    (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
			return -1;
		if (c && len) {
			memcpy(c->carry, buf, len);
			c->carry_len = (uint16_t)len;
		}
		return 0;
	}
	len += (size_t)r;

#if CONFIG_APPHTTPREPLYMC_NETLOG
	if (len >= 10 && strncmp(buf, "GET /__log", 10) == 0) {
		mc_netlog_send_response(w, fd);
		return -1;
	}
#endif

	for (;;) {
		struct tfb_request req;
		int consumed;

		/* Stop before a request that has no queue room. The
		 * bytes stay in the buffer or the socket and are
		 * parsed once the queue drains. */
		if (c && !tfb_respq_room(&c->q, &w->pool))
			break;

		consumed = tfb_parse_request(buf + off, len - off, &req);

		if (consumed == 0)
			break;
		if (consumed < 0)
			return -1;

		w->req_count++;
		off += (size_t)consumed;
#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
		if ((w->req_count % MC_STATS_INTERVAL) == 0)
			printf("httpreply-mc: [stats] core %d: req=%lu "
			       "bytes=%lu\n",
			       w->worker_id, (unsigned long)w->req_count,
			       (unsigned long)w->byte_count);
#endif

		if (req.route == TFB_ROUTE_LEGACY && off == len &&
		    (fd >= MAX_TRACKED_FDS || (w->resp_pending[fd] == 0 &&
					       w->conns[fd].q.head == NULL))) {
			/* One whole legacy request: the original path. */
			w->byte_count += http_resp_len;
			if (fd < MAX_TRACKED_FDS) {
				w->resp_pending[fd] = (uint32_t)http_resp_len;
				if (send_pending_response(
					w, fd, EPOLLIN | EPOLLRDHUP) < 0)
					return -1;
			} else {
				send(fd, http_response, http_resp_len, 0);
			}
			if (!req.keep_alive)
				return -1;
			continue;
		}

		if (mc_queue_response(w, fd, &req) < 0)
			return -1;
	}

	if (off < len) {
		/* A partial request or a flow-controlled tail: carry
		 * the bytes into the next read. */
		size_t tail = len - off;

		if (!c || tail > MC_CONN_CARRY)
			return -1;
		memcpy(c->carry, buf + off, tail);
		c->carry_len = (uint16_t)tail;
		return 0;
	}

	if (c && c->close_after && w->resp_pending[fd] == 0 && !c->q.head)
		return -1;
	return 0;
}

/*
 * Send as many bytes of pending response as the socket accepts.
 */
static int send_pending_response(struct worker_ctx *w, int fd,
				 uint32_t base_events)
{
	uint32_t pending;
	ssize_t n;

	if (fd < 0 || fd >= MAX_TRACKED_FDS)
		return -1;

	pending = w->resp_pending[fd];

	while (pending > 0) {
		n = send(fd, http_response + (http_resp_len - pending), pending,
			 0);
		if (n > 0) {
			pending -= (uint32_t)n;
			continue;
		}

		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
			      errno == ENOBUFS || errno == EBUSY)) {
			drive_core_stack(w->worker_id);
			n = send(fd, http_response + (http_resp_len - pending),
				 pending, 0);
			if (n > 0) {
				pending -= (uint32_t)n;
				continue;
			}
			break;
		}

		return -1;
	}

	w->resp_pending[fd] = pending;
	mc_out_update(w, fd);

	/*
	 * Do not toggle EPOLLOUT here. Under load the epoll poll-chain
	 * update re-enters itself and trips the pollq _tag assert on
	 * UK 0.21. The worker loop retries pending responses every
	 * iteration instead.
	 */
	(void)base_events;
	return pending > 0 ? 1 : 0;
}

/*
 * RFC 1123 Date value for composed responses, re-rendered once per
 * second per worker. The TFB spec allows this rate. time() reads
 * the wall clock; posix-time serves it under nolibc.
 */
static char mc_tfb_date[MC_MAX_WORKERS][TFB_DATE_LEN + 1];
static __nsec mc_tfb_date_last[MC_MAX_WORKERS];

static const char *mc_tfb_get_date(int core_id)
{
	__nsec now = ukplat_monotonic_clock();

	if (mc_tfb_date[core_id][0] == '\0' ||
	    now - mc_tfb_date_last[core_id] >= ukarch_time_sec_to_nsec(1)) {
		mc_tfb_date_last[core_id] = now;
		tfb_render_date(mc_tfb_date[core_id],
				sizeof(mc_tfb_date[core_id]),
				(long long)time(NULL));
	}
	return mc_tfb_date[core_id];
}

/* Drive this worker's stack from the queue send path. */
static void mc_drive_stack(void *arg)
{
	drive_core_stack(((struct worker_ctx *)arg)->worker_id);
}

/*
 * Send composed responses queued on this connection, in queue
 * order. Returns 0 when the queue drained, 1 when the socket is
 * full, -1 on a send fault.
 */
static int send_conn_responses(struct worker_ctx *w, int fd)
{
	struct mc_conn *c = &w->conns[fd];
	int rc;

	rc = tfb_respq_send(&c->q, &w->pool, fd, mc_drive_stack, w);
	mc_out_update(w, fd);
	return rc;
}

/*
 * Compose the response for one routed request and append it to the
 * connection queue, then try to send it. The legacy route reuses
 * the static response bytes. The node comes from the worker pool,
 * so no malloc runs here. Returns -1 when the connection must be
 * dropped, 0 or 1 (socket full) otherwise.
 */
static int mc_queue_response(struct worker_ctx *w, int fd,
			     const struct tfb_request *req)
{
	char tmp[TFB_MAX_RESP];
	const char *date = mc_tfb_get_date(w->worker_id);
	struct mc_conn *c;
	size_t off;
	int len;

	switch (req->route) {
	case TFB_ROUTE_PLAIN:
		len = tfb_compose_plain(tmp, sizeof(tmp), date);
		break;
	case TFB_ROUTE_JSON:
		len = tfb_compose_json(tmp, sizeof(tmp), date);
		break;
	case TFB_ROUTE_LEGACY:
		len = (int)http_resp_len;
		if ((size_t)len > sizeof(tmp))
			return -1;
		memcpy(tmp, http_response, http_resp_len);
		break;
	default:
		len = tfb_compose_404(tmp, sizeof(tmp), date);
		break;
	}
	if (len < 0)
		return -1;

	if (fd >= MAX_TRACKED_FDS) {
		/* Untracked fd: push the small response out directly,
		 * driving the stack while the socket is full. */
		for (off = 0; off < (size_t)len;) {
			ssize_t n = send(fd, tmp + off, (size_t)len - off, 0);

			if (n > 0) {
				off += (size_t)n;
				continue;
			}
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
				      errno == ENOBUFS || errno == EBUSY)) {
				drive_core_stack(w->worker_id);
				continue;
			}
			return -1;
		}
		w->byte_count += (unsigned long)len;
		return 0;
	}

	c = &w->conns[fd];
	/* handle_readable() checked tfb_respq_room() before parsing,
	 * so a failure here cannot happen. Drop the connection if it
	 * ever does. */
	if (tfb_respq_push(&c->q, &w->pool, tmp, len) != 0)
		return -1;
	w->byte_count += (unsigned long)len;

	if (!req->keep_alive)
		c->close_after = 1;

	return send_conn_responses(w, fd);
}

/*
 * Return queued response nodes to the pool and reset per-connection
 * parser state. The worker owns its conns table, so no lock is
 * needed.
 */
static void mc_conn_reset(struct worker_ctx *w, int fd)
{
	struct mc_conn *c = &w->conns[fd];

#if CONFIG_APPHTTPREPLYMC_CONSOLE_STATS
	/*
	 * Count responses dropped before draining apart from the
	 * lifetime histogram. [Ticket d1d7572392]
	 */
	w->prof.life_drop += c->q.count;
#endif
	tfb_respq_reset(&c->q, &w->pool);
	c->carry_len = 0;
	c->close_after = 0;
}

/*
 * Drop a connection: clear its pending bytes, remove it from epoll,
 * and close the socket descriptor.
 */
/*
 * The fd table (uk_fmap) is lock-free: index allocation uses an atomic
 * bitmap and slot access uses atomic exchange with retry. lwIP's socket
 * layer guards its own table with SYS_ARCH_PROTECT. So no app-level fd
 * lock is needed. An earlier mc_fd_lock serialized accept/close/listen,
 * but holding it across lwIP calls inverted the lock order against the
 * lwIP lock and deadlocked two cores. [Ticket a9c6945c21]
 */
static void drop_connection(struct worker_ctx *w, int fd)
{
	if (w->conn_count > 0)
		w->conn_count--;

	if (fd >= 0 && fd < MAX_TRACKED_FDS) {
		w->resp_pending[fd] = 0;
		mc_out_bit_clear(w, fd);
		mc_conn_reset(w, fd);
	}

	if (fd >= 0) {
		epoll_ctl(w->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
		close(fd);
	}
}

/*
 * Create an independent listener socket on LISTEN_PORT with SO_REUSEPORT.
 * Each core creates its own listener inside its local lwIP state.
 */
static int create_core_listener(int core_id)
{
	struct sockaddr_in addr;
	int opt = 1;
	int fd;
	struct tcp_pcb_listen *l;

	printf("httpreply-mc: core %d create_core_listener starting (lwip_core "
	       "%u, pcpu_idx %lu)\n",
	       core_id, lwip_current_core_id(),
	       (unsigned long)uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx));

	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		printf("httpreply-mc: [ERR] socket failed: errno %d\n", errno);
		return -1;
	}

	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
		printf("httpreply-mc: [ERR] SO_REUSEADDR failed: errno %d\n",
		       errno);
		close(fd);
		return -1;
	}

	if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) {
		printf("httpreply-mc: [ERR] SO_REUSEPORT failed: errno %d\n",
		       errno);
		close(fd);
		return -1;
	}

	configure_socket_options(fd);

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(LISTEN_PORT);

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		printf("httpreply-mc: [ERR] bind failed: errno %d\n", errno);
		close(fd);
		return -1;
	}

	if (listen(fd, BACKLOG) < 0) {
		printf("httpreply-mc: [ERR] listen failed: errno %d\n", errno);
		close(fd);
		return -1;
	}

	l = lwip_get_core_state()->tcp_listen_pcbs.listen_pcbs;
	printf("httpreply-mc: core %d listener fd=%d (lwip_core %u, "
	       "listen_pcb=%p)\n",
	       core_id, fd, lwip_current_core_id(), (void *)l);

	return fd;
}

/*
 * Sleep this vCPU for at most ns nanoseconds.
 *
 * The KVM platform implements this with a real halt: it arms this
 * core's own LAPIC one-shot timer for the wake, then executes
 * sti; hlt. The vCPU leaves the run queue for the whole sleep, so
 * an idle core uses no host CPU. The wake is the core's own timer
 * interrupt or its queue MSI, whichever comes first.
 * [Ticket 597c1b9731, Ticket a5b91e7993]
 */
static inline void mc_idle_sleep(int core_id, uint64_t ns)
{
	unsigned long flags;
	__nsec now;

	/*
	 * Re-arm this core's queue interrupt before halting. A
	 * completion that posted while the queue was masked does not
	 * fire an MSI later. Writing the unmask register here makes
	 * the device signal any pending completion now, so the halt
	 * below either does not happen or ends immediately. ENA only:
	 * on any other driver the call would cast the wrong private
	 * data. [Ticket 2212657476]
	 */
	{
		struct uk_netdev *dev = mc_ena_netdev();

		if (dev)
			ena_netdev_rearm_cq_intr(dev, (uint16_t)core_id);
	}

	flags = uk_lcpu_save_irqf();
	uk_lcpu_disable_irq();
	now = ukplat_monotonic_clock();
	uk_lcpu_halt_irq_until((uint64_t)(now + ns));
	uk_lcpu_irqs_handle_pending();
	uk_lcpu_restore_irqf(flags);
}

/*
 * Report whether this core's lwIP instance still owns an active TCP
 * connection. A tracked fd can close (drop_connection) while its pcb
 * stays in the retransmit queue waiting for an ACK. The fd count then
 * reads zero but the flow is still live, so the core must keep
 * polling its queue. [Ticket 1152cbcaca]
 */
static int mc_core_has_pcb(void)
{
	struct lwip_core_state *cs = lwip_get_core_state();

	if (cs == NULL)
		return 0;

	return cs->tcp_active_pcbs != NULL;
}

/*
 * Retry the queued output owed on one fd. Split out of the worker
 * loop scan so both scan variants share it. Return true when the
 * retry did socket work. [Ticket 42c8bd1c99]
 */
static bool mc_retry_fd(struct worker_ctx *w, int fd2)
{
	int rc;

	if (w->resp_pending[fd2] > 0) {
		rc = send_pending_response(w, fd2, EPOLLIN | EPOLLRDHUP);
		if (rc < 0) {
			drop_connection(w, fd2);
		} else {
			/*
			 * The response fully went out. The EPOLLIN
			 * guard above skips reads while a response
			 * is pending, and the event for data that
			 * arrived meanwhile may not repeat. Drain
			 * the socket now. [Ticket 1152cbcaca]
			 */
			if (rc == 0 && handle_readable(w, fd2) < 0)
				drop_connection(w, fd2);
			return true;
		}
	} else if (w->conns[fd2].q.head != NULL) {
		/* A composed response is queued but the socket was
		 * full. Retry it, then close or drain as the
		 * request asked. [Ticket e1e4844702]
		 */
		rc = send_conn_responses(w, fd2);
		if (rc < 0) {
			drop_connection(w, fd2);
		} else {
			if (rc == 0 && w->conns[fd2].close_after)
				drop_connection(w, fd2);
			else if (rc == 0 && handle_readable(w, fd2) < 0)
				drop_connection(w, fd2);
			return true;
		}
	} else {
		/* Stale bit: nothing is owed on this fd. */
		mc_out_bit_clear(w, fd2);
	}
	return false;
}

/*
 * Run-to-completion worker engine. Bound to a single dedicated core
 * and its assigned hardware queue pair.
 */
static __noreturn void run_to_completion_worker(int core_id)
{
	unsigned long cpu = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	struct worker_ctx *w = &mc_workers[core_id];
	struct epoll_event events[MAX_EVENTS];
	struct epoll_event ev;
	struct uk_netdev *dev;
	struct ib_state ib;
	unsigned long rx_prev, tx_prev;
	int server_fd;
	int n, i;

	/*
	 * Queue pair core_id must stay on CPU core_id. Each per-core
	 * heap is lock-free, so a worker on another CPU writes a free
	 * list that its owner also writes. Report it at startup.
	 * [Ticket f47bdd0ed1]
	 */
	if (cpu != (unsigned long)core_id)
		printf("httpreply-mc: [ERR] worker %d runs on CPU %lu: "
		       "queue pair %d is not single-owner\n",
		       core_id, cpu, core_id);

	mc_percore_alloc_selftest(core_id);

	server_fd = create_core_listener(core_id);
	if (server_fd < 0) {
		printf(
		    "httpreply-mc: [ERR] core %d failed to create listener\n",
		    core_id);
		for (;;)
			uk_sched_yield();
	}
	w->listener_fd = server_fd;

	ev.events = EPOLLIN;
	ev.data.fd = server_fd;
	if (epoll_ctl(w->epoll_fd, EPOLL_CTL_ADD, server_fd, &ev) < 0) {
		printf("httpreply-mc: [ERR] core %d failed to add listener to "
		       "epoll: errno %d\n",
		       core_id, errno);
		close(server_fd);
		for (;;)
			uk_sched_yield();
	}

	printf("httpreply-mc: [INFO] core %d listening on port %d (queue pair "
	       "%d)\n",
	       core_id, LISTEN_PORT, core_id);

	/*
	 * Idle backoff state for this core. Work is detected from the
	 * cumulative packet counters of this core's hardware queues, so
	 * an iteration counts as work even when it produces no epoll
	 * event (for example a timer-driven retransmit).
	 */
	dev = mc_ena_netdev();
	ib_init(&ib, ukplat_monotonic_clock());
	rx_prev = dev ? ena_netdev_rxq_pkts(dev, (uint16_t)core_id) : 0UL;
	tx_prev = dev ? ena_netdev_txq_pkts(dev, (uint16_t)core_id) : 0UL;

	for (;;) {
		int work;
		uint64_t sleep_ns;
#if MC_LOOP_PROF
		uint64_t tp = ukplat_monotonic_clock();
#endif

#if MC_LOOP_PROF
		w->prof.iters++;
		if (w->prof.last_iter_end) {
			uint64_t gap = tp - w->prof.last_iter_end;

			if (gap <= 10000)
				w->prof.gap_le10++;
			else if (gap <= 50000)
				w->prof.gap_le50++;
			else if (gap <= 200000)
				w->prof.gap_le200++;
			else
				w->prof.gap_gt200++;
		}
#endif

		drive_core_stack(core_id);
#if MC_LOOP_PROF
		{
			uint64_t t = ukplat_monotonic_clock();

			w->prof.t_drive += t - tp;
			tp = t;
		}
#endif

		n = epoll_wait(w->epoll_fd, events, MAX_EVENTS, 0);
#if MC_LOOP_PROF
		{
			uint64_t t = ukplat_monotonic_clock();

			w->prof.t_epoll += t - tp;
			tp = t;
		}
#endif
		if (n < 0) {
			if (errno == EINTR)
				continue;
			printf(
			    "httpreply-mc: [ERR] core %d epoll_wait errno %d\n",
			    core_id, errno);
			continue;
		}

		for (i = 0; i < n; i++) {
			uint32_t base_events = EPOLLIN | EPOLLRDHUP;
			int fd = events[i].data.fd;

			if (fd == server_fd) {
				for (;;) {
					struct sockaddr_in client_addr;
					socklen_t client_len =
					    sizeof(client_addr);
					int cfd;

					cfd = accept4(
					    server_fd,
					    (struct sockaddr *)&client_addr,
					    &client_len, SOCK_NONBLOCK);
					if (cfd < 0)
						break;

					configure_socket_options(cfd);

					ev.events = EPOLLIN | EPOLLRDHUP;
					ev.data.fd = cfd;
					if (epoll_ctl(w->epoll_fd,
						      EPOLL_CTL_ADD, cfd,
						      &ev) < 0) {
						close(cfd);
						break;
					}
					w->conn_count++;
				}
				continue;
			}

			if (events[i].events &
			    (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
				drop_connection(w, fd);
				continue;
			}

			if (fd < MAX_TRACKED_FDS &&
			    (w->resp_pending[fd] > 0 ||
			     w->conns[fd].q.head != NULL)) {
				int rc;

				if (!(events[i].events & EPOLLOUT))
					continue;
				if (w->resp_pending[fd] > 0)
					rc = send_pending_response(w, fd,
								   base_events);
				else
					rc = send_conn_responses(w, fd);
				if (rc < 0)
					drop_connection(w, fd);
				continue;
			}

			if (events[i].events & (EPOLLIN | EPOLLRDNORM)) {
				if (handle_readable(w, fd) < 0)
					drop_connection(w, fd);
			}
		}
#if MC_LOOP_PROF
		{
			uint64_t t = ukplat_monotonic_clock();

			w->prof.t_events += t - tp;
			tp = t;
		}
#endif

		/*
		 * Idle backoff. This iteration found work if an epoll
		 * event fired or a packet moved on this core's queues.
		 * The policy (idlebackoff.h) decides whether to sleep
		 * and for how long. [Ticket 597c1b9731]
		 */
		work = (n > 0);

		/*
		 * Retry any response that a previous send() left
		 * partial. The EPOLLOUT path is avoided (see
		 * send_pending_response), so drive retries from the
		 * loop directly. The bitmap lists the candidate fds,
		 * so the scan cost tracks the queued output, not the
		 * fd table size. [Ticket 68b37524bb]
		 */
		{
#if CONFIG_APPHTTPREPLYMC_RETRY_SUMMARY
			/*
			 * Two-level scan. With the summary an empty
			 * queue costs MC_SUMMARY_WORDS loads, not the
			 * whole fd bitmap. [Ticket 42c8bd1c99]
			 */
			uint32_t si;

			for (si = 0; si < MC_SUMMARY_WORDS; si++) {
				uint32_t s = w->out_summary[si];

				while (s) {
					uint32_t wi =
					    si * 32 + __builtin_ctz(s);
					uint32_t bits = w->out_pending[wi];

					s &= s - 1;
					while (bits) {
						int fd2 = (int)wi * 32 +
							  __builtin_ctz(bits);

						bits &= bits - 1;
						work |= mc_retry_fd(w, fd2);
					}
				}
			}
#else
			uint32_t wi;

			for (wi = 0; wi < MC_PENDING_WORDS; wi++) {
				uint32_t bits = w->out_pending[wi];

				while (bits) {
					int fd2 =
					    (int)wi * 32 + __builtin_ctz(bits);

					bits &= bits - 1;
					work |= mc_retry_fd(w, fd2);
				}
			}
#endif
		}
#if MC_LOOP_PROF
		{
			uint64_t t = ukplat_monotonic_clock();

			w->prof.t_retry += t - tp;
			tp = t;
		}
#endif

		/*
		 * Keep the active (busy) backoff regime while this
		 * core has open connections or a live pcb. The device
		 * delays TX completion for a queue whose core sleeps,
		 * so a connected flow must stay polled. A pcb can
		 * outlive its tracked fd while it retransmits, so
		 * check both. Idle cores with no flow still fall
		 * through to deep sleep.
		 */
		work |= (w->conn_count > 0) || mc_core_has_pcb();

		if (dev) {
			unsigned long rx_now, tx_now;

			rx_now = ena_netdev_rxq_pkts(dev, (uint16_t)core_id);
			tx_now = ena_netdev_txq_pkts(dev, (uint16_t)core_id);
			work |= (rx_now > rx_prev) || (tx_now > tx_prev);
			rx_prev = rx_now;
			tx_prev = tx_now;
		}

		sleep_ns = ib_tick(&ib, ukplat_monotonic_clock(), work);
#if MC_LOOP_PROF
		{
			uint64_t t = ukplat_monotonic_clock();

			w->prof.t_workflag += t - tp;
			tp = t;
		}
#endif

		if (sleep_ns) {
			mc_idle_sleep(core_id, sleep_ns);
#if MC_LOOP_PROF
			w->prof.t_sleepacct += ukplat_monotonic_clock() - tp;
#endif
		}
#if MC_LOOP_PROF
		w->prof.last_iter_end = ukplat_monotonic_clock();
#endif
	}
}

static __noreturn void worker_thread(void *arg)
{
	struct worker_ctx *w = (struct worker_ctx *)arg;
	run_to_completion_worker(w->worker_id);
}

/* SYSCALL entrance stub. plat/common/x86/syscall.S defines it when
 * CONFIG_HAVE_SYSCALL is on, and plat/kvm/x86/setup.c programs it
 * into MSR_LSTAR on the BSP only. INIT clears these MSRs on an AP.
 * QEMU shows LSTAR as zero on vCPU 1, so the first user syscall on
 * that CPU jumps to address 0 until this CPU programs the MSRs.
 * Builds without the syscall shim, such as the app-elfloader kernel,
 * need this fix. A standalone app kernel with CONFIG_HAVE_SYSCALL
 * off never runs the SYSCALL instruction, so it builds the MSRs out.
 * [Ticket 25834da0d9] */
#if defined(CONFIG_HAVE_SYSCALL) && CONFIG_HAVE_SYSCALL
extern void _ukplat_syscall(void);
#endif /* CONFIG_HAVE_SYSCALL */

/* AP entry thunk. The trampoline runs on the boot page table, which
 * identity-maps the first 4 GiB only, while the ELF loader places the
 * AP stack above that range. It also leaves EFER without SCE and NXE
 * while the live page table marks data pages NX. The thunk fixes both
 * before any stack use, then jumps to the C entry. It writes EFER
 * through the K6-compatible MSR number that Unikraft uses
 * (0xc0000080), then loads the BSP CR3 stored in fn.user of the
 * target lcpu slot. [Tickets 02a56a74e4, 25834da0d9] */
__attribute__((noinline, used)) static __noreturn void
mc_secondary_main(void *arg);

__attribute__((naked)) static __noreturn void mc_ap_entry(void *arg)
{
	__asm__ volatile("mov $0xc0000080, %%ecx\n\t"
			 "rdmsr\n\t"
			 "or $0x801, %%eax\n\t"
			 "wrmsr\n\t"
			 "mov %c0(%%rdi), %%rax\n\t"
			 "mov %%rax, %%cr3\n\t"
			 "xor %%rbp, %%rbp\n\t"
			 "jmp mc_secondary_main\n" ::"i"(
			     __builtin_offsetof(struct uk_lcpu, fn.user))
			 : "memory");
}

static __noreturn void mc_secondary_main(void *arg)
{
	struct uk_lcpu *this_lcpu = (struct uk_lcpu *)arg;
	struct uk_sched *sec_s;
	unsigned int cpu;
	int r;

	/* Program the per-CPU SYSCALL MSRs that the BSP-only setup
	 * path leaves clear after INIT. See the note above. */
#if defined(CONFIG_HAVE_SYSCALL) && CONFIG_HAVE_SYSCALL
	uk_arch_x86_64_wrmsrl(UK_ARCH_X86_64_MSR_STAR,
			      (0x08ULL << 48) | (0x08ULL << 32));
	uk_arch_x86_64_wrmsrl(UK_ARCH_X86_64_MSR_LSTAR,
			      (__uptr)_ukplat_syscall);
	uk_arch_x86_64_wrmsrl(
	    UK_ARCH_X86_64_MSR_SYSCALL_MASK,
	    UK_ARCH_X86_64_RFLAGS_TF | UK_ARCH_X86_64_RFLAGS_DF |
		UK_ARCH_X86_64_RFLAGS_IF | UK_ARCH_X86_64_RFLAGS_AC |
		UK_ARCH_X86_64_RFLAGS_NT);
#endif /* CONFIG_HAVE_SYSCALL */

	r = uk_lcpu_init(this_lcpu);
	if (unlikely(r))
		uk_lcpu_halt();

	/*
	 * The BSP created and registered this CPU's scheduler before
	 * it released the APs. uk_sched_register() changes the global
	 * scheduler list without a lock, so APs must not register at
	 * the same time. [Ticket 25834da0d9]
	 */
	cpu = (unsigned int)uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	if (cpu >= MC_MAX_WORKERS) {
		printf("httpreply-mc: [ERR] cpu %u is outside the worker table "
		       "(%d)\n",
		       cpu, MC_MAX_WORKERS);
		uk_lcpu_halt();
	}
	sec_s = mc_cpu_sched[cpu];
	if (unlikely(!sec_s)) {
		printf("httpreply-mc: [ERR] cpu %u has no scheduler\n", cpu);
		uk_lcpu_halt();
	}

	/*
	 * Give this init context the same facilities uk_sys_init()
	 * gives the BSP context: a UKTLS area and an auxiliary stack.
	 * A posix thread created later on this scheduler asserts that
	 * its creating context carries UKTLS. [Ticket 25834da0d9]
	 */
	{
		struct uk_alloc *a = uk_alloc_get_default();
		struct ukarch_auxspcb *auxspcb;
		void *tls, *auxstack;
		__uptr uktlsp, auxsp;

		tls = uk_memalign(a, ukarch_tls_area_align(),
				  ukarch_tls_area_size());
		if (!tls)
			uk_lcpu_halt();
		ukarch_tls_area_init(tls);
		uktlsp = ukarch_tls_tlsp(tls);
		uk_lcpu_tlsp_set(uktlsp);

		auxstack = uk_memalign(a, UKARCH_AUXSP_ALIGN, 0x800u);
		if (!auxstack)
			uk_lcpu_halt();
		auxsp = ukarch_gen_sp(auxstack, 0x800u);
		ukarch_auxsp_init(auxsp);
		auxspcb = ukarch_auxsp_get_cb(auxsp);
		if (!auxspcb)
			uk_lcpu_halt();
		ukarch_auxspcb_set_uktlsp(auxspcb, uktlsp);
		uk_lcpu_set_auxsp(auxsp);
	}

	/* Bind this context as the init thread of this CPU's
	 * scheduler. uk_sched_start() records the CPU binding. */
	uk_sched_start(sec_s);

	/* BUSY0 -> IDLE. This is the state the idle path expects. */
	uk_dec(&this_lcpu->state);

	uk_lcpu_enable_irq();

	while (1)
		uk_sched_yield();
}

static void mc_boot_secondary_cores(void)
{
#if CONFIG_HAVE_SMP && (CONFIG_UKPLAT_CPU_MAXCOUNT > 1)
	struct uk_alloc *a = uk_alloc_get_default();
	__u64 ap_idx[MC_MAX_WORKERS];
	__uptr ap_sp[MC_MAX_WORKERS];
	__uptr ap_entry[MC_MAX_WORKERS];
	unsigned int num_aps = 0;
	unsigned int i;
	int rc;

	for (i = 1; i < MC_MAX_WORKERS && i < CONFIG_UKPLAT_CPU_MAXCOUNT; i++) {
		struct uk_sched *sec_s;
		void *stk;

		if (!mc_core_has_percore_alloc(i)) {
			printf("httpreply-mc: [INFO] core %u not started: "
			       "no per-core allocator bound\n",
			       (unsigned)i);
			continue;
		}

		stk = uk_malloc(a, 16384);
		if (!stk)
			continue;
		/*
		 * Fault in every stack page on the BSP. Paging maps
		 * heap pages on demand. An AP takes the page fault
		 * before it loads an IDT, which ends in a triple
		 * fault. Writing the pages here makes them present in
		 * the page table the AP loads. [Ticket 25834da0d9]
		 */
		memset(stk, 0, 16384);

		/*
		 * Create and register this AP's scheduler here, on
		 * the BSP only, and publish it before the release.
		 * uk_sched_register() changes the global scheduler
		 * list without a lock, and worker i needs this
		 * scheduler under CPU i. [Tickets f47bdd0ed1,
		 * 25834da0d9]
		 */
		sec_s = uk_schedcoop_create(a, a, a, a);
		if (unlikely(!sec_s)) {
			printf("httpreply-mc: [ERR] schedcoop create failed "
			       "for lcpu %u\n",
			       (unsigned)i);
			continue;
		}
		mc_cpu_sched[i] = sec_s;

		ap_idx[num_aps] = i;
		ap_sp[num_aps] = (__uptr)stk + 16384;
		ap_entry[num_aps] = (__uptr)mc_ap_entry;
		num_aps++;
	}

	if (num_aps > 0) {
		unsigned int started = num_aps;
		unsigned int j;

		/*
		 * Hand the BSP page table base to each AP slot. The
		 * thunk in mc_ap_entry loads it before using the
		 * stack. [Ticket 25834da0d9]
		 */
		{
			__u64 cr3;

			__asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3));
			for (j = 0; j < num_aps; j++)
				uk_pcpuvar_lval(ap_idx[j], uk_lcpus).fn.user =
				    (void *)(__uptr)cr3;
		}

		rc = uk_lcpu_start(ap_idx, &started, ap_sp, ap_entry, 0);
		if (rc != 0)
			printf("httpreply-mc: [ERR] uk_lcpu_start failed: %d\n",
			       rc);

		for (j = 0; j < started; j++) {
			struct uk_lcpu *lcpu =
			    &uk_pcpuvar_lval(ap_idx[j], uk_lcpus);
			unsigned long spins;
			int online = 0;

			/*
			 * Bounded wait for the AP to come online.
			 * uk_load_n reloads the state on every
			 * iteration. A plain read can be hoisted out
			 * of this spin loop. [Ticket 25834da0d9]
			 */
			for (spins = 0; spins < 200000000UL; spins++) {
				if (uk_lcpu_state_is_online(
					uk_load_n(&lcpu->state))) {
					online = 1;
					break;
				}
				__asm__ __volatile__("pause");
			}
			if (!online) {
				printf("httpreply-mc: [WARN] lcpu %u did not "
				       "come online\n",
				       (unsigned)ap_idx[j]);
				continue;
			}

			/*
			 * The BSP published mc_cpu_sched[i] before the
			 * release, so the scheduler is ready once the
			 * CPU is online.
			 */
		}
	}
#endif
}

int main(int argc, char **argv)
{
	int i;

	(void)argc;
	(void)argv;

#if defined(CONFIG_APPHTTPREPLYMC_PROBE_HALT) &&                               \
    CONFIG_APPHTTPREPLYMC_PROBE_HALT
	/*
	 * DIAGNOSTIC [Ticket da09e89ac1]: stop here. The ENA driver
	 * already negotiated LLQ during bus probe. On Nitro v4+ the
	 * host console ring holds about 2.8 KB, so repeat the LLQ
	 * verdict as the last line, then park. Starting the server
	 * here would flood the ring and push the verdict out of the
	 * tail before get-console-output polls it. Never build a
	 * measured run with this option on.
	 */
	printf("httpreply-mc: [DIAGNOSTIC] %s\n",
	       ena_pci_config_path_snapshot());
	if (*ena_pci_ecam_diag_snapshot())
		printf("httpreply-mc: [DIAGNOSTIC] %s\n",
		       ena_pci_ecam_diag_snapshot());
	if (*ena_pci_bar_assign_snapshot())
		printf("httpreply-mc: [DIAGNOSTIC] %s\n",
		       ena_pci_bar_assign_snapshot());
	if (*ena_pci_bridge_tree_snapshot())
		printf("httpreply-mc: [DIAGNOSTIC] %s\n",
		       ena_pci_bridge_tree_snapshot());
	if (*ena_offload_caps_snapshot())
		printf("httpreply-mc: [DIAGNOSTIC] %s\n",
		       ena_offload_caps_snapshot());
	printf("httpreply-mc: [DIAGNOSTIC] %s\n", ena_llq_verdict_snapshot());
	printf("httpreply-mc: [DIAGNOSTIC] probe halt, no further output\n");
	for (;;)
		uk_lcpu_halt();
	return 0;
#endif

#if CONFIG_APPHTTPREPLYMC_NETLOG
	mc_netlog_init();
#endif

	printf("\n=============================================\n");
	printf(" Unikraft HTTP Benchmark Server (lib-ena-mc)\n");
	printf(" Port: %d (TCP)\n", LISTEN_PORT);
	printf(" Mode: Shared-nothing run-to-completion (NO_SYS)\n");
	printf(" Driver: AWS ENA multi-queue\n");
	printf(" Stack: lwIP per-core state (SO_REUSEPORT)\n");
	printf("=============================================\n\n");

	mc_percore_alloc_init();

	mc_boot_secondary_cores();

	/*
	 * Count the CPUs that published a scheduler. Worker i runs on
	 * CPU i, so a CPU with no entry has no worker. [Ticket f47bdd0ed1]
	 */
	mc_nworkers = 1;
	for (i = 1; i < MC_MAX_WORKERS && i < (int)CONFIG_UKPLAT_CPU_MAXCOUNT;
	     i++) {
		if (mc_get_sched(i) != NULL)
			mc_nworkers++;
	}

	printf("httpreply-mc: detected %d worker cores\n", mc_nworkers);
	if (netif_default) {
		printf("httpreply-mc: [INFO] netif %c%c%u IP %s gw %s\n",
		       netif_default->name[0], netif_default->name[1],
		       netif_default->num,
		       ip4addr_ntoa(netif_ip4_addr(netif_default)),
		       ip4addr_ntoa(netif_ip4_gw(netif_default)));

		if (!ip4_addr_isany_val(*netif_ip4_gw(netif_default))) {
			const ip4_addr_t *gw = netif_ip4_gw(netif_default);
			struct lwip_core_state *cs0;
			int resolved = 0;
			unsigned long spins;

			/*
			 * Best-effort early resolution. With DHCP the gateway
			 * is unknown at this point and resolution is deferred
			 * to runtime: core 0 resolves the gateway on its first
			 * off-subnet transmit and the sync in
			 * drive_core_stack() carries the MAC to the other
			 * cores.
			 */
			printf("httpreply-mc: resolving gateway %s ARP...\n",
			       ip4addr_ntoa(gw));
			etharp_request(netif_default, gw);

			for (spins = 0; spins < 20000000UL; spins++) {
				drive_core_stack(0);
				cs0 = lwip_get_core_state_by_id(0);
				for (i = 0; i < ARP_TABLE_SIZE; i++) {
					if (cs0->arp_table[i].state >=
						MC_ARP_STATE_STABLE &&
					    cs0->arp_table[i].ipaddr.addr ==
						gw->addr) {
						resolved = 1;
						break;
					}
				}
				if (resolved)
					break;
				if ((spins % 2000000UL) == 0 && spins > 0)
					etharp_request(netif_default, gw);
			}

			if (resolved) {
				printf("httpreply-mc: gateway ARP resolved to "
				       "%02x:%02x:%02x:%02x:%02x:%02x\n",
				       cs0->arp_table[i].ethaddr.addr[0],
				       cs0->arp_table[i].ethaddr.addr[1],
				       cs0->arp_table[i].ethaddr.addr[2],
				       cs0->arp_table[i].ethaddr.addr[3],
				       cs0->arp_table[i].ethaddr.addr[4],
				       cs0->arp_table[i].ethaddr.addr[5]);
				/*
				 * Mark the core 0 entry static so the table
				 * recycling never evicts it, and publish the
				 * MAC. Each worker adopts the MAC in its own
				 * ARP table during its first stack drive.
				 */
				if (etharp_add_static_entry(
					gw, &cs0->arp_table[i].ethaddr) !=
				    ERR_OK)
					printf("httpreply-mc: [WARN] failed to "
					       "make gateway entry static\n");
				mc_arp_publish();
			} else {
				printf("httpreply-mc: [WARN] gateway ARP "
				       "resolution timed out\n");
			}
		}
	}

	for (i = 0; i < MC_MAX_WORKERS && i < (int)CONFIG_UKPLAT_CPU_MAXCOUNT;
	     i++) {
		mc_workers[i].worker_id = i;
		mc_workers[i].epoll_fd = epoll_create1(0);
		if (mc_workers[i].epoll_fd < 0) {
			printf("httpreply-mc: [ERR] epoll_create1 failed for "
			       "worker %d\n",
			       i);
			return 1;
		}
		mc_workers[i].recv_buf = malloc(MC_RECVBUF_SIZE);
		mc_workers[i].resp_pending =
		    calloc(MAX_TRACKED_FDS, sizeof(uint32_t));
		mc_workers[i].out_pending =
		    calloc(MC_PENDING_WORDS, sizeof(uint32_t));
		mc_workers[i].conns =
		    calloc(MAX_TRACKED_FDS, sizeof(struct mc_conn));
		if (!mc_workers[i].recv_buf || !mc_workers[i].resp_pending ||
		    !mc_workers[i].out_pending || !mc_workers[i].conns) {
			printf("httpreply-mc: [ERR] worker %d table alloc "
			       "failed\n",
			       i);
			return 1;
		}
		/* One fixed response-node pool per worker, sized
		 * TFB_RESPQ_SLOTS slots. Built once at start; the
		 * routed hot path never mallocs. [Ticket 0f377016a9] */
		mc_workers[i].pool_slots =
		    malloc(TFB_RESPQ_SLOTS * sizeof(struct tfb_resp));
		if (mc_workers[i].pool_slots)
			tfb_pool_init(&mc_workers[i].pool,
				      mc_workers[i].pool_slots,
				      TFB_RESPQ_SLOTS);
		else
			printf("httpreply-mc: [ERR] worker %d response pool "
			       "alloc failed\n",
			       i);
		mc_workers[i].conn_count = 0;
		mc_workers[i].req_count = 0;
		mc_workers[i].byte_count = 0;
	}

	for (i = 1; i < MC_MAX_WORKERS && i < (int)CONFIG_UKPLAT_CPU_MAXCOUNT;
	     i++) {
		struct uk_sched *ws = mc_get_sched(i);
		struct uk_thread *th;

		if (ws == NULL) {
			/*
			 * Worker i polls queue pair i. On another CPU it
			 * shares a lock-free per-core heap with that CPU's
			 * worker. Say so now instead of faulting later.
			 * [Ticket f47bdd0ed1]
			 */
			if (mc_core_has_percore_alloc(i))
				printf(
				    "httpreply-mc: [WARN] core %d has no "
				    "scheduler: "
				    "worker %d will not run on its own CPU\n",
				    i, i);
			ws = uk_sched_current();
		}

		th = uk_sched_thread_create(ws, worker_thread, &mc_workers[i],
					    "worker");
		if (th == NULL) {
			printf(
			    "httpreply-mc: [ERR] failed to start worker %d\n",
			    i);
			return 1;
		}
	}

	run_to_completion_worker(0);

	return 0;
}
