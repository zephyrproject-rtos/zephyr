/**
 * @file
 * @brief Ethernet
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_ETHERNET_H_
#define ZEPHYR_INCLUDE_NET_ETHERNET_H_

#include <zephyr/kernel.h>
#include <zephyr/types.h>
#include <stdbool.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/lldp.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ethernet_vlan.h>
#if defined(CONFIG_NET_ETHERNET_8021X)
#include <zephyr/net/ethernet_8021x.h>
#endif
#include <zephyr/net/ptp_time.h>
#include <zephyr/net/virtual.h>
#include <zephyr/random/random.h>

#if defined(CONFIG_NVMEM)
#include <zephyr/nvmem.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Ethernet support functions
 * @defgroup ethernet Ethernet Support Functions
 * @since 1.0
 * @version 0.8.0
 * @ingroup networking
 * @{
 */

#define NET_ETH_ADDR_LEN		6U /**< Ethernet MAC address length */

/** Ethernet address */
struct net_eth_addr {
	uint8_t addr[NET_ETH_ADDR_LEN]; /**< Buffer storing the address */
};

/** @cond INTERNAL_HIDDEN */

#define NET_ETH_HDR(pkt) ((struct net_eth_hdr *)net_pkt_data(pkt))

/* clang-format off */
/* zephyr-keep-sorted-start */
#define NET_ETH_PTYPE_ALL		0x0003 /* from linux/if_ether.h */
#define NET_ETH_PTYPE_ARP		0x0806
#define NET_ETH_PTYPE_CAN		0x000C /* CAN: Controller Area Network */
#define NET_ETH_PTYPE_CANFD		0x000D /* CANFD: CAN flexible data rate*/
#define NET_ETH_PTYPE_EAPOL		0x888e
#define NET_ETH_PTYPE_ECAT		0x88a4
#define NET_ETH_PTYPE_HDLC		0x0019 /* HDLC frames (like in PPP) */
#define NET_ETH_PTYPE_IEEE802154	0x00F6 /* from linux/if_ether.h: IEEE802.15.4 frame */
#define NET_ETH_PTYPE_IP		0x0800
#define NET_ETH_PTYPE_IPV6		0x86dd
#define NET_ETH_PTYPE_LLDP		0x88cc
#define NET_ETH_PTYPE_OAM		0x8902
#define NET_ETH_PTYPE_PTP		0x88f7
#define NET_ETH_PTYPE_TSN		0x22f0 /* TSN (IEEE 1722) packet */
#define NET_ETH_PTYPE_VLAN		0x8100
/* zephyr-keep-sorted-stop */
/* clang-format on */

/* zephyr-keep-sorted-start re(^#define) */
#if !defined(ETH_P_8021Q)
#define ETH_P_8021Q	NET_ETH_PTYPE_VLAN
#endif
#if !defined(ETH_P_ALL)
#define ETH_P_ALL	NET_ETH_PTYPE_ALL
#endif
#if !defined(ETH_P_ARP)
#define ETH_P_ARP	NET_ETH_PTYPE_ARP
#endif
#if !defined(ETH_P_CAN)
#define ETH_P_CAN	NET_ETH_PTYPE_CAN
#endif
#if !defined(ETH_P_CANFD)
#define ETH_P_CANFD	NET_ETH_PTYPE_CANFD
#endif
#if !defined(ETH_P_EAPOL)
#define ETH_P_EAPOL	NET_ETH_PTYPE_EAPOL
#endif
#if !defined(ETH_P_ECAT)
#define ETH_P_ECAT	NET_ETH_PTYPE_ECAT
#endif
#if !defined(ETH_P_HDLC)
#define ETH_P_HDLC	NET_ETH_PTYPE_HDLC
#endif
#if !defined(ETH_P_IEEE802154)
#define ETH_P_IEEE802154 NET_ETH_PTYPE_IEEE802154
#endif
#if !defined(ETH_P_IP)
#define ETH_P_IP	NET_ETH_PTYPE_IP
#endif
#if !defined(ETH_P_IPV6)
#define ETH_P_IPV6	NET_ETH_PTYPE_IPV6
#endif
#if !defined(ETH_P_TSN)
#define ETH_P_TSN	NET_ETH_PTYPE_TSN
#endif
/* zephyr-keep-sorted-stop */

/** @endcond */

#define NET_ETH_MINIMAL_FRAME_SIZE	60   /**< Minimum Ethernet frame size */
#define NET_ETH_MTU			1500 /**< Ethernet MTU size */

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_NET_VLAN)
#define _NET_ETH_MAX_HDR_SIZE		(sizeof(struct net_eth_vlan_hdr))
#else
#define _NET_ETH_MAX_HDR_SIZE		(sizeof(struct net_eth_hdr))
#endif

#define _NET_ETH_MAX_FRAME_SIZE	(NET_ETH_MTU + _NET_ETH_MAX_HDR_SIZE)

#if defined(CONFIG_DSA_TAG_SIZE)
#define DSA_TAG_SIZE CONFIG_DSA_TAG_SIZE
#else
#define DSA_TAG_SIZE 0
#endif

#define NET_ETH_MAX_FRAME_SIZE (_NET_ETH_MAX_FRAME_SIZE + DSA_TAG_SIZE)
#define NET_ETH_MAX_HDR_SIZE (_NET_ETH_MAX_HDR_SIZE + DSA_TAG_SIZE)

#define NET_ETH_VLAN_HDR_SIZE	4

/** @endcond */

/** @brief Ethernet hardware capabilities */
enum ethernet_hw_caps {
	/** TX Checksum offloading supported for all of IPv4, UDP, TCP */
	ETHERNET_HW_TX_CHKSUM_OFFLOAD	= BIT(0),

	/** RX Checksum offloading supported for all of IPv4, UDP, TCP */
	ETHERNET_HW_RX_CHKSUM_OFFLOAD	= BIT(1),

	/** VLAN supported */
	ETHERNET_HW_VLAN		= BIT(2),

	/** 10 Mbits link supported */
	ETHERNET_LINK_10BASE		= BIT(3),

	/** 100 Mbits link supported */
	ETHERNET_LINK_100BASE		= BIT(4),

	/** 1 Gbits link supported */
	ETHERNET_LINK_1000BASE		= BIT(5),

	/** 2.5 Gbits link supported */
	ETHERNET_LINK_2500BASE		= BIT(6),

	/** 5 Gbits link supported */
	ETHERNET_LINK_5000BASE		= BIT(7),

	/** IEEE 802.1Qav (credit-based shaping) supported */
	ETHERNET_QAV			= BIT(9),

	/** Promiscuous mode supported */
	ETHERNET_PROMISC_MODE		= BIT(10),

	/** Priority queues available */
	ETHERNET_PRIORITY_QUEUES	= BIT(11),

	/** MAC address filtering supported */
	ETHERNET_HW_FILTERING		= BIT(12),

	/** VLAN Tag stripping */
	ETHERNET_HW_VLAN_TAG_STRIP	= BIT(14),

	/** IEEE 802.1Qbv (scheduled traffic) supported */
	ETHERNET_QBV			= BIT(17),

	/** IEEE 802.1Qbu (frame preemption) supported */
	ETHERNET_QBU			= BIT(18),

	/** TXTIME supported */
	ETHERNET_TXTIME			= BIT(19),

	/** TX-Injection supported */
	ETHERNET_TXINJECTION_MODE	= BIT(20),

	/** The device forwards frames between its ports in hardware */
	ETHERNET_HW_PORT_FORWARDING	= BIT(21),

	/** The device applies a spanning tree port state to its hardware
	 *  forwarding and passes BPDUs to the host, see
	 *  @ref ethernet_stp_port_state.
	 */
	ETHERNET_HW_STP_PORT_STATE	= BIT(22),
};

