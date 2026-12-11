/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */

#ifndef LIBENA_ENA_INIT_H
#define LIBENA_ENA_INIT_H

#include <stdint.h>
#include <stddef.h>

#include "ena_admin.h"

/* Forward declaration */
struct ena_adapter;

/* Feature IDs for the get/set feature admin commands
 * (reference/ena_admin_defs.h, enum ena_admin_aq_feature_id). */
enum ena_admin_aq_feature_id {
	ENA_ADMIN_DEVICE_ATTRIBUTES = 1,
	ENA_ADMIN_MAX_QUEUES_NUM = 2,
	ENA_ADMIN_LLQ = 4,
	ENA_ADMIN_RSS_HASH_FUNCTION = 10,
	ENA_ADMIN_STATELESS_OFFLOAD_CONFIG = 11,
	ENA_ADMIN_RSS_INDIRECTION_TABLE_CONFIG = 12,
	ENA_ADMIN_MTU = 14,
	ENA_ADMIN_RSS_HASH_INPUT = 18,
	ENA_ADMIN_AENQ_CONFIG = 26,
	ENA_ADMIN_HOST_ATTR_CONFIG = 28,
};

/* AENQ group bits (reference/ena_admin_defs.h, enum ena_admin_aenq_group). */
#define ENA_ADMIN_AENQ_GROUP_LINK_CHANGE (1u << 0)
#define ENA_ADMIN_AENQ_GROUP_FATAL_ERROR (1u << 1)
#define ENA_ADMIN_AENQ_GROUP_WARNING (1u << 2)
#define ENA_ADMIN_AENQ_GROUP_NOTIFICATION (1u << 3)
#define ENA_ADMIN_AENQ_GROUP_KEEP_ALIVE (1u << 4)
#define ENA_ADMIN_AENQ_GROUPS_ALL 0x1Fu

/* OS types (reference/ena_admin_defs.h, enum ena_admin_os_type). */
enum ena_admin_os_type {
	ENA_ADMIN_OS_LINUX = 1,
	ENA_ADMIN_OS_WIN = 2,
	ENA_ADMIN_OS_DPDK = 3,
	ENA_ADMIN_OS_FREEBSD = 4,
	ENA_ADMIN_OS_IPXE = 5,
	ENA_ADMIN_OS_ESXI = 6,
};

/* Driver identity reported to the device. */
#define ENA_INIT_OS_NAME "Unikraft"
#define ENA_INIT_DRIVER_NAME "ena-unikraft"
#define ENA_INIT_DRIVER_VERSION_MAJOR 2
#define ENA_INIT_DRIVER_VERSION_MINOR 0
#define ENA_INIT_DRIVER_VERSION_SUBMINOR 0
#define ENA_INIT_DRIVER_MODULE_TYPE 0
#define ENA_INIT_ENA_SPEC_VERSION 2

/* Host info feature bits (reference/ena_admin_defs.h,
 * ENA_ADMIN_HOST_INFO_* masks). The spec header defines these six. */
#define ENA_ADMIN_HOST_INFO_RX_OFFSET_MASK (1u << 1)
#define ENA_ADMIN_HOST_INFO_INTERRUPT_MODERATION_MASK (1u << 2)
#define ENA_ADMIN_HOST_INFO_RX_BUF_MIRRORING_MASK (1u << 3)
#define ENA_ADMIN_HOST_INFO_RSS_CONFIGURABLE_FUNCTION_KEY_MASK (1u << 4)
#define ENA_ADMIN_HOST_INFO_RX_PAGE_REUSE_MASK (1u << 6)
#define ENA_ADMIN_HOST_INFO_PHC_MASK (1u << 8)

/* Linux-style identity values, used when
 * CONFIG_LIBENA_HOST_INFO_LINUX_IDENTITY is on. The upstream Linux
 * driver reports os_type LINUX, module type 'g' in driver_version, a
 * kernel version string, and the host feature bits. The device may
 * size its reported feature words by this identity. [Ticket
 * 50409718fd] */
#define ENA_INIT_LINUX_IDENTITY_MODULE_TYPE 'g'
#define ENA_INIT_LINUX_IDENTITY_KERNEL_STR "6.1.0"
#define ENA_INIT_LINUX_IDENTITY_KERNEL_VER ((6u << 16) | (1u << 8) | 0u)
#define ENA_INIT_LINUX_IDENTITY_FEATURES                                       \
	(ENA_ADMIN_HOST_INFO_RX_OFFSET_MASK |                                  \
	 ENA_ADMIN_HOST_INFO_INTERRUPT_MODERATION_MASK |                       \
	 ENA_ADMIN_HOST_INFO_RX_BUF_MIRRORING_MASK |                           \
	 ENA_ADMIN_HOST_INFO_RSS_CONFIGURABLE_FUNCTION_KEY_MASK |              \
	 ENA_ADMIN_HOST_INFO_RX_PAGE_REUSE_MASK |                              \
	 ENA_ADMIN_HOST_INFO_PHC_MASK)

