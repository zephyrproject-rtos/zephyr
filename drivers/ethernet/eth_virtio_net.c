/*
 * Copyright (c) 2025 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include "eth.h"

#define DT_DRV_COMPAT virtio_net
LOG_MODULE_REGISTER(virtio_net, CONFIG_ETHERNET_LOG_LEVEL);

enum _virtio_feature_bits {
	VIRTIO_NET_F_CSUM,
	VIRTIO_NET_F_GUEST_CSUM,
	VIRTIO_NET_F_CTRL_GUEST_OFFLOADS,
	VIRTIO_NET_F_MTU,
	VIRTIO_NET_F_MAC = 5,
	VIRTIO_NET_F_GUEST_TSO4 = 7,
	VIRTIO_NET_F_GUEST_TSO6,
	VIRTIO_NET_F_GUEST_ECN,
	VIRTIO_NET_F_GUEST_UFO,
	VIRTIO_NET_F_HOST_TSO4,
	VIRTIO_NET_F_HOST_TSO6,
	VIRTIO_NET_F_HOST_ECN,
	VIRTIO_NET_F_HOST_UFO,
	VIRTIO_NET_F_MRG_RXBUF,
	VIRTIO_NET_F_STATUS,
	VIRTIO_NET_F_CTRL_VQ,
	VIRTIO_NET_F_CTRL_RX,
	VIRTIO_NET_F_CTRL_VLAN,
	VIRTIO_NET_F_CTRL_RX_EXTRA,
	VIRTIO_NET_F_GUEST_ANNOUNCE,
	VIRTIO_NET_F_MQ,
	VIRTIO_NET_F_CTRL_MAC_ADDR,
	VIRTIO_NET_F_HASH_TUNNEL = 51,
	VIRTIO_NET_F_VQ_NOTF_COAL,
	VIRTIO_NET_F_NOTF_COAL,
	VIRTIO_NET_F_GUEST_USO4,
	VIRTIO_NET_F_GUEST_USO6,
	VIRTIO_NET_F_HOST_USO,
	VIRTIO_NET_F_HASH_REPORT,
	VIRTIO_NET_F_GUEST_HDRLEN = 59,
	VIRTIO_NET_F_RSS,
	VIRTIO_NET_F_RSC_EXT,
	VIRTIO_NET_F_STANDBY,
	VIRTIO_NET_F_SPEED_DUPLEX
};

struct _virtio_net_config {
	uint8_t mac[6];
	/* More fields exist if certain features are set by the device */
};

/* Header prepending every sent and received Ethernet frame */
struct _virtio_net_hdr {
	uint8_t flags;
	uint8_t gso_type;
	uint16_t hdr_len;
	uint16_t gso_size;
	uint16_t csum_start;
	uint16_t csum_offset;
	uint16_t num_buffers;
	/* There are three more fields if device has VIRTIO_NET_F_HASH_REPORT set */
};

enum _virtio_net_hdr_flags {
	VIRTIO_NET_HDR_F_NEEDS_CSUM = 1,
	VIRTIO_NET_HDR_F_DATA_VALID = 2,
	VIRTIO_NET_HDR_F_RSC_INFO = 4
};

enum _virtio_net_hdr_gso_types {
	VIRTIO_NET_HDR_GSO_NONE,
	VIRTIO_NET_HDR_GSO_TCPV4,
	VIRTIO_NET_HDR_GSO_UDP = 3,
	VIRTIO_NET_HDR_GSO_TCPV6,
	VIRTIO_NET_HDR_GSO_UDP_L4,
	VIRTIO_NET_HDR_GSO_ECN = 0x80
};

/* Control virtqueue command header, followed by command-specific data and a
 * device-written ack byte
 */
struct _virtio_net_ctrl_hdr {
	uint8_t class;
	uint8_t cmd;
} __packed;

#define VIRTIO_NET_OK  0
#define VIRTIO_NET_ERR 1

#define VIRTIO_NET_CTRL_RX            0
#define VIRTIO_NET_CTRL_RX_PROMISC    0
#define VIRTIO_NET_CTRL_RX_ALLMULTI   1
#define VIRTIO_NET_CTRL_MAC           1
#define VIRTIO_NET_CTRL_MAC_TABLE_SET 0
#define VIRTIO_NET_CTRL_MAC_ADDR_SET  1

#if defined(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)
/* MAC address table of the VIRTIO_NET_CTRL_MAC_TABLE_SET command. The
 * command carries two of these, first the unicast and then the multicast
 * table. Sized by what the Ethernet L2 tracks for the interface.
 */