/** DSA port type of an Ethernet interface */
enum dsa_port_type {
	/** Not a DSA port */
	NON_DSA_PORT,
	/** Ethernet interface connected to the CPU port of a DSA switch */
	DSA_CONDUIT_PORT,
	/** DSA switch user port */
	DSA_USER_PORT,
	/** DSA switch CPU port */
	DSA_CPU_PORT,
	/** DSA switch port connected to another DSA switch */
	DSA_PORT,
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_config_type {
	ETHERNET_CONFIG_TYPE_MAC_ADDRESS,
	ETHERNET_CONFIG_TYPE_QAV_PARAM,
	ETHERNET_CONFIG_TYPE_QBV_PARAM,
	ETHERNET_CONFIG_TYPE_QBU_PARAM,
	ETHERNET_CONFIG_TYPE_TXTIME_PARAM,
	ETHERNET_CONFIG_TYPE_PROMISC_MODE,
	ETHERNET_CONFIG_TYPE_PRIORITY_QUEUES_NUM,
	ETHERNET_CONFIG_TYPE_FILTER,
	ETHERNET_CONFIG_TYPE_PORTS_NUM,
	ETHERNET_CONFIG_TYPE_TXINJECTION_MODE,
	ETHERNET_CONFIG_TYPE_RX_CHECKSUM_SUPPORT,
	ETHERNET_CONFIG_TYPE_TX_CHECKSUM_SUPPORT,
	ETHERNET_CONFIG_TYPE_EXTRA_TX_PKT_HEADROOM,
	ETHERNET_CONFIG_TYPE_STP_PORT_STATE,
	ETHERNET_CONFIG_TYPE_FDB_FLUSH,
};

enum ethernet_qav_param_type {
	ETHERNET_QAV_PARAM_TYPE_DELTA_BANDWIDTH,
	ETHERNET_QAV_PARAM_TYPE_IDLE_SLOPE,
	ETHERNET_QAV_PARAM_TYPE_OPER_IDLE_SLOPE,
	ETHERNET_QAV_PARAM_TYPE_TRAFFIC_CLASS,
	ETHERNET_QAV_PARAM_TYPE_STATUS,
};

/** @endcond */

/** Ethernet Qav specific parameters */
struct ethernet_qav_param {
	/** ID of the priority queue to use */
	int queue_id;
	/** Type of Qav parameter */
	enum ethernet_qav_param_type type;
	union {
		/** True if Qav is enabled for queue */
		bool enabled;
		/** Delta Bandwidth (percentage of bandwidth) */
		unsigned int delta_bandwidth;
		/** Idle Slope (bits per second) */
		unsigned int idle_slope;
		/** Oper Idle Slope (bits per second) */
		unsigned int oper_idle_slope;
		/** Traffic class the queue is bound to */
		unsigned int traffic_class;
	} /**< Value for the selected Qav parameter type */;
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_qbv_param_type {
	ETHERNET_QBV_PARAM_TYPE_STATUS,
	ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST,
	ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN,
	ETHERNET_QBV_PARAM_TYPE_TIME,
};

enum ethernet_qbv_state_type {
	ETHERNET_QBV_STATE_TYPE_ADMIN,
	ETHERNET_QBV_STATE_TYPE_OPER,
};

enum ethernet_gate_state_operation {
	ETHERNET_SET_GATE_STATE,
	ETHERNET_SET_AND_HOLD_MAC_STATE,
	ETHERNET_SET_AND_RELEASE_MAC_STATE,
};

/** @endcond */

/** Ethernet Qbv specific parameters */
struct ethernet_qbv_param {
	/** Port id */
	int port_id;
	/** Type of Qbv parameter */
	enum ethernet_qbv_param_type type;
	/** What state (Admin/Oper) parameters are these */
	enum ethernet_qbv_state_type state;
	union {
		/** True if Qbv is enabled or not */
		bool enabled;

		/** Gate control information */
		struct {
			/** True = open, False = closed */
			bool gate_status[NET_TC_TX_COUNT];

			/** GateState operation */
			enum ethernet_gate_state_operation operation;

			/** Time interval ticks (nanoseconds) */
			uint32_t time_interval;

			/** Gate control list row */
			uint16_t row;
		} gate_control;

		/** Number of entries in gate control list */
		uint32_t gate_control_list_len;

		/**
		 * The time values are set in one go when type is set to
		 * ETHERNET_QBV_PARAM_TYPE_TIME
		 */
		struct {
			/** Base time */
			struct net_ptp_extended_time base_time;

			/** Cycle time */
			struct net_ptp_time cycle_time;

			/** Extension time (nanoseconds) */
			uint32_t extension_time;
		};
	} /**< Value for the selected Qbv parameter type */;
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_qbu_param_type {
	ETHERNET_QBU_PARAM_TYPE_STATUS,
	ETHERNET_QBU_PARAM_TYPE_RELEASE_ADVANCE,
	ETHERNET_QBU_PARAM_TYPE_HOLD_ADVANCE,
	ETHERNET_QBU_PARAM_TYPE_PREEMPTION_STATUS_TABLE,

	/* Some preemption settings are from Qbr spec. */
	ETHERNET_QBR_PARAM_TYPE_LINK_PARTNER_STATUS,
	ETHERNET_QBR_PARAM_TYPE_ADDITIONAL_FRAGMENT_SIZE,
};

enum ethernet_qbu_preempt_status {
	ETHERNET_QBU_STATUS_EXPRESS,
	ETHERNET_QBU_STATUS_PREEMPTABLE
} __packed;

/** @endcond */

/** Ethernet Qbu specific parameters */
struct ethernet_qbu_param {
	/** Port id */
	int port_id;
	/** Type of Qbu parameter */
	enum ethernet_qbu_param_type type;
	union {
		/** Hold advance (nanoseconds) */
		uint32_t hold_advance;

		/** Release advance (nanoseconds) */
		uint32_t release_advance;

		/** sequence of framePreemptionAdminStatus values */
		enum ethernet_qbu_preempt_status
				frame_preempt_statuses[NET_TC_TX_COUNT];

		/** True if Qbu is enabled or not */
		bool enabled;

		/** Link partner status (from Qbr) */
		bool link_partner_status;

		/**
		 * Additional fragment size (from Qbr). The minimum non-final
		 * fragment size is (additional_fragment_size + 1) * 64 octets
		 */
		uint8_t additional_fragment_size : 2;
	} /**< Value for the selected Qbu parameter type */;
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_filter_type {
	ETHERNET_FILTER_TYPE_SRC_MAC_ADDRESS,
	ETHERNET_FILTER_TYPE_DST_MAC_ADDRESS,
};

/** @endcond */

/** Types of Ethernet L2 */
enum ethernet_if_types {
	/** IEEE 802.3 Ethernet (default) */
	L2_ETH_IF_TYPE_ETHERNET,