/* Pack the driver version into the u32 field (reference bit layout). */
#define ENA_INIT_PACK_DRIVER_VERSION(major, minor, sub, module)                \
	(((uint32_t)(major) & 0xFFu) | (((uint32_t)(minor) & 0xFFu) << 8) |    \
	 (((uint32_t)(sub) & 0xFFu) << 16) |                                   \
	 (((uint32_t)(module) & 0xFFu) << 24))

/* Host info buffer size: 4KB of physically contiguous memory. */
#define ENA_INIT_HOST_INFO_SIZE 4096

/* Minimum legal Ethernet MTU (L3, excluding L2). */
#define ENA_INIT_MTU_MIN 46

/* Maximum MTU this driver negotiates. */
#define ENA_INIT_MTU_MAX 0xFFFF

/* Select field (bits 1:0) of the common descriptor.
 * 0x1: select the current value. 0x3: select the default value. */
#define ENA_ADMIN_FEAT_SELECT_CURRENT 0x1u
#define ENA_ADMIN_FEAT_SELECT_DEFAULT 0x3u

/* Common descriptor of the get/set feature admin commands. */
struct ena_admin_get_set_feature_common_desc {
	uint8_t flags;	    /* bits 1:0: select */
	uint8_t feature_id; /* enum ena_admin_aq_feature_id */
	uint8_t feature_version;
	uint8_t reserved8;
};

/* GET_FEATURE response for ENA_ADMIN_DEVICE_ATTRIBUTES. */
struct ena_admin_device_attr_feature_desc {
	uint32_t impl_id;
	uint32_t device_version;
	uint32_t supported_features;
	uint32_t capabilities;
	uint32_t phys_addr_width;
	uint32_t virt_addr_width;
	uint8_t mac_addr[6];
	uint8_t reserved7[2];
	uint32_t max_mtu;
};

/* GET_FEATURE response for ENA_ADMIN_MAX_QUEUES_NUM. */
struct ena_admin_queue_feature_desc {
	uint32_t max_sq_num;
	uint32_t max_sq_depth;
	uint32_t max_cq_num;
	uint32_t max_cq_depth;
	uint32_t max_legacy_llq_num;
	uint32_t max_legacy_llq_depth;
	uint32_t max_header_size;
	uint16_t max_packet_tx_descs;
	uint16_t max_packet_rx_descs;
};

/* GET_FEATURE response for ENA_ADMIN_STATELESS_OFFLOAD_CONFIG.
 * (reference/ena_admin_defs.h, struct ena_admin_feature_offload_desc.)
 * Bit 5 of tx is tso_ipv4. [Ticket b18e3ff663] */
struct ena_admin_feature_offload_desc {
	uint32_t tx;
	uint32_t rx_supported;
	uint32_t rx_enabled;
};

/* TX offload bits (struct ena_admin_feature_offload_desc.tx). */
#define ENA_ADMIN_OFFLOAD_TX_L3_CSUM_IPV4 (1u << 0)
#define ENA_ADMIN_OFFLOAD_TX_L4_IPV4_CSUM_PART (1u << 1)
#define ENA_ADMIN_OFFLOAD_TX_TSO_IPV4 (1u << 5)

/* SET_FEATURE payload for ENA_ADMIN_MTU. */
struct ena_admin_set_feature_mtu_desc {
	uint32_t mtu;
};

/* SET_FEATURE payload for ENA_ADMIN_HOST_ATTR_CONFIG. */
struct ena_admin_set_feature_host_attr_desc {
	struct ena_common_mem_addr os_info_ba;
	struct ena_common_mem_addr debug_ba;
	uint32_t debug_area_size;
};

/* GET/SET_FEATURE payload for ENA_ADMIN_AENQ_CONFIG.
 * (reference/ena_admin_defs.h, struct ena_admin_feature_aenq_desc.) */
struct ena_admin_feature_aenq_desc {
	/* bitmask of AENQ groups the device can report */
	uint32_t supported_groups;
	/* bitmask of AENQ groups the driver enables */
	uint32_t enabled_groups;
};

/* 4KB host info buffer (reference/ena_admin_defs.h, ena_admin_host_info). */
struct ena_admin_host_info {
	uint32_t os_type;
	uint8_t os_dist_str[128];
	uint32_t os_dist;
	uint8_t kernel_ver_str[32];
	uint32_t kernel_ver;
	uint32_t driver_version;
	uint32_t supported_network_features[2];
	uint16_t ena_spec_version;
	uint16_t bdf;
	uint16_t num_cpus;
	uint16_t reserved;
	uint32_t driver_supported_features;
};

