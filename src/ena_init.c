/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#include "ena.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Bounded poll budget for init commands (500ms at 100us per poll). */
#define ENA_INIT_MAX_POLLS 5000

#if defined(__Unikraft__)
/* DIAGNOSTIC [Ticket da09e89ac1, 50409718fd]: copy of the last
 * offload caps line for the probe-halt re-print. */
static char s_offload_caps[128];

const char *ena_offload_caps_snapshot(void)
{
	return s_offload_caps;
}
#else
const char *ena_offload_caps_snapshot(void)
{
	return "";
}
#endif

static size_t ena_copy_str(char *dst, size_t cap, const char *src)
{
	size_t len = strlen(src);

	if (len >= cap)
		len = cap - 1;
	memcpy(dst, src, len);
	dst[len] = '\0';
	return len;
}

static int ena_init_exec(struct ena_adapter *adapter, uint8_t opcode,
			 const void *req, size_t req_len, void *resp,
			 size_t resp_cap)
{
	return ena_admin_exec_cmd(adapter, opcode, req, req_len, resp, resp_cap,
				  NULL, ENA_INIT_MAX_POLLS);
}

int ena_init_get_device_attributes(struct ena_adapter *adapter)
{
	struct ena_admin_get_feat_inline req;
	const struct ena_admin_device_attr_feature_desc *attr;
	uint32_t resp[14];
	int ret;

	if (!adapter)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	req.feat_common.feature_id = ENA_ADMIN_DEVICE_ATTRIBUTES;

	ret = ena_init_exec(adapter, ENA_ADMIN_GET_FEATURE, &req, sizeof(req),
			    resp, sizeof(resp));
	if (ret)
		return ret;

	attr = (const struct ena_admin_device_attr_feature_desc *)resp;

	adapter->impl_id = attr->impl_id;
	adapter->device_version = attr->device_version;
	adapter->supported_features = attr->supported_features;
	adapter->attr_caps = attr->capabilities;
	adapter->phys_addr_width = attr->phys_addr_width;
	adapter->virt_addr_width = attr->virt_addr_width;
	memcpy(adapter->mac_addr, attr->mac_addr, 6);
	adapter->max_mtu = (uint16_t)attr->max_mtu;

	return 0;
}

#define ENA_SPEC_MAX_QUEUES 256
#define ENA_SPEC_MAX_DEPTH 4096
#define ENA_SPEC_MIN_DEPTH 4

static uint16_t clamp_queue_depth(uint32_t raw_depth)
{
	uint32_t d = raw_depth;
	if (d > ENA_SPEC_MAX_DEPTH)
		d = ENA_SPEC_MAX_DEPTH;
	if (d < ENA_SPEC_MIN_DEPTH)
		d = ENA_SPEC_MIN_DEPTH;
	/* Round down to power of two */
	while ((d & (d - 1)) != 0)
		d = d & (d - 1);
	return (uint16_t)d;
}

static uint16_t clamp_queue_num(uint32_t raw_num)
{
	if (raw_num > ENA_SPEC_MAX_QUEUES)
		return ENA_SPEC_MAX_QUEUES;
	if (raw_num == 0)
		return 1;
	return (uint16_t)raw_num;
}