	/** IEEE 802.11 Wi-Fi*/
	L2_ETH_IF_TYPE_WIFI,
} __packed;

/**
 * @brief Ethernet filter description
 *
 * The Ethernet L2 keeps track of the multicast addresses that the upper
 * layers have joined, so a driver is told to set a given address only when
 * the first user joins the group and to unset it only when the last user
 * leaves. A driver therefore does not need to count how many times an
 * address was registered.
 *
 * A driver may also treat the request as a hint that the set of multicast
 * addresses changed and reprogram its receive filter from scratch by
 * iterating the addresses with net_eth_mcast_addr_foreach(). This is the
 * preferred approach for devices that filter by a hash of the address, as
 * such a device cannot tell from a single address whether some other
 * address still needs the same hash bucket.
 *
 * The multicast destination addresses given to
 * NET_REQUEST_ETHERNET_SET_MAC_FILTER share the same accounting, so the
 * guarantee holds for them too. Source addresses and unicast destination
 * addresses are not tracked and are passed to the driver as they are.
 *
 * The number of multicast addresses an interface can track is limited, so
 * joining a group fails with -ENOMEM once the interface is out of room, and
 * unsetting a multicast address that was never set fails with -ENOENT.
 */
struct ethernet_filter {
	/** Type of filter */
	enum ethernet_filter_type type;
	/** MAC address to filter */
	struct net_eth_addr mac_address;
	/** Set (true) or unset (false) the filter */
	bool set;
};

/** @cond INTERNAL_HIDDEN */

/* How many L2 multicast addresses one interface can track. The build system
 * sums up what the subsystems asked for and gives the result here, the
 * Kconfig value is only the floor and is used if the header is compiled
 * outside of a Zephyr build.
 */
#ifndef NET_ETH_MCAST_FILTER_COUNT
#define NET_ETH_MCAST_FILTER_COUNT CONFIG_NET_L2_ETHERNET_MCAST_FILTER_COUNT
#endif

/* The L2 multicast addresses are tracked only if something joins the groups,
 * either the IP level, a packet socket, or other parts of the system.
 */
#if defined(CONFIG_NET_L2_ETHERNET) && !defined(CONFIG_NET_RAW_MODE) &&	\
	(NET_ETH_MCAST_FILTER_COUNT > 0)
#define NET_ETH_MCAST_FILTER_SUPPORTED 1
#endif

/** @endcond */

/**
 * @brief L2 multicast address of a network interface
 *
 * Stores a link layer multicast address that the interface listens to, and
 * the number of users that have joined it.
 */
struct net_eth_mcast_addr {
	/** Multicast MAC address */
	struct net_eth_addr addr;

	/** Reference counter. Used to track the multicast group joining and
	 * leaving from the IP level and from the packet sockets.
	 */
	atomic_t atomic_ref;

	/** Is this address used or not */
	uint8_t is_used : 1;

	uint8_t _unused : 7;
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_txtime_param_type {
	ETHERNET_TXTIME_PARAM_TYPE_ENABLE_QUEUES,
};

/** @endcond */

/** Ethernet TXTIME specific parameters */
struct ethernet_txtime_param {
	/** Type of TXTIME parameter */
	enum ethernet_txtime_param_type type;
	/** Queue number for configuring TXTIME */
	int queue_id;
	/** Enable or disable TXTIME per queue */
	bool enable_txtime;
};

/** Protocols that are supported by checksum offloading */
enum ethernet_checksum_support {
	/** Device does not support any L3/L4 checksum offloading */
	ETHERNET_CHECKSUM_SUPPORT_NONE			= NET_IF_CHECKSUM_NONE_BIT,
	/** Device supports checksum offloading for the IPv4 header */
	ETHERNET_CHECKSUM_SUPPORT_IPV4_HEADER		= NET_IF_CHECKSUM_IPV4_HEADER_BIT,
	/** Device supports checksum offloading for ICMPv4 payload */
	ETHERNET_CHECKSUM_SUPPORT_IPV4_ICMP		= NET_IF_CHECKSUM_IPV4_ICMP_BIT,
	/** Device supports checksum offloading for TCP payload in IPv4 */
	ETHERNET_CHECKSUM_SUPPORT_IPV4_TCP		= NET_IF_CHECKSUM_IPV4_TCP_BIT,
	/** Device supports checksum offloading for UDP payload in IPv4 */
	ETHERNET_CHECKSUM_SUPPORT_IPV4_UDP		= NET_IF_CHECKSUM_IPV4_UDP_BIT,
	/** Device supports checksum offloading for ICMPv6 payload */
	ETHERNET_CHECKSUM_SUPPORT_IPV6_ICMP		= NET_IF_CHECKSUM_IPV6_ICMP_BIT,
	/** Device supports checksum offloading for TCP payload in IPv6 */
	ETHERNET_CHECKSUM_SUPPORT_IPV6_TCP		= NET_IF_CHECKSUM_IPV6_TCP_BIT,
	/** Device supports checksum offloading for UDP payload in IPv6 */
	ETHERNET_CHECKSUM_SUPPORT_IPV6_UDP		= NET_IF_CHECKSUM_IPV6_UDP_BIT,
};

/**
 * @brief Spanning tree state of a port that forwards in hardware
 *
 * The Ethernet bridge sets it with ETHERNET_CONFIG_TYPE_STP_PORT_STATE on a
 * port whose device reports ETHERNET_HW_STP_PORT_STATE, and asks the device
 * to remove the addresses it learned on the port with
 * ETHERNET_CONFIG_TYPE_FDB_FLUSH. In every state the device passes the BPDUs
 * received on the port to the host and sends the ones the host gives it.
 * A port not under the spanning tree protocol is in the forwarding state.
 */
enum ethernet_stp_port_state {
	/** Neither learn source addresses nor forward frames */
	ETHERNET_STP_PORT_STATE_DISCARDING,
	/** Learn source addresses, do not forward frames */
	ETHERNET_STP_PORT_STATE_LEARNING,
	/** Learn source addresses and forward frames */
	ETHERNET_STP_PORT_STATE_FORWARDING,
};

/** @cond INTERNAL_HIDDEN */

struct ethernet_config {
	union {
		bool promisc_mode;
		bool txinjection_mode;

		struct net_eth_addr mac_address;

		struct ethernet_qav_param qav_param;
		struct ethernet_qbv_param qbv_param;
		struct ethernet_qbu_param qbu_param;
		struct ethernet_txtime_param txtime_param;

		int priority_queues_num;
		int ports_num;

		enum ethernet_checksum_support chksum_support;

		struct ethernet_filter filter;

		uint16_t extra_tx_pkt_headroom;

		enum ethernet_stp_port_state stp_port_state;
	} /**< Value for the selected Ethernet configuration type */;
};

/** @endcond */

/** Ethernet statistics type (bitmap) */
enum ethernet_stats_type {
	/** Common statistics only (excludes vendor statistics) */
	ETHERNET_STATS_TYPE_COMMON = BIT(0),
	/** Vendor statistics only */
	ETHERNET_STATS_TYPE_VENDOR = BIT(1),
	/** All statistics */
	ETHERNET_STATS_TYPE_ALL = 0xFFFFFFFFU,
};

/** Ethernet L2 API operations. */
__subsystem struct ethernet_driver_api {
	/**
	 * The net_if_driver_api must be placed in first position in this
	 * struct so that we are compatible with network interface API.
	 */
	struct net_if_driver_api iface_api;

	/** Collect optional ethernet specific statistics. This pointer
	 * should be set by driver if statistics needs to be collected
	 * for that driver.
	 */
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	struct net_stats_eth *(*get_stats)(const struct device *dev, struct net_if *iface);

	/** Optional function to collect ethernet specific statistics with
	 * type filter. If NULL, get_stats() will be called instead, which
	 * is equivalent to calling this with ETHERNET_STATS_TYPE_ALL.
	 * @param type Bitmask of ethernet_stats_type values.
	 */
	struct net_stats_eth *(*get_stats_type)(const struct device *dev,
						 struct net_if *iface,
						 uint32_t type);
#endif

	/** Start the device */
	int (*start)(const struct device *dev, struct net_if *iface);

	/** Stop the device */
	int (*stop)(const struct device *dev, struct net_if *iface);

	/** Get the device capabilities */
	enum ethernet_hw_caps (*get_capabilities)(const struct device *dev, struct net_if *iface);

	/** Set specific hardware configuration */
	int (*set_config)(const struct device *dev,
			  struct net_if *iface,
			  enum ethernet_config_type type,
			  const struct ethernet_config *config);

	/** Get hardware specific configuration */
	int (*get_config)(const struct device *dev,
			  struct net_if *iface,
			  enum ethernet_config_type type,
			  struct ethernet_config *config);

	/** The IP stack will call this function when a VLAN tag is enabled
	 * or disabled. If enable is set to true, then the VLAN tag was added,
	 * if it is false then the tag was removed. The driver can utilize
	 * this information if needed.
	 */
#if defined(CONFIG_NET_VLAN)
	int (*vlan_setup)(const struct device *dev, struct net_if *iface,
			  uint16_t tag, bool enable);
#endif /* CONFIG_NET_VLAN */

	/** Return ptp_clock device that is tied to this ethernet device */
#if defined(CONFIG_PTP_CLOCK)
	const struct device *(*get_ptp_clock)(const struct device *dev, struct net_if *iface);
#endif /* CONFIG_PTP_CLOCK */

	/** Return PHY device that is tied to this ethernet device */
	const struct device *(*get_phy)(const struct device *dev, struct net_if *iface);

	/** Send a network packet */
	int (*send)(const struct device *dev, struct net_pkt *pkt);
};

/** @cond INTERNAL_HIDDEN */

DEVICE_API_EXTENDS(ethernet, net_if, iface_api);

struct net_eth_hdr {
	struct net_eth_addr dst;
	struct net_eth_addr src;
	uint16_t type;
} __packed;

struct ethernet_vlan {
	/** Network interface that has VLAN enabled */
	struct net_if *iface;