struct _virtio_net_ctrl_mac {
	uint32_t entries; /* little-endian */
	uint8_t macs[NET_ETH_MCAST_FILTER_COUNT][NET_ETH_ADDR_LEN];
} __packed;
#endif /* CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER */

#define VIRTIO_NET_BUFLEN                                                                          \
	(NET_ETH_MAX_FRAME_SIZE + sizeof(struct _virtio_net_hdr))

#if defined(CONFIG_ETH_VIRTIO_NET_USO)
/* Room for a block and its link layer header */
#define VIRTIO_NET_TX_FRAME_LEN                                                                    \
	MAX(NET_ETH_MAX_FRAME_SIZE,                                                                \
	    CONFIG_ETH_VIRTIO_NET_USO_MAX_SIZE + sizeof(struct net_eth_vlan_hdr))
#else
#define VIRTIO_NET_TX_FRAME_LEN NET_ETH_MAX_FRAME_SIZE
#endif

/* Largest number of segments that a Linux host takes in one block */
#define VIRTIO_NET_USO_MAX_SEGMENTS 128

/* Descriptors of one transmitted packet of len bytes: the header, the
 * fragments of the data and the separate link layer header fragment of a
 * packet forwarded from another interface
 */
#define VIRTNET_TX_CHAIN_LEN(len) (1 + DIV_ROUND_UP(len, CONFIG_NET_BUF_DATA_SIZE) + 1)
/* Descriptors of the largest packet, a frame or a block */
#define VIRTNET_TX_MAX_CHAIN_LEN  VIRTNET_TX_CHAIN_LEN(VIRTIO_NET_TX_FRAME_LEN)
/* Room for the descriptor chains of all the packets that may be in flight */
#define VIRTNET_TXQ_SIZE          NHPOT(CONFIG_ETH_VIRTIO_NET_TX_BUFFERS * VIRTNET_TX_MAX_CHAIN_LEN)

/* Grace period to wait for a free transmit slot or descriptor. The device
 * returns a packet as soon as it has processed it, so this is only reached
 * when it stalls. Beyond that the packet is dropped.
 */
#define VIRTNET_TX_AVAIL_WAIT K_MSEC(10)

/* virtqueue pairs are numbered from 1 upwards */
/* convert pair number to virtqueue index */
#define VIRTQ_RX(n)     ((n - 1) * 2)
#define VIRTQ_TX(n)     (VIRTQ_RX(n) + 1)
/* the control virtqueue comes after all the pairs, this driver uses one */
#define VIRTQ_CTRL      (2)
/* descriptors of the control virtqueue, enough for the chain of one command */
#define VIRTQ_CTRL_SIZE 4

struct virtnet_config {
	const struct device *vdev;
	struct net_eth_mac_config mcfg;
	unsigned int inst;
};

/* Allows virtnet_rx_cb to know which virtqueue it was called by */
struct _rx_cb_data {
	struct virtnet_data *data;
	uint16_t buf_no;
};

/* A packet handed to the device: its fragments are referenced by the
 * descriptor chain following the header, so nothing is copied
 */
struct virtnet_tx_slot {
	struct _virtio_net_hdr hdr;
	struct virtnet_data *data;
	struct net_pkt *pkt;
	struct virtq_buf bufs[VIRTNET_TX_MAX_CHAIN_LEN];
};

struct virtnet_data {
	const struct device *dev;
	struct virtq vqs[3];
	struct net_if *iface;
	const struct _virtio_net_config *virtio_devcfg;
	uint8_t mac[6];
	struct _rx_cb_data rx_cb_data[CONFIG_ETH_VIRTIO_NET_RX_BUFFERS];
#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	bool uso; /* the device splits UDP blocks */
#endif
	struct k_mem_slab tx_slab;
	struct virtnet_tx_slot tx_slots[CONFIG_ETH_VIRTIO_NET_TX_BUFFERS];
	uint8_t rxb[CONFIG_ETH_VIRTIO_NET_RX_BUFFERS][VIRTIO_NET_BUFLEN];
	/* Control virtqueue command. The buffers must stay valid until the
	 * device used them, so there is one in-flight command, serialized by
	 * ctrl_lock and completed through ctrl_sem.
	 */
	struct k_mutex ctrl_lock;
	struct k_sem ctrl_sem;
	struct _virtio_net_ctrl_hdr ctrl_hdr;
#if defined(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)
	uint32_t ctrl_uni_entries;
	struct _virtio_net_ctrl_mac ctrl_multi;
#endif /* CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER */
	uint8_t ctrl_ack;
	uint8_t ctrl_onoff;
	/* VIRTIO_NET_F_CTRL_VQ and VIRTIO_NET_F_CTRL_RX were negotiated */
	bool has_ctrl_rx;
	/* VIRTIO_NET_F_CTRL_VQ and VIRTIO_NET_F_CTRL_MAC_ADDR were negotiated */
	bool has_mac_addr_set;
};