int ena_init_get_queue_limits(struct ena_adapter *adapter)
{
	struct ena_admin_get_feat_inline req;
	const struct ena_admin_queue_feature_desc *q;
	uint32_t resp[14];
	int ret;

	if (!adapter)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	req.feat_common.feature_id = ENA_ADMIN_MAX_QUEUES_NUM;

	ret = ena_init_exec(adapter, ENA_ADMIN_GET_FEATURE, &req, sizeof(req),
			    resp, sizeof(resp));
	if (ret)
		return ret;

	uint16_t max_tx_q;
	uint16_t max_rx_q;
	uint16_t max_tx_depth;
	uint16_t max_rx_depth;
	uint32_t raw_sq_num;
	uint32_t raw_cq_num;
	uint32_t raw_sq_depth;
	uint32_t raw_cq_depth;

	q = (const struct ena_admin_queue_feature_desc *)resp;

	raw_sq_num = ena_le32_to_cpu(q->max_sq_num);
	raw_cq_num = ena_le32_to_cpu(q->max_cq_num);
	raw_sq_depth = ena_le32_to_cpu(q->max_sq_depth);
	raw_cq_depth = ena_le32_to_cpu(q->max_cq_depth);

	max_tx_q = clamp_queue_num(raw_sq_num);
	max_rx_q = clamp_queue_num(raw_sq_num);
	if (clamp_queue_num(raw_cq_num) < max_tx_q)
		max_tx_q = clamp_queue_num(raw_cq_num);
	if (clamp_queue_num(raw_cq_num) < max_rx_q)
		max_rx_q = clamp_queue_num(raw_cq_num);

	max_tx_depth = clamp_queue_depth(raw_sq_depth);
	max_rx_depth = clamp_queue_depth(raw_sq_depth);
	if (clamp_queue_depth(raw_cq_depth) < max_tx_depth)
		max_tx_depth = clamp_queue_depth(raw_cq_depth);
	if (clamp_queue_depth(raw_cq_depth) < max_rx_depth)
		max_rx_depth = clamp_queue_depth(raw_cq_depth);

	if (raw_sq_num > ENA_SPEC_MAX_QUEUES ||
	    raw_cq_num > ENA_SPEC_MAX_QUEUES ||
	    raw_sq_depth > ENA_SPEC_MAX_DEPTH ||
	    raw_cq_depth > ENA_SPEC_MAX_DEPTH) {
		ena_info("queue limits clamped from raw sq_num=%u cq_num=%u "
			 "sq_depth=%u cq_depth=%u",
			 raw_sq_num, raw_cq_num, raw_sq_depth, raw_cq_depth);
	}

	adapter->max_tx_queues = max_tx_q;
	adapter->max_rx_queues = max_rx_q;
	adapter->max_tx_ring_size = max_tx_depth;
	adapter->max_rx_ring_size = max_rx_depth;
	adapter->max_header_size = ena_le32_to_cpu(q->max_header_size);
	adapter->max_packet_tx_descs = q->max_packet_tx_descs;
	adapter->max_packet_rx_descs = q->max_packet_rx_descs;

	ena_info("queue feature: max_tx_q=%u max_rx_q=%u max_tx_depth=%u "
		 "max_rx_depth=%u",
		 max_tx_q, max_rx_q, max_tx_depth, max_rx_depth);

	return 0;
}

/* Read the stateless offload descriptor. Its tx word lists what the
 * device offloads: bit 0 L3 IPv4 checksum, bits 1-4 L4 checksum, bit 5
 * TSO IPv4. The driver never checked bit 5 before. [Ticket b18e3ff663] */
int ena_init_get_offload_caps(struct ena_adapter *adapter)
{
	struct ena_admin_get_feat_inline req;
	const struct ena_admin_feature_offload_desc *off;
	uint32_t resp[14];
	int ret;

	if (!adapter)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	req.feat_common.feature_id = ENA_ADMIN_STATELESS_OFFLOAD_CONFIG;

	ret = ena_init_exec(adapter, ENA_ADMIN_GET_FEATURE, &req, sizeof(req),
			    resp, sizeof(resp));
	if (ret)
		return ret;

	off = (const struct ena_admin_feature_offload_desc *)resp;
	adapter->offload_tx_caps = ena_le32_to_cpu(off->tx);

	{
		char line[128];

		snprintf(line, sizeof(line),
			 "offload: tx_caps=0x%08x tso_ipv4=%u l3_csum_ipv4=%u "
			 "l4_ipv4_csum_part=%u l4_ipv4_csum_full=%u",
			 adapter->offload_tx_caps,
			 (adapter->offload_tx_caps >> 5) & 1u,
			 adapter->offload_tx_caps & 1u,
			 (adapter->offload_tx_caps >> 1) & 1u,
			 (adapter->offload_tx_caps >> 2) & 1u);
		ena_info("%s", line);
#if defined(__Unikraft__)
		/* DIAGNOSTIC [Ticket da09e89ac1, 50409718fd]: keep
		 * the caps line for the probe-halt re-print. The host
		 * console ring holds about 2.8 KB. */
		snprintf(s_offload_caps, sizeof(s_offload_caps), "%s", line);
#endif
	}

	return 0;
}