	/** VLAN tag */
	uint16_t tag;
};

#if defined(CONFIG_NET_VLAN_COUNT)
#define NET_VLAN_MAX_COUNT CONFIG_NET_VLAN_COUNT
#else
#define NET_VLAN_MAX_COUNT 0
#endif

/** @endcond */

/** Ethernet LLDP specific parameters */
struct ethernet_lldp {
	/** Used for track timers */
	sys_snode_t node;

	/** LLDP Data Unit mandatory TLVs for the interface. */
	const struct net_lldpdu *lldpdu;

	/** LLDP Data Unit optional TLVs for the interface */
	const uint8_t *optional_du;

	/** Length of the optional Data Unit TLVs */
	size_t optional_len;

	/** LLDP TX timer timeout */
	k_timepoint_t tx_timer_timeout;

	/** LLDP RX callback function */
	net_lldp_recv_cb_t cb;
};

/** @cond INTERNAL_HIDDEN */

enum ethernet_flags {
	ETH_CARRIER_UP,
};

/** Ethernet L2 context that is needed for VLAN */
struct ethernet_context {
	/** Flags representing ethernet state, which are accessed from multiple
	 * threads.
	 */
	atomic_t flags;

#if defined(CONFIG_NET_ETHERNET_BRIDGE)
	struct net_if *bridge;

	/* Index of this interface in the port table of its bridge */
	uint8_t bridge_port;
#endif

	/** Carrier ON/OFF handler worker. This is used to create
	 * network interface UP/DOWN event when ethernet L2 driver
	 * notices carrier ON/OFF situation. We must not create another
	 * network management event from inside management handler thus
	 * we use worker thread to trigger the UP/DOWN event.
	 */
	struct k_work carrier_work;

	/** Network interface. */
	struct net_if *iface;

#if defined(CONFIG_NET_LLDP)
	/** LLDP specific parameters */
	struct ethernet_lldp lldp;
#endif

#if defined(CONFIG_NET_ETHERNET_8021X)
	/** IEEE 802.1X supplicant of the interface */
	struct net_eth_8021x_port eth_8021x;
#endif

	/**
	 * This tells what L2 features does ethernet support.
	 */
	enum net_l2_flags ethernet_l2_flags;

#if defined(CONFIG_NET_GPTP)
	/** The gPTP port number for this network device. We need to store the
	 * port number here so that we do not need to fetch it for every
	 * incoming gPTP packet.
	 */
	uint16_t gptp_port;
#endif

#if defined(CONFIG_NET_DSA)
	/** DSA port type */
	enum dsa_port_type dsa_port;

	/** DSA switch context pointer */
	void *dsa_switch_ctx;
#endif

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED)
	/** L2 multicast addresses this interface listens to */
	struct net_eth_mcast_addr mcast_addrs[NET_ETH_MCAST_FILTER_COUNT];
#endif

	/** Is network carrier up */
	bool is_net_carrier_up : 1;

	/** Is this context already initialized */
	bool is_init : 1;

