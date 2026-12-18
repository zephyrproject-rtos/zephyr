/* NXP ENET QOS Header
 *
 * Copyright 2024-2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/drivers/ethernet/eth_nxp_enet_qos.h>

/* shorthands */
#define NUM_TX_BUFDESC CONFIG_ETH_NXP_ENET_QOS_TX_BUFFER_DESCRIPTORS
#define NUM_RX_BUFDESC CONFIG_ETH_NXP_ENET_QOS_RX_BUFFER_DESCRIPTORS
#define LAST_TX_DESC_INDEX NUM_TX_BUFDESC - 1
#define LAST_RX_DESC_INDEX NUM_RX_BUFDESC - 1

/* NXP Organizational Unique Identifier */
#define NXP_OUI_BYTE_0 0xAC
#define NXP_OUI_BYTE_1 0x9A
#define NXP_OUI_BYTE_2 0x22

/* receive descriptor 3 */
#define LAST_DESCRIPTOR_FLAG            BIT(28)
#define FIRST_DESCRIPTOR_FLAG           BIT(29)
#define RECEIVE_CONTEXT_DESCRIPTOR_FLAG BIT(30)
#define OWN_FLAG                        BIT(31)
#define RX_STATUS1_VALID_FLAG           BIT(26)
#define RX_TIMESTAMP_AVAILABLE_FLAG     BIT(14)
/* RDES1 write-back status, valid only when RX_STATUS1_VALID_FLAG is set:
 * IP header checksum error and IP payload (L4) checksum error.
 */
#define RX_IP_HEADER_ERROR_FLAG         BIT(3)
#define RX_IP_PAYLOAD_ERROR_FLAG        BIT(7)

#define RX_INTERRUPT_ON_COMPLETE_FLAG BIT(30)
#define TX_INTERRUPT_ON_COMPLETE_FLAG BIT(31)
#define TX_TIMESTAMP_ENABLE_FLAG      BIT(30)
/* TDES3 CIC (checksum insertion control) field: 0b11 inserts the IP header,
 * the payload and the pseudo header checksums, 0b01 the IP header checksum
 * only. The MAC only rewrites IP frames with a known L4 protocol and leaves
 * other frames untouched.
 */
#if defined(CONFIG_NET_TX_CHECKSUM_OFFLOAD)
#define TX_CHECKSUM_INSERT_FLAG       FIELD_PREP(GENMASK(17, 16), 0x3)
#define TX_CHECKSUM_INSERT_IP_HDR_FLAG FIELD_PREP(GENMASK(17, 16), 0x1)
#else
#define TX_CHECKSUM_INSERT_FLAG       0
#define TX_CHECKSUM_INSERT_IP_HDR_FLAG 0
#endif
#define TX_TIMESTAMP_STATUS_FLAG      BIT(17)
#define BUF1_ADDR_VALID_FLAG          BIT(24)
#define DESC_RX_PKT_LEN               GENMASK(14, 0)

#define ENET_QOS_RX_BUFFER_SIZE (CONFIG_NET_BUF_DATA_SIZE & 0xFFFFFFFC)
#define ENET_QOS_MAX_NORMAL_FRAME_LEN 1518 /* Including FCS */

#if defined(CONFIG_NET_VLAN)
/* A single VLAN tag lengthens the maximum frame by four bytes. The MAC
 * recognizes the VLAN type and extends its receive length limit by the same
 * four bytes on its own, so no length register needs adjusting.
 */
#define ENET_QOS_MAX_FRAME_LEN (ENET_QOS_MAX_NORMAL_FRAME_LEN + NET_ETH_VLAN_HDR_SIZE)
#else
#define ENET_QOS_MAX_FRAME_LEN ENET_QOS_MAX_NORMAL_FRAME_LEN
#endif

#define NUM_SWR_WAIT_CHUNKS 5

struct nxp_enet_qos_tx_read_desc {
	union {
		uint32_t buf1_addr;
		uint32_t head_addr;
	};
	union {
		uint32_t buf2_addr;
		uint32_t buf1_addr_alt;
	};
	uint32_t control1;
	uint32_t control2;
};