static enum ethernet_hw_caps virtnet_get_capabilities(const struct device *dev,
						     struct net_if *iface __unused)
{
	const struct virtnet_data *data = dev->data;
	enum ethernet_hw_caps caps = ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE |
				     ETHERNET_LINK_1000BASE | ETHERNET_LINK_2500BASE |
				     ETHERNET_LINK_5000BASE;

	if (data->has_ctrl_rx) {
		if (IS_ENABLED(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)) {
			caps |= ETHERNET_HW_FILTERING;
		}

		if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE)) {
			caps |= ETHERNET_PROMISC_MODE;
		}
	}

	return caps;
}

#if defined(CONFIG_ETH_VIRTIO_NET_USO)
static void virtnet_negotiate_uso(const struct device *vdev, struct virtnet_data *data)
{
	if (!virtio_read_device_feature_bit(vdev, VIRTIO_NET_F_CSUM) ||
	    !virtio_read_device_feature_bit(vdev, VIRTIO_NET_F_HOST_USO)) {
		return;
	}

	/* HOST_USO may only be accepted together with CSUM */
	if (virtio_write_driver_feature_bit(vdev, VIRTIO_NET_F_CSUM, true) != 0) {
		return;
	}

	data->uso = virtio_write_driver_feature_bit(vdev, VIRTIO_NET_F_HOST_USO, true) == 0;
}

static uint32_t virtnet_sum_be16(uint32_t sum, const uint8_t *bytes, size_t len)
{
	for (size_t i = 0U; i < len; i += sizeof(uint16_t)) {
		sum += sys_get_be16(&bytes[i]);
	}

	return sum;
}

/* Describe the block to the device. The device needs the sum of the pseudo
 * header in the checksum field of the packet, and completes it for every
 * segment.
 */
static int virtnet_fill_uso_hdr(struct net_pkt *pkt, struct _virtio_net_hdr *hdr)
{
	NET_PKT_DATA_ACCESS_DEFINE(udp_access, struct net_udp_hdr);
	bool overwrite = net_pkt_is_being_overwritten(pkt);
	size_t len = net_pkt_get_len(pkt);
	size_t l3 = sizeof(struct net_eth_hdr);
	uint8_t addrs[2U * sizeof(struct net_in6_addr)];
	struct net_udp_hdr *udp;
	size_t addrs_off;
	size_t addrs_len;
	uint16_t ptype;
	uint32_t sum;
	size_t l4;
	int ret = -EINVAL;

	/* Move around in the packet without appending to it */
	net_pkt_set_overwrite(pkt, true);

	net_pkt_cursor_init(pkt);
	if ((net_pkt_skip(pkt, sizeof(struct net_eth_hdr) - sizeof(uint16_t)) != 0) ||
	    (net_pkt_read_be16(pkt, &ptype) != 0)) {
		goto out;
	}

	if (ptype == NET_ETH_PTYPE_VLAN) {
		l3 = sizeof(struct net_eth_vlan_hdr);
	}

	l4 = l3 + net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt);
	if (l4 + sizeof(struct net_udp_hdr) >= len) {
		goto out;
	}

	if (net_pkt_family(pkt) == NET_AF_INET6) {
		addrs_off = l3 + offsetof(struct net_ipv6_hdr, src);
		addrs_len = 2U * sizeof(struct net_in6_addr);
	} else {
		addrs_off = l3 + offsetof(struct net_ipv4_hdr, src);
		addrs_len = 2U * sizeof(struct net_in_addr);
	}

	net_pkt_cursor_init(pkt);
	if ((net_pkt_skip(pkt, addrs_off) != 0) || (net_pkt_read(pkt, addrs, addrs_len) != 0)) {
		goto out;
	}

	sum = virtnet_sum_be16(NET_IPPROTO_UDP + (len - l4), addrs, addrs_len);
	while ((sum >> 16) != 0U) {
		sum = (sum & 0xffffU) + (sum >> 16);
	}

	net_pkt_cursor_init(pkt);
	if (net_pkt_skip(pkt, l4) != 0) {
		goto out;
	}

	udp = net_pkt_get_data(pkt, &udp_access);
	if (udp == NULL) {
		goto out;
	}

	sys_put_be16(sum, (uint8_t *)&udp->chksum);
	if (net_pkt_set_data(pkt, &udp_access) != 0) {
		goto out;
	}

	hdr->flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
	hdr->gso_type = VIRTIO_NET_HDR_GSO_UDP_L4;
	hdr->hdr_len = sys_cpu_to_le16(l4 + sizeof(struct net_udp_hdr));
	hdr->gso_size = sys_cpu_to_le16(net_pkt_gso_size(pkt));
	hdr->csum_start = sys_cpu_to_le16(l4);
	hdr->csum_offset = sys_cpu_to_le16(offsetof(struct net_udp_hdr, chksum));

	ret = 0;