	/** Types of Ethernet network interfaces */
	enum ethernet_if_types eth_if_type;
};

/**
 * @brief Initialize Ethernet L2 stack for a given interface
 *
 * @param iface A valid pointer to a network interface
 */
void ethernet_init(struct net_if *iface);

#define ETHERNET_L2_CTX_TYPE	struct ethernet_context

/* Separate header for VLAN as some of device interfaces might not
 * support VLAN.
 */
struct net_eth_vlan_hdr {
	struct net_eth_addr dst;
	struct net_eth_addr src;
	struct {
		uint16_t tpid; /* tag protocol id  */
		uint16_t tci;  /* tag control info */
	} vlan;
	uint16_t type;
} __packed;

/** @endcond */

/**
 * @brief Check if the Ethernet MAC address is a broadcast address.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is a broadcast address, false if not
 */
static inline bool net_eth_is_addr_broadcast(struct net_eth_addr *addr)
{
	if (addr->addr[0] == 0xff &&
	    addr->addr[1] == 0xff &&
	    addr->addr[2] == 0xff &&
	    addr->addr[3] == 0xff &&
	    addr->addr[4] == 0xff &&
	    addr->addr[5] == 0xff) {
		return true;
	}

	return false;
}

/**
 * @brief Check if the Ethernet MAC address is a all zeroes address.
 *
 * @param addr A valid pointer to an Ethernet MAC address.
 *
 * @return true if address is an all zeroes address, false if not
 */
static inline bool net_eth_is_addr_all_zeroes(struct net_eth_addr *addr)
{
	if (addr->addr[0] == 0x00 &&
	    addr->addr[1] == 0x00 &&
	    addr->addr[2] == 0x00 &&
	    addr->addr[3] == 0x00 &&
	    addr->addr[4] == 0x00 &&
	    addr->addr[5] == 0x00) {
		return true;
	}

	return false;
}

/**
 * @brief Check if the Ethernet MAC address is unspecified.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is unspecified, false if not
 */
static inline bool net_eth_is_addr_unspecified(struct net_eth_addr *addr)
{
	if (addr->addr[0] == 0x00 &&
	    addr->addr[1] == 0x00 &&
	    addr->addr[2] == 0x00 &&
	    addr->addr[3] == 0x00 &&
	    addr->addr[4] == 0x00 &&
	    addr->addr[5] == 0x00) {
		return true;
	}

	return false;
}

/**
 * @brief Check if the Ethernet MAC address is a multicast address.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is a multicast address, false if not
 */
static inline bool net_eth_is_addr_multicast(struct net_eth_addr *addr)
{
	return addr->addr[0] & 0x01;
}

/**
 * @brief Check if the Ethernet MAC address is an unicast address.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is an unicast address, false if not
 */
static inline bool net_eth_is_addr_unicast(struct net_eth_addr *addr)
{
	return !net_eth_is_addr_unspecified(addr) && !net_eth_is_addr_multicast(addr);
}

/**
 * @brief Check if the Ethernet MAC address is valid.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is valid, false if not
 */
static inline bool net_eth_is_addr_valid(struct net_eth_addr *addr)
{
	return !net_eth_is_addr_unspecified(addr) && !net_eth_is_addr_multicast(addr);
}

/**
 * @brief Check if the Ethernet MAC address is a link-local address.
 *
 * These are the reserved group addresses 01-80-C2-00-00-00 to 01-80-C2-00-00-0F of
 * IEEE Std 802.1Q-2014 8.6.3, Table 8-1, used by protocols such as the spanning tree
 * protocol, LLDP and 802.1X. A MAC Bridge never forwards a frame sent to one of them.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is a link-local address, false if not
 */
static inline bool net_eth_is_addr_link_local(const struct net_eth_addr *addr)
{
	return addr->addr[0] == 0x01 &&
	       addr->addr[1] == 0x80 &&
	       addr->addr[2] == 0xc2 &&
	       addr->addr[3] == 0x00 &&
	       addr->addr[4] == 0x00 &&
	       (addr->addr[5] & 0xf0) == 0x00;
}

/**
 * @brief Check if the Ethernet MAC address is a LLDP multicast address.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is a LLDP multicast address, false if not
 */
static inline bool net_eth_is_addr_lldp_multicast(struct net_eth_addr *addr)
{
	if (addr->addr[0] == 0x01 &&
	    addr->addr[1] == 0x80 &&
	    addr->addr[2] == 0xc2 &&
	    addr->addr[3] == 0x00 &&
	    addr->addr[4] == 0x00 &&
	    addr->addr[5] == 0x0e) {
		return true;
	}

	return false;
}

/**
 * @brief Check if the Ethernet MAC address is a PTP multicast address.
 *
 * @param addr A valid pointer to a Ethernet MAC address.
 *
 * @return true if address is a PTP multicast address, false if not
 */
static inline bool net_eth_is_addr_ptp_multicast(struct net_eth_addr *addr)
{
	if (addr->addr[0] == 0x01 &&
	    addr->addr[1] == 0x1b &&
	    addr->addr[2] == 0x19 &&
	    addr->addr[3] == 0x00 &&
	    addr->addr[4] == 0x00 &&
	    addr->addr[5] == 0x00) {
		return true;
	}

	return false;
}

/**
 * @brief Return Ethernet broadcast address.
 *
 * @return Ethernet broadcast address.
 */
const struct net_eth_addr *net_eth_broadcast_addr(void);

/**
 * @brief Convert IPv4 multicast address to Ethernet address.
 *
 * @param ipv4_addr IPv4 multicast address
 * @param mac_addr Output buffer for Ethernet address
 */
void net_eth_ipv4_mcast_to_mac_addr(const struct net_in_addr *ipv4_addr,
				    struct net_eth_addr *mac_addr);

/**
 * @brief Convert IPv6 multicast address to Ethernet address.
 *
 * @param ipv6_addr IPv6 multicast address
 * @param mac_addr Output buffer for Ethernet address
 */
void net_eth_ipv6_mcast_to_mac_addr(const struct net_in6_addr *ipv6_addr,
				    struct net_eth_addr *mac_addr);

/**
 * @typedef net_eth_mcast_addr_cb_t
 * @brief Callback used by net_eth_mcast_addr_foreach()
 *
 * @param iface Pointer to the network interface
 * @param addr Pointer to a L2 multicast address of the interface
 * @param user_data Data given to net_eth_mcast_addr_foreach()
 */
typedef void (*net_eth_mcast_addr_cb_t)(struct net_if *iface,
					const struct net_eth_mcast_addr *addr,
					void *user_data);

#if defined(NET_ETH_MCAST_FILTER_SUPPORTED) || defined(__DOXYGEN__)

/**
 * @brief Join a L2 multicast group on a network interface.
 *
 * @details Adds the address to the multicast addresses of the interface, or
 * increments the reference count of the address if the group was already
 * joined. The receive filter of the device is programmed only when the
 * address is joined by its first user. A device that has no receive filter
 * passes the group up anyway, so the group is joined in that case too.
 *
 * This is called by the Ethernet L2 itself when the IP level or a packet
 * socket joins a multicast group. Drivers should not need to call this.
 *
 * @param iface Network interface
 * @param addr Multicast MAC address to join
 *
 * @return 0 if ok, -ENOMEM if the interface cannot track another address,
 * <0 for any other error
 */
int net_eth_mcast_addr_add(struct net_if *iface,
			   const struct net_eth_addr *addr);

/**
 * @brief Leave a L2 multicast group on a network interface.
 *
 * @details Decrements the reference count of the address, and removes it
 * from the multicast addresses of the interface if this was the last user.
 * The receive filter of the device is reprogrammed only when the address is
 * left by its last user.
 *
 * @param iface Network interface
 * @param addr Multicast MAC address to leave
 *
 * @return 0 if ok, -ENOENT if the group was not joined, <0 for any other
 * error
 */
int net_eth_mcast_addr_rm(struct net_if *iface,
			  const struct net_eth_addr *addr);

/**
 * @brief Go through all the L2 multicast addresses of a network interface.
 *
 * @details Drivers that reprogram their whole receive filter when they get
 * an ETHERNET_CONFIG_TYPE_FILTER request can use this to find out what the
 * device should listen to. The callback must not join or leave a group.
 *
 * @param iface Network interface
 * @param cb Callback to call for each multicast address
 * @param user_data Data to pass to the callback
 */
void net_eth_mcast_addr_foreach(struct net_if *iface,
				net_eth_mcast_addr_cb_t cb,
				void *user_data);

/** @cond INTERNAL_HIDDEN */

/**
 * @brief Join or leave the L2 multicast group of an IP multicast address.
 *
 * @details Converts the IP address to its Ethernet multicast address and
 * calls net_eth_mcast_addr_add() or net_eth_mcast_addr_rm() with it.
 *
 * @param iface Network interface
 * @param addr IPv4 or IPv6 multicast address
 * @param add True to join the group, false to leave it
 *
 * @return -EINVAL if the address family is not supported, otherwise the
 * return value of net_eth_mcast_addr_add() or net_eth_mcast_addr_rm()
 */
int net_eth_mcast_ip_addr_update(struct net_if *iface, const struct net_addr *addr, bool add);

/** @endcond */

#else /* NET_ETH_MCAST_FILTER_SUPPORTED */

static inline int net_eth_mcast_addr_add(struct net_if *iface,
					 const struct net_eth_addr *addr)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(addr);

	return -ENOTSUP;
}

static inline int net_eth_mcast_addr_rm(struct net_if *iface,
					const struct net_eth_addr *addr)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(addr);

	return -ENOTSUP;
}

static inline void net_eth_mcast_addr_foreach(struct net_if *iface,
					      net_eth_mcast_addr_cb_t cb,
					      void *user_data)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(cb);
	ARG_UNUSED(user_data);
}

static inline int net_eth_mcast_ip_addr_update(struct net_if *iface __unused,
					       const struct net_addr *addr __unused,
					       bool add __unused)
{
	return -ENOTSUP;
}

#endif /* NET_ETH_MCAST_FILTER_SUPPORTED */

/**
 * @brief Return ethernet device hardware capability information.
 *
 * @param iface Network interface
 *
 * @return Hardware capabilities
 */
static inline
enum ethernet_hw_caps net_eth_get_hw_capabilities(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *api;

	NET_ASSERT(dev != NULL);

	api = (const struct ethernet_driver_api *)dev->api;
	if (api->get_capabilities == NULL) {
		return (enum ethernet_hw_caps)0;
	}

	return api->get_capabilities(dev, iface);
}

/**
 * @brief Return the DSA port type of an Ethernet interface.
 *
 * @param iface Network interface
 *
 * @return DSA port type, NON_DSA_PORT if DSA is disabled
 */
static inline enum dsa_port_type net_eth_get_dsa_port_type(struct net_if *iface)
{
#if defined(CONFIG_NET_DSA)
	struct ethernet_context *eth_ctx = net_if_l2_data(iface);

	NET_ASSERT(eth_ctx != NULL);

	return eth_ctx->dsa_port;
#else
	ARG_UNUSED(iface);

	return NON_DSA_PORT;
#endif
}

/**
 * @brief Return ethernet device hardware configuration information.
 *
 * @param iface Network interface
 * @param type configuration type
 * @param config Ethernet configuration
 *
 * @return 0 if ok, <0 if error
 */
static inline
int net_eth_get_hw_config(struct net_if *iface, enum ethernet_config_type type,
			 struct ethernet_config *config)
{
	const struct device *dev = net_if_get_device(iface);
	const struct ethernet_driver_api *eth;