int ena_init_set_host_info(struct ena_adapter *adapter)
{
	struct ena_admin_set_feat_host_inline req;
	struct ena_admin_host_info *info;
	uint64_t phys = 0;
	uint8_t *base;
	int ret;

	if (!adapter)
		return -EINVAL;

	base = ena_dma_alloc(ENA_INIT_HOST_INFO_SIZE, &phys);
	if (!base)
		return -ENOMEM;

	memset(base, 0, ENA_INIT_HOST_INFO_SIZE);
	info = (struct ena_admin_host_info *)base;
#ifdef CONFIG_LIBENA_HOST_INFO_LINUX_IDENTITY
	/* Linux-style identity. os_type LINUX, module type 'g', a
	 * plausible kernel version, and the host feature bits the
	 * spec header defines, like upstream ena_config_host_info.
	 * Experiment switch for [Ticket 50409718fd]. */
	info->os_type = ENA_ADMIN_OS_LINUX;
	ena_copy_str((char *)info->os_dist_str, sizeof(info->os_dist_str),
		     ENA_INIT_OS_NAME);
	ena_copy_str((char *)info->kernel_ver_str, sizeof(info->kernel_ver_str),
		     ENA_INIT_LINUX_IDENTITY_KERNEL_STR);
	info->kernel_ver = ENA_INIT_LINUX_IDENTITY_KERNEL_VER;
	info->driver_version = ENA_INIT_PACK_DRIVER_VERSION(
	    ENA_INIT_DRIVER_VERSION_MAJOR, ENA_INIT_DRIVER_VERSION_MINOR,
	    ENA_INIT_DRIVER_VERSION_SUBMINOR,
	    ENA_INIT_LINUX_IDENTITY_MODULE_TYPE);
	info->driver_supported_features = ENA_INIT_LINUX_IDENTITY_FEATURES;
	ena_info(
	    "host info: linux identity os_type=%u module=g features=0x%08x",
	    info->os_type, info->driver_supported_features);
#else
	info->os_type = ENA_ADMIN_OS_DPDK;
	ena_copy_str((char *)info->os_dist_str, sizeof(info->os_dist_str),
		     ENA_INIT_OS_NAME);
	ena_copy_str((char *)info->kernel_ver_str, sizeof(info->kernel_ver_str),
		     ENA_INIT_DRIVER_NAME);
	info->driver_version = ENA_INIT_PACK_DRIVER_VERSION(
	    ENA_INIT_DRIVER_VERSION_MAJOR, ENA_INIT_DRIVER_VERSION_MINOR,
	    ENA_INIT_DRIVER_VERSION_SUBMINOR, ENA_INIT_DRIVER_MODULE_TYPE);
	ena_info("host info: dpdk identity os_type=%u features=0x%08x",
		 info->os_type, info->driver_supported_features);
#endif
	info->ena_spec_version = ENA_INIT_ENA_SPEC_VERSION;
	info->num_cpus = 1;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	req.feat_common.feature_id = ENA_ADMIN_HOST_ATTR_CONFIG;
	req.host_attr.os_info_ba.mem_addr_low = (uint32_t)(phys & 0xFFFFFFFFu);
	req.host_attr.os_info_ba.mem_addr_high =
	    (uint16_t)((phys >> 32) & 0xFFFFu);

	ret = ena_init_exec(adapter, ENA_ADMIN_SET_FEATURE, &req, sizeof(req),
			    NULL, 0);
	if (ret) {
		ena_dma_free(base, phys);
		return ret;
	}

	adapter->host_info_base = base;
	adapter->host_info_phys = phys;

	return 0;
}

int ena_init_set_mtu(struct ena_adapter *adapter, uint32_t mtu)
{
	struct ena_admin_set_feat_mtu_inline req;
	int ret;

	if (!adapter)
		return -EINVAL;

	/* The device enforces its own maximum; this is the legal range only. */
	if (mtu < ENA_INIT_MTU_MIN || mtu > ENA_INIT_MTU_MAX)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	req.feat_common.feature_id = ENA_ADMIN_MTU;
	req.mtu.mtu = mtu;

	ret = ena_init_exec(adapter, ENA_ADMIN_SET_FEATURE, &req, sizeof(req),
			    NULL, 0);
	if (ret)
		return ret;

	adapter->mtu = mtu;

	return 0;
}

int ena_init_get_mac_addr(struct ena_adapter *adapter, uint8_t mac[6])
{
	int ret;

	if (!adapter || !mac)
		return -EINVAL;

	/* The MAC address is a field of the device attributes response. */
	ret = ena_init_get_device_attributes(adapter);
	if (ret)
		return ret;

	if (mac != adapter->mac_addr)
		memcpy(mac, adapter->mac_addr, 6);

	return 0;
}