out:
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, overwrite);

	return ret;
}
#endif /* CONFIG_ETH_VIRTIO_NET_USO */

static void virtnet_ctrl_cb(void *priv, uint32_t len)
{
	struct virtnet_data *data = priv;

	ARG_UNUSED(len);

	k_sem_give(&data->ctrl_sem);
}

#if defined(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)
static void virtnet_mcast_collect_cb(struct net_if *iface,
				     const struct net_eth_mcast_addr *addr,
				     void *user_data)
{
	struct _virtio_net_ctrl_mac *table = user_data;
	uint32_t entries = sys_le32_to_cpu(table->entries);

	ARG_UNUSED(iface);

	if (entries >= ARRAY_SIZE(table->macs)) {
		return;
	}

	memcpy(table->macs[entries], addr->addr.addr, NET_ETH_ADDR_LEN);
	table->entries = sys_cpu_to_le32(entries + 1);
}

/* Give the device the whole multicast MAC table with the addresses the
 * Ethernet L2 tracks for the interface. The unicast table is left empty,
 * the device receives its own MAC address and broadcasts anyway.
 */
static int virtnet_mac_table_set(const struct device *dev, struct net_if *iface)
{
	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	struct virtq *vq = &data->vqs[VIRTQ_CTRL];
	int ret;

	k_mutex_lock(&data->ctrl_lock, K_FOREVER);

	data->ctrl_hdr.class = VIRTIO_NET_CTRL_MAC;
	data->ctrl_hdr.cmd = VIRTIO_NET_CTRL_MAC_TABLE_SET;
	data->ctrl_uni_entries = sys_cpu_to_le32(0);
	data->ctrl_multi.entries = sys_cpu_to_le32(0);
	data->ctrl_ack = VIRTIO_NET_ERR;

	net_eth_mcast_addr_foreach(iface, virtnet_mcast_collect_cb, &data->ctrl_multi);

	struct virtq_buf bufs[] = {
		{.addr = &data->ctrl_hdr, .len = sizeof(data->ctrl_hdr)},
		{.addr = &data->ctrl_uni_entries, .len = sizeof(data->ctrl_uni_entries)},
		{.addr = &data->ctrl_multi,
		 .len = sizeof(data->ctrl_multi.entries) +
			sys_le32_to_cpu(data->ctrl_multi.entries) * NET_ETH_ADDR_LEN},
		{.addr = &data->ctrl_ack, .len = sizeof(data->ctrl_ack)},
	};

	/* Everything but the trailing ack byte is device-readable */
	ret = virtq_add_buffer_chain(vq, bufs, ARRAY_SIZE(bufs), ARRAY_SIZE(bufs) - 1,
				     virtnet_ctrl_cb, data, K_FOREVER);
	if (ret != 0) {
		LOG_ERR("could not send control command");
		k_mutex_unlock(&data->ctrl_lock);
		return ret;
	}

	virtio_notify_virtqueue(config->vdev, VIRTQ_CTRL);
	k_sem_take(&data->ctrl_sem, K_FOREVER);

	ret = data->ctrl_ack == VIRTIO_NET_OK ? 0 : -EIO;

	k_mutex_unlock(&data->ctrl_lock);

	return ret;
}
#endif /* CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER */

/* Set or clear one of the receive mode flags of the device */
static int virtnet_rx_mode_set(const struct device *dev, uint8_t cmd, bool on)
{
	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	struct virtq *vq = &data->vqs[VIRTQ_CTRL];
	int ret;

	k_mutex_lock(&data->ctrl_lock, K_FOREVER);

	data->ctrl_hdr.class = VIRTIO_NET_CTRL_RX;
	data->ctrl_hdr.cmd = cmd;
	data->ctrl_onoff = on ? 1 : 0;
	data->ctrl_ack = VIRTIO_NET_ERR;

	struct virtq_buf bufs[] = {
		{.addr = &data->ctrl_hdr, .len = sizeof(data->ctrl_hdr)},
		{.addr = &data->ctrl_onoff, .len = sizeof(data->ctrl_onoff)},
		{.addr = &data->ctrl_ack, .len = sizeof(data->ctrl_ack)},
	};

	/* Everything but the trailing ack byte is device-readable */
	ret = virtq_add_buffer_chain(vq, bufs, ARRAY_SIZE(bufs), ARRAY_SIZE(bufs) - 1,
				     virtnet_ctrl_cb, data, K_FOREVER);
	if (ret != 0) {
		LOG_ERR("could not send control command");
		k_mutex_unlock(&data->ctrl_lock);
		return ret;
	}

	virtio_notify_virtqueue(config->vdev, VIRTQ_CTRL);
	k_sem_take(&data->ctrl_sem, K_FOREVER);

	ret = data->ctrl_ack == VIRTIO_NET_OK ? 0 : -EIO;

	k_mutex_unlock(&data->ctrl_lock);

	return ret;
}

/* A device may start out in promiscuous mode, as QEMU's does, so that
 * drivers without the receive filter commands receive everything. Leave
 * that mode so the MAC table takes effect, or if the table is not kept up
 * to date, so all multicast is received instead.
 */
static int virtnet_rx_mode_init(const struct device *dev)
{
	int ret;

	if (!IS_ENABLED(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)) {
		ret = virtnet_rx_mode_set(dev, VIRTIO_NET_CTRL_RX_ALLMULTI, true);
		if (ret != 0) {
			return ret;
		}
	}

	return virtnet_rx_mode_set(dev, VIRTIO_NET_CTRL_RX_PROMISC, false);
}

/* Tell the device the MAC address the driver chose, so the device does not
 * pass through unicast traffic meant for other addresses
 */
static int virtnet_mac_addr_set(const struct device *dev)
{
	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	struct virtq *vq = &data->vqs[VIRTQ_CTRL];
	int ret;

	k_mutex_lock(&data->ctrl_lock, K_FOREVER);

	data->ctrl_hdr.class = VIRTIO_NET_CTRL_MAC;
	data->ctrl_hdr.cmd = VIRTIO_NET_CTRL_MAC_ADDR_SET;
	data->ctrl_ack = VIRTIO_NET_ERR;

	struct virtq_buf bufs[] = {
		{.addr = &data->ctrl_hdr, .len = sizeof(data->ctrl_hdr)},
		{.addr = data->mac, .len = sizeof(data->mac)},
		{.addr = &data->ctrl_ack, .len = sizeof(data->ctrl_ack)},
	};

	/* Everything but the trailing ack byte is device-readable */
	ret = virtq_add_buffer_chain(vq, bufs, ARRAY_SIZE(bufs), ARRAY_SIZE(bufs) - 1,
				     virtnet_ctrl_cb, data, K_FOREVER);
	if (ret != 0) {
		LOG_ERR("could not send control command");
		k_mutex_unlock(&data->ctrl_lock);
		return ret;
	}

	virtio_notify_virtqueue(config->vdev, VIRTQ_CTRL);
	k_sem_take(&data->ctrl_sem, K_FOREVER);

	ret = data->ctrl_ack == VIRTIO_NET_OK ? 0 : -EIO;

	k_mutex_unlock(&data->ctrl_lock);

	return ret;
}

static int virtnet_set_config(const struct device *dev, struct net_if *iface,
			      enum ethernet_config_type type,
			      const struct ethernet_config *net_config)
{
	struct virtnet_data *data = dev->data;

	switch (type) {
#if defined(CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER)
	case ETHERNET_CONFIG_TYPE_FILTER:
		struct net_eth_addr mac;

		if (!data->has_ctrl_rx) {
			return -ENOTSUP;
		}

		/* The device filters multicast destination addresses only */
		mac = net_config->filter.mac_address;
		if (net_config->filter.type != ETHERNET_FILTER_TYPE_DST_MAC_ADDRESS ||
		    !net_eth_is_addr_multicast(&mac)) {
			return -ENOTSUP;
		}

		/* The requested address is already part of the addresses the
		 * L2 tracks, so the whole table is simply programmed from
		 * them.
		 */
		return virtnet_mac_table_set(dev, iface);
#endif /* CONFIG_ETH_VIRTIO_NET_MULTICAST_FILTER */
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		if (!data->has_ctrl_rx) {
			return -ENOTSUP;
		}

		return virtnet_rx_mode_set(dev, VIRTIO_NET_CTRL_RX_PROMISC,
					   net_config->promisc_mode);
#endif /* CONFIG_NET_PROMISCUOUS_MODE */
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		/* Without the command the device would keep filtering with
		 * the old address
		 */
		if (!data->has_mac_addr_set) {
			return -ENOTSUP;
		}

		memcpy(data->mac, net_config->mac_address.addr, sizeof(data->mac));

		/* The caller updates the interface link address on success */
		return virtnet_mac_addr_set(dev);
	default:
		return -ENOTSUP;
	}
}