	NET_ASSERT(dev != NULL);

	eth = (const struct ethernet_driver_api *)dev->api;

	NET_ASSERT(eth != NULL);

	if (!eth->get_config) {
		return -ENOTSUP;
	}

	return eth->get_config(dev, iface, type, config);
}


/**
 * @brief Add VLAN tag to the interface.
 *
 * @param iface Interface to use.
 * @param tag VLAN tag to add, from 1 to 4094
 *
 * @return 0 if ok, -EBADF if the tag is out of range, <0 if other error
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
int net_eth_vlan_enable(struct net_if *iface, uint16_t tag);
#else
static inline int net_eth_vlan_enable(struct net_if *iface, uint16_t tag)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(tag);

	return -EINVAL;
}
#endif

/**
 * @brief Remove VLAN tag from the interface.
 *
 * @param iface Interface to use.
 * @param tag VLAN tag to remove
 *
 * @return 0 if ok, <0 if error
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
int net_eth_vlan_disable(struct net_if *iface, uint16_t tag);
#else
static inline int net_eth_vlan_disable(struct net_if *iface, uint16_t tag)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(tag);

	return -EINVAL;
}
#endif

/**
 * @brief Return VLAN tag specified to network interface.
 *
 * Note that the interface parameter must be the VLAN interface,
 * and not the Ethernet one.
 *
 * @param iface VLAN network interface.
 *
 * @return VLAN tag for this interface or NET_VLAN_TAG_UNSPEC if VLAN
 * is not configured for that interface.
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
uint16_t net_eth_get_vlan_tag(struct net_if *iface);
#else
static inline uint16_t net_eth_get_vlan_tag(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return NET_VLAN_TAG_UNSPEC;
}
#endif

/**
 * @brief Return network interface related to this VLAN tag
 *
 * @param iface Main network interface (not the VLAN one).
 * @param tag VLAN tag
 *
 * @return Network interface related to this tag or NULL if no such interface
 * exists.
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
struct net_if *net_eth_get_vlan_iface(struct net_if *iface, uint16_t tag);
#else
static inline
struct net_if *net_eth_get_vlan_iface(struct net_if *iface, uint16_t tag)
{
	/* Special case for priority tagged frames, without vlan ifaces being present */
	if (IS_ENABLED(CONFIG_NET_VLAN) && (tag == NET_VLAN_TAG_PRIORITY)) {
		return iface;
	}

	return NULL;
}
#endif

/**
 * @brief Return main network interface that is attached to this VLAN tag.
 *
 * @param iface VLAN network interface. This is used to get the
 *        pointer to ethernet L2 context
 *
 * @return Network interface related to this tag or NULL if no such interface
 * exists.
 */
static inline struct net_if *net_eth_get_vlan_main(struct net_if *iface)
{
	return net_virtual_get_iface(iface);
}

/**
 * @brief Check if there are any VLAN interfaces enabled to this specific
 *        Ethernet network interface or if priority tagged frames (tag 0)
 *        are supported.
 *
 * Note that the iface must be the actual Ethernet interface and not the
 * virtual VLAN interface.
 *
 * @param ctx Ethernet context
 * @param iface Ethernet network interface
 *
 * @return True if there are enabled VLANs for this network interface,
 *         false if not.
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
bool net_eth_is_vlan_enabled(struct ethernet_context *ctx,
			     struct net_if *iface);
#else
static inline bool net_eth_is_vlan_enabled(struct ethernet_context *ctx,
					   struct net_if *iface)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(iface);

	return IS_ENABLED(CONFIG_NET_VLAN);
}
#endif

/**
 * @brief Get VLAN status for a given network interface (enabled or not).
 *
 * @param iface Network interface
 *
 * @return True if VLAN is enabled for this network interface, false if not.
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
bool net_eth_get_vlan_status(struct net_if *iface);
#else
static inline bool net_eth_get_vlan_status(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return false;
}
#endif

/**
 * @brief Check if the given interface is a VLAN interface.
 *
 * @param iface Network interface
 *
 * @return True if this network interface is VLAN one, false if not.
 */
#if defined(CONFIG_NET_VLAN) && NET_VLAN_MAX_COUNT > 0
bool net_eth_is_vlan_interface(struct net_if *iface);
#else
static inline bool net_eth_is_vlan_interface(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return false;
}
#endif

/** @cond INTERNAL_HIDDEN */

#if !defined(CONFIG_ETH_DRIVER_RAW_MODE)

#define Z_ETH_NET_DEVICE_INIT_INSTANCE(node_id, dev_id, name, instance,	\
				       init_fn, pm, data, config, prio,	\
				       api, mtu)			\
	Z_NET_DEVICE_INIT_INSTANCE(node_id, dev_id, name, instance,	\
				   init_fn, pm, data, config, prio,	\
				   api, ETHERNET_L2,			\
				   NET_L2_GET_CTX_TYPE(ETHERNET_L2), mtu)

#else /* CONFIG_ETH_DRIVER_RAW_MODE */

#define Z_ETH_NET_DEVICE_INIT_INSTANCE(node_id, dev_id, name, instance,	\
				       init_fn, pm, data, config, prio,	\
				       api, mtu)			\
	Z_DEVICE_STATE_DEFINE(dev_id);					\
	Z_DEVICE_DEFINE(node_id, dev_id, name, init_fn, NULL,		\
			Z_DEVICE_DT_FLAGS(node_id), pm, data,		\
			config, POST_KERNEL, prio, api,			\
			&Z_DEVICE_STATE_NAME(dev_id));

#endif /* CONFIG_ETH_DRIVER_RAW_MODE */

#define Z_ETH_NET_DEVICE_INIT(node_id, dev_id, name, init_fn, pm, data,	\
			      config, prio, api, mtu)			\
	Z_ETH_NET_DEVICE_INIT_INSTANCE(node_id, dev_id, name, 0,	\
				       init_fn, pm, data, config, prio,	\
				       api, mtu)

/** @endcond */

/**
 * @brief Create an Ethernet network interface and bind it to network device.
 *
 * @param dev_id Network device id.
 * @param name The name this instance of the driver exposes to
 * the system.
 * @param init_fn Address to the init function of the driver.
 * @param pm Reference to struct pm_device associated with the device.
 * (optional).
 * @param data Pointer to the device's private data.
 * @param config The address to the structure containing the
 * configuration information for this instance of the driver.
 * @param prio The initialization level at which configuration occurs.
 * @param api Provides an initial pointer to the API function struct
 * used by the driver. Can be NULL.
 * @param mtu Maximum transfer unit in bytes for this network interface.
 */
#define ETH_NET_DEVICE_INIT(dev_id, name, init_fn, pm, data, config,	\
			    prio, api, mtu)				\
	Z_ETH_NET_DEVICE_INIT(DT_INVALID_NODE, dev_id, name, init_fn,	\
			      pm, data, config, prio, api, mtu)

/**
 * @brief Create multiple Ethernet network interfaces and bind them to network
 * devices.
 * If your network device needs more than one instance of a network interface,
 * use this macro below and provide a different instance suffix each time
 * (0, 1, 2, ... or a, b, c ... whatever works for you)
 *
 * @param dev_id Network device id.
 * @param name The name this instance of the driver exposes to
 * the system.
 * @param instance Instance identifier.
 * @param init_fn Address to the init function of the driver.
 * @param pm Reference to struct pm_device associated with the device.
 * (optional).
 * @param data Pointer to the device's private data.
 * @param config The address to the structure containing the
 * configuration information for this instance of the driver.
 * @param prio The initialization level at which configuration occurs.
 * @param api Provides an initial pointer to the API function struct
 * used by the driver. Can be NULL.
 * @param mtu Maximum transfer unit in bytes for this network interface.
 */