struct nxp_enet_qos_tx_write_desc {
	uint32_t timestamp_low;
	uint32_t timestamp_high;
	uint32_t reserved;
	uint32_t status;
};

union nxp_enet_qos_tx_desc {
	struct nxp_enet_qos_tx_read_desc read;
	struct nxp_enet_qos_tx_write_desc write;
};

struct nxp_enet_qos_rx_read_desc {
	union {
		uint32_t buf1_addr;
		uint32_t head_addr;
	};
	uint32_t reserved;
	uint32_t buf2_addr;
	uint32_t control;
};

struct nxp_enet_qos_rx_write_desc {
	uint32_t vlan_tag;
	uint32_t control1;
	uint32_t control2;
	uint32_t control3;
};

union nxp_enet_qos_rx_desc {
	struct nxp_enet_qos_rx_read_desc read;
	struct nxp_enet_qos_rx_write_desc write;
};

struct nxp_enet_qos_hw_info {
	uint16_t max_frame_len;
};

enum mac_address_source {
	NXP_ENET_QOS_MAC_ADDR_SOURCE_LOCAL,
	NXP_ENET_QOS_MAC_ADDR_SOURCE_RANDOM,
	NXP_ENET_QOS_MAC_ADDR_SOURCE_UNIQUE,
	NXP_ENET_QOS_MAC_ADDR_SOURCE_INVALID,
};

struct nxp_enet_qos_mac_config {
	/* Module resources; kept first so ENET_QOS_MODULE_CFG() can resolve the
	 * base/clock from the MDIO and PTP child devices via their parent.
	 */
	struct nxp_enet_qos_config module;
	const struct device *phy_dev;
	struct nxp_enet_qos_hw_info hw_info;
	void (*irq_config_func)(void);
	enum mac_address_source mac_addr_source;
#if IS_ENABLED(CONFIG_PTP_CLOCK_NXP_ENET_QOS)
	const struct device *ptp_clock;
#endif
};

/* One in-flight frame: num_descs consecutive descriptors ending at last_desc,
 * wrapping with the ring. pkt is claimed by whichever of completion or abort
 * reaches it first.
 */
struct nxp_enet_qos_tx_frame {
	struct net_pkt *pkt;
	uint16_t first_desc;
	uint16_t last_desc;
	uint16_t num_descs;
	uint32_t seq;
	bool timestamp;
};

/* Persistent transmit ring with a parallel ring of in-flight frame records.
 * The producer (thread), the consumer (transmit interrupt) and the abort path
 * (PHY callback work) mutate head, tail and the records only under irq_lock,
 * and a record's pkt is claimed once, so exactly one path returns each frame.
 */
struct nxp_enet_qos_tx_data {
	struct k_work_delayable watchdog;
	uint16_t desc_head;
	uint16_t desc_used;
	uint16_t frame_head;
	uint16_t frame_tail;
	uint16_t frame_used;
	uint32_t seq_next;
	uint32_t watchdog_seq;
	bool watchdog_seq_valid;
	bool aborting;
	struct nxp_enet_qos_tx_frame frames[NUM_TX_BUFDESC];
	volatile union nxp_enet_qos_tx_desc descriptors[NUM_TX_BUFDESC];
};

struct nxp_enet_qos_rx_data {
	struct k_work rx_work;
	atomic_t rbu_flag;
	uint32_t next_desc_idx;
	volatile union nxp_enet_qos_rx_desc descriptors[NUM_RX_BUFDESC];
	struct net_buf *reserved_bufs[NUM_RX_BUFDESC];
	struct net_pkt *pkt;
	size_t processed_len;
};

struct nxp_enet_qos_mac_data {
	struct net_if *iface;
	struct net_eth_addr mac_addr;
	struct nxp_enet_qos_tx_data tx;
	struct nxp_enet_qos_rx_data rx;
};