static void virtnet_tx_cb(void *priv, uint32_t len __unused)
{
	struct virtnet_tx_slot *slot = priv;
	struct virtnet_data *data = slot->data;

	net_pkt_unref(slot->pkt);
	k_mem_slab_free(&data->tx_slab, slot);
}

static int virtnet_send(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	struct virtq *vq = &data->vqs[VIRTQ_TX(1)];
	/* a chain longer than the virtqueue could never be added */
	uint16_t max_bufs = MIN(ARRAY_SIZE(data->tx_slots[0].bufs), vq->num);
	struct virtnet_tx_slot *slot;
	uint16_t nbufs = 1;
	int ret;

	ret = k_mem_slab_alloc(&data->tx_slab, (void **)&slot, VIRTNET_TX_AVAIL_WAIT);
	if (ret != 0) {
		LOG_DBG("no free transmit slot");
		return -ENOMEM;
	}

	(void)memset(&slot->hdr, 0, sizeof(slot->hdr));

#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
		ret = virtnet_fill_uso_hdr(pkt, &slot->hdr);
		if (ret < 0) {
			k_mem_slab_free(&data->tx_slab, slot);
			return ret;
		}
	}
#endif

	slot->data = data;
	slot->pkt = pkt;
	slot->bufs[0].addr = &slot->hdr;
	slot->bufs[0].len = sizeof(slot->hdr);

	NET_PKT_FRAG_FOR_EACH(pkt, frag) {
		if (frag->len == 0U) {
			continue;
		}

		if (nbufs == max_bufs) {
			LOG_ERR("packet has too many fragments");
			k_mem_slab_free(&data->tx_slab, slot);
			return -ENOMEM;
		}

		slot->bufs[nbufs].addr = frag->data;
		slot->bufs[nbufs].len = frag->len;
		nbufs++;
	}

	LOG_DBG("pkt len/bufs=%zu/%u", net_pkt_get_len(pkt), nbufs);

	/* The fragments stay with the device until it returns the chain */
	net_pkt_ref(pkt);

	ret = virtq_add_buffer_chain(vq, slot->bufs, nbufs, nbufs, virtnet_tx_cb, slot,
				     VIRTNET_TX_AVAIL_WAIT);
	if (ret != 0) {
		LOG_DBG("no free transmit descriptors");
		net_pkt_unref(pkt);
		k_mem_slab_free(&data->tx_slab, slot);
		return -ENOMEM;
	}

	virtio_notify_virtqueue(config->vdev, VIRTQ_TX(1));

	return 0;
}

void virtnet_rx_cb(void *priv, uint32_t len)
{
	const struct _rx_cb_data *p = priv;
	struct virtnet_data *data = p->data;
	uint16_t buf_no = p->buf_no;
	const struct virtnet_config *config = data->dev->config;
	struct virtq *vq = &data->vqs[VIRTQ_RX(1)];

	/*
	 * used_len is controlled by the device. Reject lengths that would
	 * underflow the header subtraction or read past rxb, but still requeue
	 * the buffer below so the RX queue keeps working.
	 */
	if (len <= sizeof(struct _virtio_net_hdr) || len > VIRTIO_NET_BUFLEN) {
		LOG_ERR("invalid RX used_len %u", len);
	} else {
		len -= sizeof(struct _virtio_net_hdr);
		struct net_pkt *pkt =
			net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_FOREVER);

		if (pkt == NULL) {
			LOG_ERR("received packet, but could not pass it to the operating system");
		} else if (net_pkt_write(pkt, &(data->rxb[buf_no][sizeof(struct _virtio_net_hdr)]),
					 len)) {
			LOG_ERR("could not copy entire received packet");
			net_pkt_unref(pkt);
		} else if (net_recv_data(data->iface, pkt)) {
			LOG_ERR("operating system failed to receive packet");
			net_pkt_unref(pkt);
		} else {
			/* Packet received correctly, no error */
		}
	}

	struct virtq_buf vqbuf[] = {{.addr = &(data->rxb[buf_no]), .len = VIRTIO_NET_BUFLEN}};

	virtq_add_buffer_chain(vq, vqbuf, 1, 0, virtnet_rx_cb, priv, K_FOREVER);
	virtio_notify_virtqueue(config->vdev, VIRTQ_RX(1));
}