int ena_llq_select_params(const struct ena_admin_feature_llq_desc *desc,
			  uint16_t *entry_size_out, uint16_t *header_len_out)
{
	if (!desc || !entry_size_out || !header_len_out)
		return -EINVAL;

	/* The driver picks inline headers in a 128-byte entry. That layout
	 * holds one 16-byte descriptor and a 96-byte header. Other layouts
	 * need multi-descriptor header assembly, which this driver does not
	 * implement. */
	if ((desc->header_location_ctrl_supported & ENA_LLQ_INLINE_HEADER) == 0)
		return -ENOTSUP;
	if ((desc->entry_size_ctrl_supported & ENA_LLQ_ENTRY_SIZE_128B) == 0)
		return -ENOTSUP;
	if (desc->desc_num_before_header_supported != 0 &&
	    (desc->desc_num_before_header_supported &
	     ENA_LLQ_NUM_DESCS_BEFORE_HEADER_1) == 0)
		return -ENOTSUP;
	if (desc->descriptors_stride_ctrl_supported != 0 &&
	    (desc->descriptors_stride_ctrl_supported &
	     ENA_LLQ_SINGLE_DESC_PER_ENTRY) == 0)
		return -ENOTSUP;

	*entry_size_out = 128;
	*header_len_out =
	    (uint16_t)(128 - 2 * (uint16_t)sizeof(struct ena_eth_io_tx_desc));
	return 0;
}

/* Negotiate the LLQ feature and enable the BAR2 push path. The defects
 * behind the old disable (ticket 1152cbcaca) are fixed: the doorbell
 * write barrier (2539686a53), the WC-safe MMIO copy (55acc7e877), the
 * push buffer bounds check (bc517f28bd), and the BAR2 mapping (
 * 58f308f6e7, 02516d00bf). The CONFIG_LIBENA_LLQ switch keeps the
 * standard host-memory SQ path reachable. [Ticket 270874160b] */
#if defined(__Unikraft__) && defined(CONFIG_LIBENA_LLQ)
/*
 * DIAGNOSTIC [Ticket da09e89ac1]: a copy of the last LLQ verdict
 * line. On Nitro v4+ hosts the get-console-output ring holds about
 * 2.8 KB. The post-probe lines push the LLQ line out of the ring
 * before the first poll. A probe build repeats this snapshot as its
 * last output, so the verdict stays in the ring tail. Host builds
 * and builds without the probe gate print the same lines as before.
 */
static char s_llq_verdict[96];

const char *ena_llq_verdict_snapshot(void)
{
	return s_llq_verdict;
}
#else
const char *ena_llq_verdict_snapshot(void)
{
	return "";
}
#endif