/* Inline payloads of the get/set feature commands.
 * They fill the 60-byte inline data region of an AQ entry. */

struct ena_admin_get_feat_inline {
	struct ena_admin_ctrl_buff_info control_buffer;
	struct ena_admin_get_set_feature_common_desc feat_common;
	uint32_t raw[11];
};

struct ena_admin_set_feat_mtu_inline {
	struct ena_admin_ctrl_buff_info control_buffer;
	struct ena_admin_get_set_feature_common_desc feat_common;
	struct ena_admin_set_feature_mtu_desc mtu;
};

struct ena_admin_set_feat_host_inline {
	struct ena_admin_ctrl_buff_info control_buffer;
	struct ena_admin_get_set_feature_common_desc feat_common;
	struct ena_admin_set_feature_host_attr_desc host_attr;
};

struct ena_admin_set_feat_aenq_inline {
	struct ena_admin_ctrl_buff_info control_buffer;
	struct ena_admin_get_set_feature_common_desc feat_common;
	struct ena_admin_feature_aenq_desc aenq;
};

/* Phase 3: device initialization and capability negotiation. */

/**
 * Query device capabilities and attributes from the ENA controller.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_get_device_attributes(struct ena_adapter *adapter);

/**
 * Query maximum queue counts and ring depths supported by the device.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_get_queue_limits(struct ena_adapter *adapter);

/**
 * Query the stateless offload descriptor (TX checksum and TSO bits).
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_get_offload_caps(struct ena_adapter *adapter);

/**
 * Send operating system and driver version information to the device.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_set_host_info(struct ena_adapter *adapter);

/**
 * Configure the maximum transmission unit (MTU) on the device.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @param mtu Desired MTU value in bytes.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_set_mtu(struct ena_adapter *adapter, uint32_t mtu);

/**
 * Retrieve the permanent hardware MAC address from the device attributes.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @param mac 6-byte buffer where the MAC address is written.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_get_mac_addr(struct ena_adapter *adapter, uint8_t mac[6]);

/**
 * Configure the Asynchronous Event Notification Queue (AENQ) groups.
 *
 * The driver reads the groups the device supports and enables all of
 * them, including KEEP_ALIVE. Keep-alive events carry the device-side
 * RX and TX drop counters and confirm device liveness. The call is
 * best-effort: a device without AENQ support returns 0 with events
 * left disabled.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 always (best-effort), or a negative errno on bad arguments.
 */
int ena_init_config_aenq(struct ena_adapter *adapter);

/**
 * Negotiate the LLQ feature and enable the BAR2 push path.
 *
 * Runs GET_FEATURE and SET_FEATURE for the LLQ feature. A device
 * without BAR2, a rejected feature, or a CONFIG_LIBENA_LLQ switch that
 * is off leaves the standard host-memory SQ path in place.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 always (best-effort), or a negative errno on bad arguments.
 */
int ena_init_config_llq(struct ena_adapter *adapter);

/**
 * Get the last LLQ negotiation verdict as one line, or an empty
 * string before negotiation.
 *
 * DIAGNOSTIC helper for probe builds: the host console ring is
 * small, so the probe re-prints this snapshot as its last output
 * to keep the verdict in the ring tail. [Ticket da09e89ac1]
 *
 * @return Static string, never NULL.
 */
const char *ena_llq_verdict_snapshot(void);

/**
 * Get the last offload caps line ("offload: tx_caps=...") as one
 * line, or an empty string before the read. Probe builds re-print
 * it like the LLQ verdict snapshot. [Ticket 50409718fd]
 *
 * @return Static string, never NULL.
 */
const char *ena_offload_caps_snapshot(void);

/**
 * Run full Phase 3 initialization sequence and negotiate device settings.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @param mtu Desired MTU value in bytes.
 * @return 0 on success, or a negative errno value on error.
 */
int ena_init_run(struct ena_adapter *adapter, uint32_t mtu);

/**
 * Re-apply the device feature settings after a device reset.
 *
 * A device reset clears every feature setting in the device. The driver
 * keeps the negotiated values, so this sends them again with the same
 * commands the bring-up sequence uses: read the device attributes
 * (MAC address and MTU limit), set the MTU, enable the AENQ groups,
 * and configure RSS over the active RX queues. RSS configuration runs
 * only with more than one RX queue, the same rule the device start uses.
 *
 * Call this after the IO queues are re-created. The RSS indirection
 * table names RX queue ids, so the queues must exist first.
 *
 * @param adapter Pointer to the master ENA adapter structure.
 * @return 0 when every setting is re-applied, or the first error seen.
 */
int ena_init_reapply_device_features(struct ena_adapter *adapter);

#endif /* LIBENA_ENA_INIT_H */