#define ETH_NET_DEVICE_INIT_INSTANCE(dev_id, name, instance, init_fn,	\
				     pm, data, config, prio, api, mtu)	\
	Z_ETH_NET_DEVICE_INIT_INSTANCE(DT_INVALID_NODE, dev_id, name,	\
				       instance, init_fn, pm, data,	\
				       config, prio, api, mtu)

/**
 * @brief Like ETH_NET_DEVICE_INIT but taking metadata from a devicetree.
 * Create an Ethernet network interface and bind it to network device.
 *
 * @param node_id The devicetree node identifier.
 * @param init_fn Address to the init function of the driver.
 * @param pm Reference to struct pm_device associated with the device.
 * (optional).
 * @param data Pointer to the device's private data.
 * @param config The address to the structure containing the
 * configuration information for this instance of the driver.
 * @param prio The initialization level at which configuration occurs.
 * @param api Provides an initial pointer to the API function struct
 * used by the driver. Can be NULL.
 * @param mtu Maximum transfer unit in bytes for this network interface.
 */
#define ETH_NET_DEVICE_DT_DEFINE(node_id, init_fn, pm, data, config,	\
				 prio, api, mtu)			\
	Z_ETH_NET_DEVICE_INIT(node_id, Z_DEVICE_DT_DEV_ID(node_id),	\
			      DEVICE_DT_NAME(node_id), init_fn, pm,	\
			      data, config, prio, api, mtu)

/**
 * @brief Like ETH_NET_DEVICE_DT_DEFINE for an instance of a DT_DRV_COMPAT
 * compatible
 *
 * @param inst instance number.  This is replaced by
 * <tt>DT_DRV_INST(inst)</tt> in the call to ETH_NET_DEVICE_DT_DEFINE.
 *
 * @param ... other parameters as expected by ETH_NET_DEVICE_DT_DEFINE.
 */
#define ETH_NET_DEVICE_DT_INST_DEFINE(inst, ...) \
	ETH_NET_DEVICE_DT_DEFINE(DT_DRV_INST(inst), __VA_ARGS__)

/**
 * @brief Ethernet L3 protocol register macro.
 *
 * The handler returns NET_OK when it took ownership of the packet, NET_DROP to have the
 * packet dropped, and NET_CONTINUE to have it processed further. Several handlers can be
 * registered for a protocol type: they are called in no particular order until one returns
 * NET_OK or NET_DROP.
 *
 * @param name Name of the L3 protocol.
 * @param ptype Ethernet protocol type.
 * @param handler Handler function for this protocol type.
 */
#define ETH_NET_L3_REGISTER(name, ptype, handler) \
	NET_L3_REGISTER(&NET_L2_GET_NAME(ETHERNET), name, ptype, handler)

/** @brief MAC address configuration types */
enum net_eth_mac_type {
	/** MAC address is handled by the driver (backwards compatible case) */
	NET_ETH_MAC_DEFAULT = 0,
	/** A random MAC address is generated during initialization */
	NET_ETH_MAC_RANDOM,
	/**
	 * The MAC address is read from an NVMEM cell
	 * @kconfig_dep{CONFIG_NVMEM}
	 */
	NET_ETH_MAC_NVMEM,
	/** A static MAC address is provided in the device tree. */
	NET_ETH_MAC_STATIC,
};

/** @brief MAC address configuration */
struct net_eth_mac_config {
	/** The configuration type */
	enum net_eth_mac_type type;
	/**
	 * The static MAC address part.
	 * If less than 6 bytes are provided, this can be used as a prefix for
	 * a random generated MAC address or data read from an NVMEM cell.
	 * For example to set the OUI.
	 */
	uint8_t addr[NET_ETH_ADDR_LEN];
	/** The length of the statically provided part */
	uint8_t addr_len;
#if defined(CONFIG_NVMEM) || defined(__DOXYGEN__)
	/**
	 * The NVMEM cell to read the MAC address from
	 * @kconfig_dep{CONFIG_NVMEM}
	 */
	struct nvmem_cell cell;
#endif
};

/** @cond INTERNAL_HIDDEN */

#define Z_NET_ETH_MAC_NODE_IS_RANDOM(node_id) || DT_PROP_OR(node_id, zephyr_random_mac_address, 0)
#define Z_NET_ETH_MAC_NODE_IS_NVMEM(node_id)  || DT_NVMEM_CELLS_HAS_NAME(node_id, mac_address)
#define Z_NET_ETH_MAC_NODE_IS_STATIC(node_id) || DT_NODE_HAS_PROP(node_id, local_mac_address)

/* Whether any enabled ethernet node needs the given MAC address configuration type */
#define Z_NET_ETH_MAC_ANY_RANDOM                                                                   \
	(0 DT_FOREACH_CLASS_STATUS_OKAY(ethernet, Z_NET_ETH_MAC_NODE_IS_RANDOM))
#define Z_NET_ETH_MAC_ANY_NVMEM                                                                    \
	(0 DT_FOREACH_CLASS_STATUS_OKAY(ethernet, Z_NET_ETH_MAC_NODE_IS_NVMEM))
#define Z_NET_ETH_MAC_ANY_STATIC                                                                   \
	(0 DT_FOREACH_CLASS_STATUS_OKAY(ethernet, Z_NET_ETH_MAC_NODE_IS_STATIC))

/** @endcond */

/**
 * @brief Load a MAC address from a MAC address configuration structure with the specified type.
 *
 * In the case of a randomized MAC address, the universal vs local (U/L) bit is set to a
 * locally administered address (LAA) and the unicast vs multicast (I/G) bit is cleared to make it
 * a unicast address.
 *
 * @param cfg The MAC address configuration.
 * @param mac_addr The resulting MAC address buffer, needs a size of @ref NET_ETH_ADDR_LEN bytes.
 *
 * @retval -ENODATA No MAC address configuration data is loaded.
 * @retval <0 Negative errno code if failure.
 * @retval 0 If successful.
 */
static inline int net_eth_mac_load(const struct net_eth_mac_config *cfg, uint8_t *mac_addr)
{
	if (cfg == NULL || cfg->type == NET_ETH_MAC_DEFAULT) {
		return -ENODATA;
	}

	/* Copy the static part */
	memcpy(mac_addr, cfg->addr, cfg->addr_len);

#if Z_NET_ETH_MAC_ANY_RANDOM
	if (cfg->type == NET_ETH_MAC_RANDOM) {
		sys_rand_get(&mac_addr[cfg->addr_len], NET_ETH_ADDR_LEN - cfg->addr_len);

		/* Clear group bit, multicast (I/G) */
		mac_addr[0] &= ~0x01;
		/* Set MAC address locally administered, unicast (LAA) */
		mac_addr[0] |= 0x02;

		return 0;
	}
#endif

#if defined(CONFIG_NVMEM) && Z_NET_ETH_MAC_ANY_NVMEM
	if (cfg->type == NET_ETH_MAC_NVMEM) {
		return nvmem_cell_read(&cfg->cell, &mac_addr[cfg->addr_len], 0,
				       NET_ETH_ADDR_LEN - cfg->addr_len);
	}
#endif

#if Z_NET_ETH_MAC_ANY_STATIC
	if (cfg->type == NET_ETH_MAC_STATIC) {
		return 0;
	}
#endif

	return -ENODATA;
}

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_NVMEM) || defined(__DOXYGEN__)
/**
 * @brief Initialize the NVMEM cell for the ethernet MAC config for
 * the given DT node identifier.
 *
 * @param node_id Node identifier.
 */
#define Z_NET_ETH_MAC_DEV_CONFIG_INIT_CELL(node_id)                                                \
	.cell = NVMEM_CELL_GET_BY_NAME_OR(node_id, mac_address, {0}),
#else
#define Z_NET_ETH_MAC_DEV_CONFIG_INIT_CELL(node_id)
#endif