int ena_init_config_llq(struct ena_adapter *adapter)
{
	struct ena_admin_get_feat_inline get_req;
	struct {
		struct ena_admin_ctrl_buff_info control_buffer;
		struct ena_admin_get_set_feature_common_desc feat_common;
		struct ena_admin_feature_llq_desc llq;
	} set_req;
	struct ena_admin_feature_llq_desc llq;
	uint16_t entry_size = 0;
	uint16_t header_len = 0;
	int ret;

	if (!adapter)
		return -EINVAL;

	memset(&adapter->llq_info, 0, sizeof(adapter->llq_info));

#if defined(__Unikraft__) && !defined(CONFIG_LIBENA_LLQ)
	/* The Kconfig switch is off. Stay on the standard host-memory
	 * SQ path. [Ticket 270874160b] */
	return 0;
#endif

	/* LLQ push mode needs the BAR2 MMIO region. Devices without BAR2
	 * stay in standard host-memory mode. */
	if (!adapter->bar2_base || adapter->bar2_size == 0)
		return 0;

	memset(&get_req, 0, sizeof(get_req));
	get_req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	get_req.feat_common.feature_id = ENA_ADMIN_LLQ;

	ret = ena_init_exec(adapter, ENA_ADMIN_GET_FEATURE, &get_req,
			    sizeof(get_req), &llq, sizeof(llq));
	if (ret) {
		ena_info("LLQ: not supported by device (%d)", ret);
#if defined(__Unikraft__) && defined(CONFIG_LIBENA_LLQ)
		snprintf(s_llq_verdict, sizeof(s_llq_verdict),
			 "LLQ: not supported by device (%d)", ret);
#endif
		return 0;
	}

	ena_info("LLQ: max_llq_num=%u max_llq_depth=%u header_loc=0x%x "
		 "entry_size=0x%x",
		 llq.max_llq_num, llq.max_llq_depth,
		 llq.header_location_ctrl_supported,
		 llq.entry_size_ctrl_supported);

	if (llq.max_llq_num == 0)
		return 0;

	ret = ena_llq_select_params(&llq, &entry_size, &header_len);
	if (ret) {
		ena_info("LLQ: required layout not supported by device (%d)",
			 ret);
#if defined(__Unikraft__) && defined(CONFIG_LIBENA_LLQ)
		snprintf(s_llq_verdict, sizeof(s_llq_verdict),
			 "LLQ: not supported by device: layout (%d)", ret);
#endif
		return 0;
	}

	memset(&set_req, 0, sizeof(set_req));
	set_req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	set_req.feat_common.feature_id = ENA_ADMIN_LLQ;
	set_req.llq = llq;

	/* Select the layout the driver implements: inline header in a
	 * 128-byte entry with one descriptor before the header. Zero
	 * reserved and accel_mode fields so GET_FEATURE bytes are not
	 * echoed back. [Ticket 6f4359479e] */
	set_req.llq.header_location_ctrl_enabled = ENA_LLQ_INLINE_HEADER;
	set_req.llq.entry_size_ctrl_enabled = ENA_LLQ_ENTRY_SIZE_128B;
	if (set_req.llq.desc_num_before_header_supported &
	    ENA_LLQ_NUM_DESCS_BEFORE_HEADER_1)
		set_req.llq.desc_num_before_header_enabled =
		    ENA_LLQ_NUM_DESCS_BEFORE_HEADER_1;
	if (set_req.llq.descriptors_stride_ctrl_supported &
	    ENA_LLQ_SINGLE_DESC_PER_ENTRY)
		set_req.llq.descriptors_stride_ctrl_enabled =
		    ENA_LLQ_SINGLE_DESC_PER_ENTRY;
	set_req.llq.reserved1 = 0;
	set_req.llq.accel_mode[0] = 0;
	set_req.llq.accel_mode[1] = 0;

	ret = ena_init_exec(adapter, ENA_ADMIN_SET_FEATURE, &set_req,
			    sizeof(set_req), NULL, 0);
	if (ret) {
		ena_warn("LLQ: set feature failed (%d)", ret);
#if defined(__Unikraft__) && defined(CONFIG_LIBENA_LLQ)
		snprintf(s_llq_verdict, sizeof(s_llq_verdict),
			 "LLQ: not supported by device: set failed (%d)", ret);
#endif
		return 0;
	}

	adapter->llq_info.supported = true;
	adapter->llq_info.enabled = true;
	adapter->llq_info.max_llq_num = llq.max_llq_num;
	adapter->llq_info.max_llq_depth = llq.max_llq_depth;
	adapter->llq_info.entry_size = entry_size;
	adapter->llq_info.header_len = header_len;

	ena_info("LLQ: enabled (entry_size=%u header_len=%u)", entry_size,
		 header_len);
#if defined(__Unikraft__) && defined(CONFIG_LIBENA_LLQ)
	snprintf(s_llq_verdict, sizeof(s_llq_verdict),
		 "LLQ: enabled (entry_size=%u header_len=%u)", entry_size,
		 header_len);
#endif
	return 0;
}

int ena_init_config_aenq(struct ena_adapter *adapter)
{
	struct ena_admin_get_feat_inline get_req;
	struct ena_admin_set_feat_aenq_inline set_req;
	struct ena_admin_feature_aenq_desc aenq;
	uint32_t resp[14];
	uint32_t groups;
	int ret;

	if (!adapter)
		return -EINVAL;

	/* The feature must appear in the device supported_features
	 * bitmap. Real ENA devices on EC2 advertise it. */
	if ((adapter->supported_features & (1u << ENA_ADMIN_AENQ_CONFIG)) ==
	    0) {
		ena_info("aenq: device does not advertise AENQ_CONFIG, events "
			 "stay disabled");
		return 0;
	}

	memset(&get_req, 0, sizeof(get_req));
	get_req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	get_req.feat_common.feature_id = ENA_ADMIN_AENQ_CONFIG;

	memset(resp, 0, sizeof(resp));
	ret = ena_init_exec(adapter, ENA_ADMIN_GET_FEATURE, &get_req,
			    sizeof(get_req), resp, sizeof(resp));
	if (ret) {
		ena_warn("aenq: get config failed (%d), events stay disabled",
			 ret);
		return 0;
	}

	memcpy(&aenq, resp, sizeof(aenq));
	groups = aenq.supported_groups & ENA_ADMIN_AENQ_GROUPS_ALL;
	if (groups == 0) {
		ena_info("aenq: device reports no event groups");
		return 0;
	}

	memset(&set_req, 0, sizeof(set_req));
	set_req.feat_common.flags = ENA_ADMIN_FEAT_SELECT_CURRENT;
	set_req.feat_common.feature_id = ENA_ADMIN_AENQ_CONFIG;
	set_req.aenq.supported_groups = aenq.supported_groups;
	set_req.aenq.enabled_groups = groups;

	ret = ena_init_exec(adapter, ENA_ADMIN_SET_FEATURE, &set_req,
			    sizeof(set_req), NULL, 0);
	if (ret) {
		ena_warn("aenq: set config failed (%d), events stay disabled",
			 ret);
		return 0;
	}

	adapter->aenq_enabled_groups = groups;
	ena_info("aenq: enabled groups 0x%x (supported 0x%x, keep_alive %s)",
		 groups, aenq.supported_groups,
		 (groups & ENA_ADMIN_AENQ_GROUP_KEEP_ALIVE) ? "on" : "off");
	return 0;
}