static void virtnet_if_init(struct net_if *iface)
{
	ethernet_init(iface);
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct virtnet_data *data = dev->data;
	const struct virtnet_config *config = dev->config;

	data->iface = iface;
	net_if_set_link_addr(iface, data->mac, sizeof(data->virtio_devcfg->mac), NET_LINK_ETHERNET);

	/* Every fragment of a sent packet takes a descriptor of the chain,
	 * after the one of the header
	 */
	size_t tx_frags = MIN(ARRAY_SIZE(data->tx_slots[0].bufs), data->vqs[VIRTQ_TX(1)].num) - 1U;

	net_if_set_tx_sg_frags(iface, MIN(tx_frags, NET_IF_TX_SG_FRAGS_UNLIMITED - 1U));

#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	if (data->uso) {
		net_if_set_gso_limits(iface, BIT(NET_GSO_UDP_L4),
				      CONFIG_ETH_VIRTIO_NET_USO_MAX_SIZE,
				      VIRTIO_NET_USO_MAX_SEGMENTS);
	}
#endif

	struct virtq *vq = &data->vqs[VIRTQ_RX(1)];

	for (int i = 0; i < CONFIG_ETH_VIRTIO_NET_RX_BUFFERS; i++) {
		data->rx_cb_data[i].data = data;
		data->rx_cb_data[i].buf_no = i;

		struct virtq_buf vqbuf[] = {{.addr = &(data->rxb[i]), .len = VIRTIO_NET_BUFLEN}};

		virtq_add_buffer_chain(vq, vqbuf, 1, 0, virtnet_rx_cb, &(data->rx_cb_data[i]),
				       K_FOREVER);
		virtio_notify_virtqueue(config->vdev, VIRTQ_RX(1));
	}
	LOG_DBG("initialization finished");
}

static int virtnet_dev_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct virtnet_config *config = dev->config;
	struct virtnet_data *data = dev->data;
	bool has_devcfg_mac = false;
	bool has_own_mac;
	bool has_ctrl_vq = false;
	int ret;

	k_mutex_init(&data->ctrl_lock);
	k_sem_init(&data->ctrl_sem, 0, 1);

	ret = k_mem_slab_init(&data->tx_slab, data->tx_slots, sizeof(data->tx_slots[0]),
			      ARRAY_SIZE(data->tx_slots));
	if (ret != 0) {
		return ret;
	}

	data->virtio_devcfg = virtio_get_device_specific_config(config->vdev, NULL);
	if (data->virtio_devcfg == NULL) {
		LOG_ERR("could not get config struct");
	}