#define Z_NET_ETH_MAC_DT_CONFIG_INIT_RANDOM(node_id)                                               \
	{                                                                                          \
		.type = NET_ETH_MAC_RANDOM,                                                        \
		.addr = DT_PROP_OR(node_id, zephyr_mac_address_prefix, {0}),                       \
		.addr_len = DT_PROP_LEN_OR(node_id, zephyr_mac_address_prefix, 0),                 \
	}

#define Z_NET_ETH_MAC_DT_CONFIG_INIT_NVMEM(node_id)                                                \
	{                                                                                          \
		.type = NET_ETH_MAC_NVMEM,                                                         \
		.addr = DT_PROP_OR(node_id, zephyr_mac_address_prefix, {0}),                       \
		.addr_len = DT_PROP_LEN_OR(node_id, zephyr_mac_address_prefix, 0),                 \
		Z_NET_ETH_MAC_DEV_CONFIG_INIT_CELL(node_id)                                        \
	}

#define Z_NET_ETH_MAC_DT_CONFIG_INIT_STATIC(node_id)                                               \
	{                                                                                          \
		.type = NET_ETH_MAC_STATIC,                                                        \
		.addr = DT_PROP(node_id, local_mac_address),                                       \
		.addr_len = DT_PROP_LEN(node_id, local_mac_address),                               \
	}

#define Z_NET_ETH_MAC_DT_CONFIG_INIT_DEFAULT(node_id)                                              \
	{                                                                                          \
		.type = NET_ETH_MAC_DEFAULT,                                                       \
	}

/** @endcond */

/**
 * @brief Initialize the ethernet MAC config for the given DT node identifier.
 *
 * @param node_id Node identifier.
 */
#define NET_ETH_MAC_DT_CONFIG_INIT(node_id)                                                        \
	COND_CASE_1(DT_PROP(node_id, zephyr_random_mac_address),                                   \
		    (Z_NET_ETH_MAC_DT_CONFIG_INIT_RANDOM(node_id)),                                \
		    DT_NVMEM_CELLS_HAS_NAME(node_id, mac_address),                                 \
		    (Z_NET_ETH_MAC_DT_CONFIG_INIT_NVMEM(node_id)),                                 \
		    DT_NODE_HAS_PROP(node_id, local_mac_address),                                  \
		    (Z_NET_ETH_MAC_DT_CONFIG_INIT_STATIC(node_id)),                                \
		    (Z_NET_ETH_MAC_DT_CONFIG_INIT_DEFAULT(node_id)))

/**
 * @brief Like NET_ETH_MAC_DT_CONFIG_INIT for an instance of a DT_DRV_COMPAT compatible
 *
 * @param inst Instance number.
 *
 * @see #NET_ETH_MAC_DT_CONFIG_INIT
 */
#define NET_ETH_MAC_DT_INST_CONFIG_INIT(inst)                                                      \
	NET_ETH_MAC_DT_CONFIG_INIT(DT_DRV_INST(inst))

/**
 * @brief Inform ethernet L2 driver that ethernet carrier is detected or was lost.
 * This happens when cable is connected or disconnected.
 *
 * @param iface Network interface
 * @param carrier_up true if carrier is detected, false if carrier was lost
 */
void net_eth_carrier_set(struct net_if *iface, bool carrier_up);

/**
 * @brief Inform ethernet L2 driver that ethernet carrier is detected.
 * This happens when cable is connected.
 *
 * @param iface Network interface
 */
static inline void net_eth_carrier_on(struct net_if *iface)
{
	net_eth_carrier_set(iface, true);
}

/**
 * @brief Inform ethernet L2 driver that ethernet carrier was lost.
 * This happens when cable is disconnected.
 *
 * @param iface Network interface
 */
static inline void net_eth_carrier_off(struct net_if *iface)
{
	net_eth_carrier_set(iface, false);
}

/**
 * @brief Set promiscuous mode either ON or OFF.
 *
 * @param iface Network interface
 *
 * @param enable on (true) or off (false)
 *
 * @return 0 if mode set or unset was successful, <0 otherwise.
 */
int net_eth_promisc_mode(struct net_if *iface, bool enable);

/**
 * @brief Set TX-Injection mode either ON or OFF.
 *
 * @param iface Network interface
 *
 * @param enable on (true) or off (false)
 *
 * @return 0 if mode set or unset was successful, <0 otherwise.
 */
int net_eth_txinjection_mode(struct net_if *iface, bool enable);

/**
 * @brief Set or unset HW filtering for MAC address @p mac.
 *
 * @details A multicast destination address is shared with the groups that
 * the IP stack and the packet sockets have joined, so the device is only
 * told to listen to it when the first user asks for it and to stop when the
 * last one is gone. Every set of such an address must therefore be matched
 * by an unset, and unsetting an address that was never set fails with
 * -ENOENT. Source addresses and unicast destination addresses are given to
 * the device as they are.
 *
 * @param iface Network interface
 * @param mac Pointer to an ethernet MAC address
 * @param type Filter type, either source or destination
 * @param enable Set (true) or unset (false)
 *
 * @return 0 if filter set or unset was successful, <0 otherwise.
 */
int net_eth_mac_filter(struct net_if *iface, struct net_eth_addr *mac,
		       enum ethernet_filter_type type, bool enable);

/**
 * @brief Return the PHY device that is tied to this ethernet network interface.
 *
 * @param iface Network interface
 *
 * @return Pointer to PHY device if found, NULL if not found.
 */
const struct device *net_eth_get_phy(struct net_if *iface);

/**
 * @brief Return PTP clock that is tied to this ethernet network interface.
 *
 * @param iface Network interface
 *
 * @return Pointer to PTP clock if found, NULL if not found or if this
 * ethernet interface does not support PTP.
 */
#if defined(CONFIG_PTP_CLOCK)
const struct device *net_eth_get_ptp_clock(struct net_if *iface);
#else
static inline const struct device *net_eth_get_ptp_clock(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return NULL;
}
#endif

/**
 * @brief Return PTP clock that is tied to this ethernet network interface
 * index.
 *
 * @param index Network interface index
 *
 * @return Pointer to PTP clock if found, NULL if not found or if this
 * ethernet interface index does not support PTP.
 */
__syscall const struct device *net_eth_get_ptp_clock_by_index(int index);

/**
 * @brief Check if the Ethernet L2 network interface can perform Wi-Fi.
 *
 * @param iface Pointer to network interface
 *
 * @return True if interface supports Wi-Fi, False otherwise.
 */
static inline bool net_eth_type_is_wifi(struct net_if *iface)
{
	const struct ethernet_context *ctx = (struct ethernet_context *)
		net_if_l2_data(iface);

	NET_ASSERT(ctx != NULL);

	return ctx->eth_if_type == L2_ETH_IF_TYPE_WIFI;
}

/**
 * @brief Check if the Ethernet L2 network interface is cabled ethernet.
 *
 * @param iface Pointer to network interface
 *
 * @return True if interface is cabled ethernet, False otherwise.
 */
static inline bool net_eth_type_is_ethernet(struct net_if *iface)
{
	const struct ethernet_context *ctx = (struct ethernet_context *)net_if_l2_data(iface);

	NET_ASSERT(ctx != NULL);

	return ctx->eth_if_type == L2_ETH_IF_TYPE_ETHERNET;
}

/**
 * @brief Set the Ethernet interface type to Wi-Fi.
 *
 * @param iface Network interface
 */
static inline void net_eth_set_if_type_wifi(struct net_if *iface)
{
	struct ethernet_context *ctx = (struct ethernet_context *)net_if_l2_data(iface);

	NET_ASSERT(ctx != NULL);

	ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#include <zephyr/syscalls/ethernet.h>

#endif /* ZEPHYR_INCLUDE_NET_ETHERNET_H_ */