int ena_init_run(struct ena_adapter *adapter, uint32_t mtu)
{
	int ret;

	if (!adapter)
		return -EINVAL;

	ret = ena_init_get_device_attributes(adapter);
	if (ret)
		return ret;

	ret = ena_init_get_queue_limits(adapter);
	if (ret)
		return ret;

	ret = ena_init_set_host_info(adapter);
	if (ret)
		return ret;

	/* Best-effort: record the device TX offload capability word.
	 * Read after SET_HOST_INFO: the device may size its reported
	 * feature words by the identity it was just given. [Ticket
	 * b18e3ff663, 50409718fd] */
	ena_init_get_offload_caps(adapter);

	/* Best-effort: enable AENQ events (keep-alive carries the
	 * device-side drop counters). [Ticket 1152cbcaca] */
	ena_init_config_aenq(adapter);

	ret = ena_init_config_llq(adapter);
	if (ret)
		return ret;

	ret = ena_init_set_mtu(adapter, mtu);
	if (ret)
		return ret;

	ret = ena_init_get_mac_addr(adapter, adapter->mac_addr);
	if (ret)
		return ret;

	adapter->state = ENA_STATE_CONFIGURED;
	ena_info("init: mtu=%u mac=%02x:%02x:%02x:%02x:%02x:%02x", adapter->mtu,
		 adapter->mac_addr[0], adapter->mac_addr[1],
		 adapter->mac_addr[2], adapter->mac_addr[3],
		 adapter->mac_addr[4], adapter->mac_addr[5]);
	return 0;
}

/* Re-apply the device feature settings after a device reset. A reset
 * clears every setting in the device, and the adapter keeps the values
 * the driver negotiated at bring-up. This sends them again with the same
 * commands the bring-up sequence uses.
 *
 * The caller runs this after it re-creates the IO queues. The RSS
 * indirection table names RX queue ids, so the queues must exist first.
 *
 * Each step stands on its own. A step that fails is logged and the next
 * step still runs, so one rejected command does not leave the rest of
 * the device at its default. Returns the first error it saw. [Ticket
 * 775997c726] */
int ena_init_reapply_device_features(struct ena_adapter *adapter)
{
	int ret = 0;
	int r;

	if (!adapter)
		return -EINVAL;

	/* The MAC address and the MTU limit are fields of the device
	 * attributes. Read them again, so the driver cache matches the
	 * device. */
	r = ena_init_get_device_attributes(adapter);
	if (r != 0) {
		ena_warn("recover: device attributes read failed (%d)", r);
		if (ret == 0)
			ret = r;
	}

	if (adapter->mtu != 0) {
		r = ena_init_set_mtu(adapter, adapter->mtu);
		if (r != 0) {
			ena_warn("recover: MTU %u re-apply failed (%d)",
				 adapter->mtu, r);
			if (ret == 0)
				ret = r;
		}
	}

	if (adapter->aenq_enabled_groups != 0) {
		r = ena_init_config_aenq(adapter);
		if (r != 0) {
			ena_warn("recover: AENQ re-apply failed (%d)", r);
			if (ret == 0)
				ret = r;
		}
	}

	/* One RX queue needs no distribution, so this matches the rule
	 * the device start uses. */
	if (adapter->num_rx_rings > 1) {
		r = ena_rss_configure(adapter, adapter->num_rx_rings);
		if (r != 0) {
			ena_warn("recover: RSS re-apply failed (%d)", r);
			if (ret == 0)
				ret = r;
		}
	}

	return ret;
}