#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	virtnet_negotiate_uso(config->vdev, data);
#endif

	ret = net_eth_mac_load(&config->mcfg, data->mac);
	has_own_mac = ret == 0;

	/* Without an explicit devicetree MAC configuration, use the address
	 * the device provides in the config space
	 */
	if (ret == -ENODATA && virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_MAC)) {
		if (virtio_write_driver_feature_bit(config->vdev, VIRTIO_NET_F_MAC, true)) {
			LOG_WRN("could not enable device MAC address feature bit");
		} else {
			has_devcfg_mac = data->virtio_devcfg != NULL;
		}
	}

	/* The control virtqueue carries both the receive filter commands and
	 * the MAC address setting command
	 */
	if (virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_VQ) &&
	    (virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_RX) ||
	     virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_MAC_ADDR))) {
		if (virtio_write_driver_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_VQ, true)) {
			LOG_WRN("could not enable control virtqueue feature bit");
		} else {
			has_ctrl_vq = true;
		}
	}

	/* MAC address filtering and the receive modes need the receive filter
	 * commands
	 */
	if (has_ctrl_vq && virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_RX)) {
		if (virtio_write_driver_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_RX, true)) {
			LOG_WRN("could not enable receive filter feature bit");
		} else {
			data->has_ctrl_rx = true;
		}
	}

	/* Telling the device the driver's MAC address needs the MAC address
	 * setting command
	 */
	if (has_ctrl_vq &&
	    virtio_read_device_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_MAC_ADDR)) {
		if (virtio_write_driver_feature_bit(config->vdev, VIRTIO_NET_F_CTRL_MAC_ADDR,
						    true)) {
			LOG_WRN("could not enable MAC address setting feature bit");
		} else {
			data->has_mac_addr_set = true;
		}
	}

	if (virtio_commit_feature_bits(config->vdev)) {
		LOG_ERR("could not commit feature bits");
	}

	if (has_devcfg_mac) {
		memcpy(data->mac, data->virtio_devcfg->mac, sizeof(data->mac));
	}

	LOG_DBG("MAC address is %02x:%02x:%02x:%02x:%02x:%02x", data->mac[0], data->mac[1],
		data->mac[2], data->mac[3], data->mac[4], data->mac[5]);

	ret = virtio_init_virtqueues(config->vdev, data->vqs, has_ctrl_vq ? 3 : 2);
	if (ret != 0) {
		LOG_ERR("could not initialize virtqueues");
		return ret;
	}
	/* every receive buffer takes a descriptor, a frame takes up to
	 * VIRTNET_TX_CHAIN_LEN(NET_ETH_MAX_FRAME_SIZE) descriptors and a control
	 * command up to VIRTQ_CTRL_SIZE
	 */
	if ((data->vqs[VIRTQ_RX(1)].num < CONFIG_ETH_VIRTIO_NET_RX_BUFFERS) ||
	    (data->vqs[VIRTQ_TX(1)].num < VIRTNET_TX_CHAIN_LEN(NET_ETH_MAX_FRAME_SIZE)) ||
	    (has_ctrl_vq && (data->vqs[VIRTQ_CTRL].num < VIRTQ_CTRL_SIZE))) {
		LOG_ERR("virtqueues are too small");
		return -ENOTSUP;
	}
#if defined(CONFIG_ETH_VIRTIO_NET_USO)
	/* the device splits blocks, but cannot take the chain of the largest */
	if (data->uso && (data->vqs[VIRTQ_TX(1)].num < VIRTNET_TX_MAX_CHAIN_LEN)) {
		LOG_WRN("transmit virtqueue too small for UDP segmentation offload");
		data->uso = false;
	}
#endif
	virtio_finalize_init(config->vdev);

	if (data->has_ctrl_rx && virtnet_rx_mode_init(dev) != 0) {
		LOG_WRN("could not leave promiscuous mode");
	}

	/* The driver chose its own MAC address, tell the device about it */
	if (data->has_mac_addr_set && has_own_mac && virtnet_mac_addr_set(dev) != 0) {
		LOG_WRN("could not tell the device the MAC address");
	}

	return 0;
}

static DEVICE_API(ethernet, virtnet_api) = {
	.iface_api.init = virtnet_if_init,
	.get_capabilities = virtnet_get_capabilities,
	.set_config = virtnet_set_config,
	.send = virtnet_send,
};

#define VIRTIO_NET_DEFINE(inst)                                                                    \
	VIRTQ_STORAGE_DEFINE(virtnet_rxq_##inst, CONFIG_ETH_VIRTIO_NET_RX_BUFFERS);                \
	VIRTQ_STORAGE_DEFINE(virtnet_txq_##inst, VIRTNET_TXQ_SIZE);                                \
	VIRTQ_STORAGE_DEFINE(virtnet_ctrlq_##inst, VIRTQ_CTRL_SIZE);                               \
	static struct virtnet_data virtnet_data_##inst = {                                         \
		.dev = DEVICE_DT_INST_GET(inst),                                                   \
		.vqs = {                                                                           \
			[VIRTQ_RX(1)] = VIRTQ_INITIALIZER(virtnet_rxq_##inst,                      \
							  CONFIG_ETH_VIRTIO_NET_RX_BUFFERS),       \
			[VIRTQ_TX(1)] = VIRTQ_INITIALIZER(virtnet_txq_##inst, VIRTNET_TXQ_SIZE),   \
			[VIRTQ_CTRL] = VIRTQ_INITIALIZER(virtnet_ctrlq_##inst, VIRTQ_CTRL_SIZE),   \
		},                                                                                 \
	};                                                                                         \
	static const struct virtnet_config virtnet_config_##inst = {                               \
		.vdev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                       \
		.mcfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(inst),                                     \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(inst, virtnet_dev_init, NULL, &virtnet_data_##inst,          \
				      &virtnet_config_##inst, CONFIG_ETH_INIT_PRIORITY,            \
				      &virtnet_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(VIRTIO_NET_DEFINE);
