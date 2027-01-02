/*
 * SPDX-FileCopyrightText: Copyright 2025 - 2026 NXP
 * SPDX-FileCopyrightText: Copyright 2026 Linumiz
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/slist.h>
#include <zephyr/usb/class/usb_cdc.h>
#include <zephyr/usb/usbh.h>

#include "eth.h"
#include "usbh_ch9.h"
#include "usbh_class.h"
#include "usbh_desc.h"

LOG_MODULE_REGISTER(usbh_cdc_ecm, CONFIG_USBH_CDC_ECM_LOG_LEVEL);

#define CDC_ECM_MAX_SUPPORTED_LANGID_COUNT 8
#define CDC_ECM_MAC_ADDR_CHARS             (NET_ETH_ADDR_LEN * 2)
#define CDC_ECM_TX_TIMEOUT                 K_MSEC(10)

#define CDC_ECM_REQ_XFER_COUNT   1
#define CDC_ECM_NOTIF_XFER_COUNT 1
/* Each TX frame needs at most one ZLP transfer; reserve one ZLP per TX pipeline slot. */
#define CDC_ECM_ZLP_XFER_COUNT   CONFIG_USBH_CDC_ECM_TX_PIPELINE_DEPTH

#define CDC_ECM_DATA_XFER_COUNT                                                                    \
	(CONFIG_USBH_CDC_ECM_TX_PIPELINE_DEPTH + CONFIG_USBH_CDC_ECM_RX_PIPELINE_DEPTH)

#define CDC_ECM_UHC_XFER_COUNT                                                                     \
	((CDC_ECM_REQ_XFER_COUNT + CDC_ECM_NOTIF_XFER_COUNT + CDC_ECM_DATA_XFER_COUNT +            \
	  CDC_ECM_ZLP_XFER_COUNT) *                                                                \
	 CONFIG_USBH_CDC_ECM_INSTANCES_COUNT)
BUILD_ASSERT(CONFIG_UHC_XFER_COUNT >= CDC_ECM_UHC_XFER_COUNT,
	     "CONFIG_UHC_XFER_COUNT is too small for CDC-ECM. "
	     "Increase it to at least " STRINGIFY(CDC_ECM_UHC_XFER_COUNT) ".");

#define CDC_ECM_MAC_STRING_DESC_REQ_BUF_SIZE (CDC_ECM_MAC_ADDR_CHARS * sizeof(uint16_t) + 2)
#define CDC_ECM_LANGID_STRING_DESC_REQ_BUF_SIZE                                                    \
	(CDC_ECM_MAX_SUPPORTED_LANGID_COUNT * sizeof(uint16_t) + 2)
#define CDC_ECM_SET_ETHERNET_MULTICAST_FILTER_REQ_BUF_SIZE                                         \
	(NET_ETH_MCAST_FILTER_COUNT * NET_ETH_ADDR_LEN)
#define CDC_ECM_REQ_BUF_SIZE                                                                       \
	MAX(MAX(CDC_ECM_MAC_STRING_DESC_REQ_BUF_SIZE, CDC_ECM_LANGID_STRING_DESC_REQ_BUF_SIZE),    \
	    CDC_ECM_SET_ETHERNET_MULTICAST_FILTER_REQ_BUF_SIZE)

#define CDC_ECM_NETWORK_CONNECTION_NOTIF_BUF_SIZE sizeof(struct cdc_notification_packet)
#define CDC_ECM_NETWORK_SPEED_CHANGE_NOTIF_BUF_SIZE                                                \
	(sizeof(struct cdc_notification_packet) + sizeof(struct cdc_connection_speed_change))
#define CDC_ECM_NOTIF_BUF_SIZE                                                                     \
	MAX(CDC_ECM_NETWORK_CONNECTION_NOTIF_BUF_SIZE, CDC_ECM_NETWORK_SPEED_CHANGE_NOTIF_BUF_SIZE)

#define CDC_ECM_ZLP_BUF_SIZE   1
#define CDC_ECM_ZLP_POOL_COUNT CDC_ECM_ZLP_XFER_COUNT

#define CDC_ECM_REQ_BUF_COUNT   CDC_ECM_REQ_XFER_COUNT
/* Each notification transfer needs one packet buffer and one reassembly buffer at once. */
#define CDC_ECM_NOTIF_BUF_COUNT (2 * CDC_ECM_NOTIF_XFER_COUNT)

#define CDC_ECM_CTRL_POOL_COUNT (CDC_ECM_REQ_BUF_COUNT + CDC_ECM_NOTIF_BUF_COUNT)
#define CDC_ECM_CTRL_POOL_SIZE                                                                     \
	(Z_HEAP_MIN_SIZE_FOR(CDC_ECM_REQ_BUF_SIZE) * CDC_ECM_REQ_BUF_COUNT +                       \
	 Z_HEAP_MIN_SIZE_FOR(CDC_ECM_NOTIF_BUF_SIZE) * CDC_ECM_NOTIF_BUF_COUNT)

#define CDC_ECM_DATA_XFER_SLOT_UD_SIZE sizeof(struct cdc_ecm_xfer_slot)

#define CDC_ECM_DEVICE_FLAG_CONNECTED  BIT(0)
#define CDC_ECM_DEVICE_FLAG_FORWARDING BIT(1)
#define CDC_ECM_DEVICE_FLAG_ADMIN_UP   BIT(2)

struct cdc_ecm_comm_descriptors {
	const struct usb_if_descriptor *iface;
	const struct cdc_header_descriptor *cdc_header;
	const struct cdc_union_descriptor *cdc_union;
	const struct cdc_ecm_descriptor *cdc_ecm;
	const struct usb_ep_descriptor *ep_in;
};

struct cdc_ecm_data_descriptors {
	const struct usb_if_descriptor *iface;
	const struct usb_ep_descriptor *ep_in;
	const struct usb_ep_descriptor *ep_out;
};

struct cdc_ecm_descriptors {
	struct cdc_ecm_comm_descriptors comm;
	struct cdc_ecm_data_descriptors data;
};

/* Stored in RX/TX/ZLP net_buf user data to track an active transfer. */
struct cdc_ecm_xfer_slot {
	sys_dnode_t node;
	struct uhc_transfer *xfer;
	struct net_buf *link_buf;
};

struct cdc_ecm_host_data {
	struct k_mutex mutex;
	struct k_mutex xfer_mutex;
	atomic_t flags;
	atomic_t session;
	struct usb_device *udev;
	struct cdc_ecm_descriptors desc;
	struct net_if *iface;
	struct net_buf_pool *const ctrl_pool;
	struct net_buf_pool *const rx_pool;
	struct net_buf_pool *const tx_pool;
	struct net_buf_pool *const zlp_pool;
	uint16_t pkt_filter_bitmap;
	struct uhc_transfer *comm_in_xfer;
	struct net_buf *notif_buf;
	sys_dlist_t data_in_list;
	sys_dlist_t data_out_list;
	sys_slist_t rx_queue;
	struct k_work_q rx_work_q;
	struct k_work rx_work;
	k_thread_stack_t *const rx_stack;
};

struct cdc_ecm_mcast_filter_ctx {
	struct net_buf *buf;
	uint16_t count;
};

K_KERNEL_STACK_ARRAY_DEFINE(cdc_ecm_rx_worker_stacks, CONFIG_USBH_CDC_ECM_INSTANCES_COUNT,
			    CONFIG_NET_RX_STACK_SIZE);

static int interrupt_in_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);
static int bulk_in_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);
static int bulk_out_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);
static int bulk_out_zlp_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);

static bool desc_is_valid_comm_iface(const void *const desc)
{
	const struct usb_if_descriptor *if_desc;

	if (!usbh_desc_is_valid_interface(desc)) {
		return false;
	}

	if_desc = (const struct usb_if_descriptor *)desc;

	if (if_desc->bInterfaceClass != USB_BCC_CDC_CONTROL) {
		return false;
	}

	if (if_desc->bInterfaceSubClass != ECM_SUBCLASS) {
		return false;
	}

	if (if_desc->bInterfaceProtocol != 0x00) {
		return false;
	}

	if (if_desc->bNumEndpoints != 1) {
		return false;
	}

	return true;
}

static bool desc_is_valid_data_iface(const void *const desc)
{
	const struct usb_if_descriptor *if_desc;

	if (!usbh_desc_is_valid_interface(desc)) {
		return false;
	}

	if_desc = (const struct usb_if_descriptor *)desc;

	if (if_desc->bInterfaceClass != USB_BCC_CDC_DATA) {
		return false;
	}

	if (if_desc->bInterfaceSubClass != 0x00) {
		return false;
	}

	if (if_desc->bInterfaceProtocol != 0x00) {
		return false;
	}

	if (if_desc->bNumEndpoints != 2) {
		return false;
	}

	return true;
}

static bool desc_is_valid_cdc_header(const void *const desc)
{
	const struct cdc_header_descriptor *const cdc_header_desc = desc;

	if (!usbh_desc_is_valid(desc, sizeof(struct cdc_header_descriptor),
				USB_DESC_CS_INTERFACE)) {
		return false;
	}

	return cdc_header_desc->bDescriptorSubtype == HEADER_FUNC_DESC;
}

static bool desc_is_valid_cdc_union(const void *const desc)
{
	const struct cdc_union_descriptor *const cdc_union_desc = desc;

	if (!usbh_desc_is_valid(desc, sizeof(struct cdc_union_descriptor), USB_DESC_CS_INTERFACE)) {
		return false;
	}

	return cdc_union_desc->bDescriptorSubtype == UNION_FUNC_DESC;
}

static bool desc_is_valid_cdc_ecm_func(const void *const desc)
{
	const struct cdc_ecm_descriptor *const cdc_ecm_desc = desc;

	if (!usbh_desc_is_valid(desc, sizeof(struct cdc_ecm_descriptor), USB_DESC_CS_INTERFACE)) {
		return false;
	}

	return cdc_ecm_desc->bDescriptorSubtype == ETHERNET_FUNC_DESC;
}

static bool comm_desc_is_valid(const struct cdc_ecm_comm_descriptors *const comm_desc)
{
	if (comm_desc->iface == NULL) {
		LOG_ERR("Failed to get CDC communication interface descriptor");
		return false;
	}

	if (comm_desc->cdc_header == NULL) {
		LOG_ERR("Failed to get CDC Header Functional Descriptor");
		return false;
	}

	if (comm_desc->cdc_union == NULL) {
		LOG_ERR("Failed to get CDC Union Functional Descriptor");
		return false;
	}

	if (comm_desc->cdc_ecm == NULL) {
		LOG_ERR("Failed to get CDC Ethernet Networking Functional Descriptor");
		return false;
	}

	if (comm_desc->ep_in == NULL) {
		LOG_ERR("Failed to get CDC communication endpoint descriptor");
		return false;
	}

	if ((comm_desc->ep_in->wMaxPacketSize & 0x7FF) == 0) {
		LOG_ERR("CDC communication IN endpoint has invalid wMaxPacketSize");
		return false;
	}

	if (comm_desc->ep_in->bInterval == 0) {
		LOG_ERR("CDC communication IN endpoint has invalid bInterval");
		return false;
	}

	if (comm_desc->cdc_union->bFunctionLength != 5) {
		LOG_ERR("Not supported CDC Union Functional Descriptor length %u (only 1 "
			"subordinate interface supported)",
			comm_desc->cdc_union->bFunctionLength);
		return false;
	}

	if (comm_desc->cdc_union->bControlInterface != comm_desc->iface->bInterfaceNumber) {
		LOG_ERR("CDC Union Functional Descriptor bControlInterface does not match "
			"communication interface number");
		return false;
	}

	if (comm_desc->cdc_ecm->iMACAddress == 0) {
		LOG_ERR("CDC Ethernet Networking Functional Descriptor does not contain valid MAC "
			"address (iMACAddress can not be 0)");
		return false;
	}

	if (sys_le16_to_cpu(comm_desc->cdc_ecm->wMaxSegmentSize) == 0) {
		LOG_ERR("CDC Ethernet Networking Functional Descriptor has invalid "
			"wMaxSegmentSize");
		return false;
	}

	return true;
}

static bool data_desc_is_valid(const struct cdc_ecm_data_descriptors *const data_desc)
{
	if (data_desc->iface == NULL) {
		LOG_ERR("Failed to get CDC data interface descriptor");
		return false;
	}

	if (data_desc->ep_in == NULL || data_desc->ep_out == NULL) {
		LOG_ERR("Failed to get CDC data endpoint descriptor");
		return false;
	}

	/*
	 * parse_configuration_descriptor() converts endpoint descriptors' wMaxPacketSize to
	 * host byte order in place, so no byte swapping is needed here.
	 */

	if ((data_desc->ep_in->wMaxPacketSize & 0x7FF) == 0) {
		LOG_ERR("CDC data IN endpoint has invalid wMaxPacketSize");
		return false;
	}

	if ((data_desc->ep_out->wMaxPacketSize & 0x7FF) == 0) {
		LOG_ERR("CDC data OUT endpoint has invalid wMaxPacketSize");
		return false;
	}

	return true;
}

static void parse_comm_if_desc(struct cdc_ecm_comm_descriptors *const comm_desc,
			       const struct usb_desc_header *const desc)
{
	const struct usb_if_descriptor *const if_desc = (const struct usb_if_descriptor *)desc;

	if (!desc_is_valid_comm_iface(desc)) {
		return;
	}

	if (comm_desc->iface == NULL) {
		comm_desc->iface = if_desc;
		comm_desc->cdc_header = NULL;
		comm_desc->cdc_union = NULL;
		comm_desc->cdc_ecm = NULL;
		comm_desc->ep_in = NULL;
	}
}

static void parse_comm_cs_if_desc(struct cdc_ecm_comm_descriptors *const comm_desc,
				  const struct usb_desc_header *const desc)
{
	const struct usb_cs_desc_header *const cs_desc = (const struct usb_cs_desc_header *)desc;

	if (comm_desc->iface == NULL) {
		return;
	}

	if (desc_is_valid_cdc_header(desc)) {
		comm_desc->cdc_header = (const struct cdc_header_descriptor *)desc;
		return;
	}

	if (comm_desc->cdc_header == NULL) {
		LOG_DBG("Ignoring class-specific descriptor 0x%02x before the CDC header",
			cs_desc->bDescriptorSubtype);
		return;
	}

	if (desc_is_valid_cdc_union(desc)) {
		comm_desc->cdc_union = (const struct cdc_union_descriptor *)desc;
	} else if (desc_is_valid_cdc_ecm_func(desc)) {
		comm_desc->cdc_ecm = (const struct cdc_ecm_descriptor *)desc;
	} else {
		LOG_DBG("Unknown CDC class-specific Interface descriptor subtype (0x%02x)",
			cs_desc->bDescriptorSubtype);
	}
}

static void parse_comm_ep_desc(struct cdc_ecm_comm_descriptors *const comm_desc,
			       const struct usb_desc_header *const desc)
{
	const struct usb_ep_descriptor *ep_desc;

	if (comm_desc->iface == NULL) {
		return;
	}

	if (usbh_desc_is_valid_endpoint(desc)) {
		ep_desc = (const struct usb_ep_descriptor *)desc;
		if (USB_EP_GET_IDX(ep_desc->bEndpointAddress) == 0 ||
		    (ep_desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) != USB_EP_TYPE_INTERRUPT) {
			return;
		}

		if (USB_EP_DIR_IS_IN(ep_desc->bEndpointAddress)) {
			comm_desc->ep_in = (const struct usb_ep_descriptor *)desc;
		}
	}
}

static int parse_comm_descriptors(struct cdc_ecm_host_data *const host_data, const uint8_t iface)
{
	struct cdc_ecm_comm_descriptors comm_desc = {0};
	const struct usb_if_descriptor *if_desc = NULL;
	const struct usb_desc_header *desc;

	desc = usbh_desc_get_iface(host_data->udev, iface);
	if (desc == NULL) {
		return -EINVAL;
	}

	for (; desc != NULL; desc = usbh_desc_get_next(desc)) {
		switch (desc->bDescriptorType) {
		case USB_DESC_INTERFACE:
			if_desc = (const struct usb_if_descriptor *)desc;
			if (if_desc->bInterfaceNumber != iface) {
				goto parse_done;
			}

			parse_comm_if_desc(&comm_desc, desc);
			break;

		case USB_DESC_CS_INTERFACE:
			if (comm_desc.iface == if_desc) {
				parse_comm_cs_if_desc(&comm_desc, desc);
			}
			break;

		case USB_DESC_ENDPOINT:
			if (comm_desc.iface == if_desc) {
				parse_comm_ep_desc(&comm_desc, desc);
			}
			break;

		default:
			break;
		}
	}

parse_done:
	host_data->desc.comm = comm_desc;

	return 0;
}

static void parse_data_if_desc(struct cdc_ecm_data_descriptors *const data_desc,
			       const struct usb_desc_header *const desc)
{
	const struct usb_if_descriptor *const if_desc = (const struct usb_if_descriptor *)desc;

	if (!desc_is_valid_data_iface(desc)) {
		return;
	}

	if (data_desc->iface == NULL ||
	    if_desc->bAlternateSetting > data_desc->iface->bAlternateSetting) {
		data_desc->iface = if_desc;
		data_desc->ep_in = NULL;
		data_desc->ep_out = NULL;
	}
}

static void parse_data_ep_desc(struct cdc_ecm_data_descriptors *const data_desc,
			       const struct usb_desc_header *const desc)
{
	const struct usb_ep_descriptor *ep_desc;

	if (data_desc->iface == NULL) {
		return;
	}

	if (usbh_desc_is_valid_endpoint(desc)) {
		ep_desc = (const struct usb_ep_descriptor *)desc;
		if (USB_EP_GET_IDX(ep_desc->bEndpointAddress) == 0 ||
		    (ep_desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) != USB_EP_TYPE_BULK) {
			return;
		}

		if (USB_EP_DIR_IS_IN(ep_desc->bEndpointAddress)) {
			data_desc->ep_in = ep_desc;
		} else {
			data_desc->ep_out = ep_desc;
		}
	}
}

static int parse_data_descriptors(struct cdc_ecm_host_data *const host_data, const uint8_t iface)
{
	struct cdc_ecm_data_descriptors data_desc = {0};
	const struct usb_if_descriptor *if_desc = NULL;
	const struct usb_desc_header *desc;

	desc = usbh_desc_get_iface(host_data->udev, iface);
	if (desc == NULL) {
		return -EINVAL;
	}

	for (; desc != NULL; desc = usbh_desc_get_next(desc)) {
		switch (desc->bDescriptorType) {
		case USB_DESC_INTERFACE:
			if_desc = (const struct usb_if_descriptor *)desc;
			if (if_desc->bInterfaceNumber != iface) {
				goto parse_done;
			}

			parse_data_if_desc(&data_desc, desc);
			break;

		case USB_DESC_ENDPOINT:
			if (data_desc.iface == if_desc) {
				parse_data_ep_desc(&data_desc, desc);
			}
			break;

		default:
			break;
		}
	}

parse_done:
	host_data->desc.data = data_desc;

	return 0;
}

static int parse_descriptors(struct cdc_ecm_host_data *const host_data, const uint8_t iface)
{
	const struct cdc_union_descriptor *cdc_union_desc;
	int ret;

	ret = parse_comm_descriptors(host_data, iface);
	if (ret != 0) {
		LOG_ERR("Failed to parse CDC communication interface %u descriptor", iface);
		return ret;
	}

	if (!comm_desc_is_valid(&host_data->desc.comm)) {
		return -EBADMSG;
	}

	cdc_union_desc = host_data->desc.comm.cdc_union;

	ret = parse_data_descriptors(host_data, cdc_union_desc->bSubordinateInterface0);
	if (ret != 0) {
		LOG_ERR("Failed to parse CDC data interface %u descriptor",
			cdc_union_desc->bSubordinateInterface0);
		return ret;
	}

	if (!data_desc_is_valid(&host_data->desc.data)) {
		return -EBADMSG;
	}

	return 0;
}

static int parse_mac_address_string(const struct net_buf *const desc_buf,
				    struct net_eth_addr *const eth_mac)
{
	const struct usb_desc_header *desc_header;
	char mac_str[CDC_ECM_MAC_ADDR_CHARS + 1];
	size_t mac_len;
	int ret;

	if (desc_buf->len < sizeof(*desc_header)) {
		LOG_DBG("Failed to read MAC address string descriptor header");
		return -EINVAL;
	}

	desc_header = (const struct usb_desc_header *)desc_buf->data;
	if (desc_header->bLength != CDC_ECM_MAC_STRING_DESC_REQ_BUF_SIZE) {
		LOG_DBG("Invalid MAC address string descriptor length (%u)", desc_header->bLength);
		return -EINVAL;
	}

	ret = usbh_desc_str_to_ascii(desc_buf, mac_str, ARRAY_SIZE(mac_str));
	if (ret != 0) {
		LOG_DBG("Failed to convert MAC address to ASCII encoded string");
		return ret;
	}

	mac_len = strlen(mac_str);
	if (mac_len != CDC_ECM_MAC_ADDR_CHARS) {
		LOG_DBG("Invalid MAC address string length (%zu)", mac_len);
		return -EINVAL;
	}

	if (hex2bin(mac_str, mac_len, eth_mac->addr, NET_ETH_ADDR_LEN) != NET_ETH_ADDR_LEN) {
		LOG_DBG("Failed to parse MAC address string (%s)", mac_str);
		return -EINVAL;
	}

	if (!net_eth_is_addr_valid(eth_mac)) {
		LOG_DBG("Invalid MAC address (%s)", mac_str);
		return -EINVAL;
	}

	LOG_DBG("Parse MAC address success");
	return 0;
}

static int get_valid_mac_address(const struct cdc_ecm_host_data *const host_data,
				 const uint16_t lang_id, struct net_eth_addr *const eth_mac)
{
	struct net_buf *buf;
	int ret;

	buf = net_buf_alloc_len(host_data->ctrl_pool, CDC_ECM_MAC_STRING_DESC_REQ_BUF_SIZE,
				K_NO_WAIT);
	if (buf == NULL) {
		return -ENOMEM;
	}

	ret = usbh_req_desc_str(host_data->udev, host_data->desc.comm.cdc_ecm->iMACAddress, lang_id,
				buf);
	if (ret == 0) {
		ret = parse_mac_address_string(buf, eth_mac);
	}

	net_buf_unref(buf);

	return ret;
}

static int get_supported_lang_ids(const struct cdc_ecm_host_data *const host_data,
				  uint16_t *const lang_ids, const uint8_t lang_ids_len)
{
	struct net_buf *buf;
	int ret;

	buf = net_buf_alloc_len(host_data->ctrl_pool, CDC_ECM_LANGID_STRING_DESC_REQ_BUF_SIZE,
				K_NO_WAIT);
	if (buf == NULL) {
		return -ENOMEM;
	}

	ret = usbh_req_desc_str(host_data->udev, 0, 0, buf);
	if (ret == 0) {
		ret = usbh_desc_get_lang_ids(buf, lang_ids, lang_ids_len);
	}

	net_buf_unref(buf);

	return ret;
}

static int get_mac_address(const struct cdc_ecm_host_data *const host_data,
			   struct net_eth_addr *const eth_mac)
{
	uint16_t lang_ids[CDC_ECM_MAX_SUPPORTED_LANGID_COUNT];
	int count;
	int ret;

	count = get_supported_lang_ids(host_data, lang_ids, ARRAY_SIZE(lang_ids));
	if (count < 0) {
		LOG_ERR("Failed to get the supported LANGIDs: %d", count);
		return count;
	}

	ret = -ENOENT;
	for (int i = 0; i < count; i++) {
		ret = get_valid_mac_address(host_data, lang_ids[i], eth_mac);
		if (ret == 0) {
			return 0;
		}
	}

	LOG_ERR("Not found available MAC address");
	return ret;
}

static int set_packet_filter(struct cdc_ecm_host_data *const host_data, const uint16_t bitmap,
			     const bool enable)
{
	uint16_t current_bitmap;
	uint16_t updated_bitmap;
	int ret;

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED)) {
		return -ENODEV;
	}

	if (host_data->udev == NULL) {
		return -ENODEV;
	}

	current_bitmap = host_data->pkt_filter_bitmap;
	if (enable) {
		updated_bitmap = current_bitmap | bitmap;
	} else {
		updated_bitmap = current_bitmap & ~bitmap;
	}

	if (updated_bitmap == current_bitmap) {
		LOG_DBG("Packet filter unchanged (0x%04x)", current_bitmap);
		return 0;
	}

	ret = usbh_req_setup(host_data->udev,
			     (USB_REQTYPE_DIR_TO_DEVICE << 7) | (USB_REQTYPE_TYPE_CLASS << 5) |
				     USB_REQTYPE_RECIPIENT_INTERFACE,
			     SET_ETHERNET_PACKET_FILTER, updated_bitmap,
			     host_data->desc.comm.iface->bInterfaceNumber, 0, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to set Ethernet Packet Filter (0x%04x -> 0x%04x): %d",
			current_bitmap, updated_bitmap, ret);
		return ret;
	}

	host_data->pkt_filter_bitmap = updated_bitmap;

	LOG_DBG("Packet filter updated: 0x%04x -> 0x%04x", current_bitmap, updated_bitmap);
	return 0;
}

static void collect_mcast_addr(struct net_if *iface, const struct net_eth_mcast_addr *addr,
			       void *user_data)
{
	struct cdc_ecm_mcast_filter_ctx *const ctx = user_data;

	ARG_UNUSED(iface);

	if (ctx->buf != NULL) {
		net_buf_add_mem(ctx->buf, addr->addr.addr, NET_ETH_ADDR_LEN);
	}

	ctx->count++;
}

static int set_multicast_filters(struct cdc_ecm_host_data *const host_data)
{
	struct cdc_ecm_mcast_filter_ctx ctx = {
		.buf = NULL,
		.count = 0,
	};
	struct usb_device *udev;
	uint16_t supported_filters;
	bool update_mcast_filter;
	int ret = 0;

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED)) {
		return -ENODEV;
	}

	udev = host_data->udev;
	if (udev == NULL) {
		return -ENODEV;
	}

	if (!IS_ENABLED(NET_ETH_MCAST_FILTER_SUPPORTED)) {
		return set_packet_filter(host_data, PACKET_TYPE_ALL_MULTICAST, true);
	}

	supported_filters =
		sys_le16_to_cpu(host_data->desc.comm.cdc_ecm->wNumberMCFilters) & 0x7FFF;
	if (supported_filters > 0) {
		ctx.buf = net_buf_alloc_len(host_data->ctrl_pool,
					    CDC_ECM_SET_ETHERNET_MULTICAST_FILTER_REQ_BUF_SIZE,
					    K_NO_WAIT);
		if (ctx.buf == NULL) {
			return -ENOMEM;
		}
	}

	net_eth_mcast_addr_foreach(host_data->iface, collect_mcast_addr, &ctx);

	update_mcast_filter = supported_filters > 0 && ctx.count <= supported_filters;
	if (update_mcast_filter) {
		/* Write the list first so a failed write leaves the packet filter unchanged. */
		ret = usbh_req_setup(udev,
				     (USB_REQTYPE_DIR_TO_DEVICE << 7) |
					     (USB_REQTYPE_TYPE_CLASS << 5) |
					     USB_REQTYPE_RECIPIENT_INTERFACE,
				     SET_ETHERNET_MULTICAST_FILTERS, ctx.count,
				     host_data->desc.comm.iface->bInterfaceNumber,
				     ctx.count * NET_ETH_ADDR_LEN, ctx.count > 0 ? ctx.buf : NULL);
		if (ret != 0) {
			LOG_ERR("Failed to set multicast filters (count=%u): %d", ctx.count, ret);
			goto done;
		}

		LOG_DBG("Multicast filters updated (count=%u)", ctx.count);
	}

	/* Update the selected mode bit first, then clear the other bit. */
	ret = set_packet_filter(
		host_data, update_mcast_filter ? PACKET_TYPE_MULTICAST : PACKET_TYPE_ALL_MULTICAST,
		ctx.count > 0);
	if (ret != 0) {
		goto done;
	}

	ret = set_packet_filter(
		host_data, update_mcast_filter ? PACKET_TYPE_ALL_MULTICAST : PACKET_TYPE_MULTICAST,
		false);

done:
	if (ctx.buf != NULL) {
		net_buf_unref(ctx.buf);
	}

	return ret;
}

static void free_xfer(struct uhc_transfer *const xfer)
{
	if (xfer->buf != NULL) {
		net_buf_unref(xfer->buf);
		xfer->buf = NULL;
	}

	uhc_xfer_unref(xfer);
}

static struct cdc_ecm_xfer_slot *get_xfer_slot(const struct net_buf *const buf)
{
	return (struct cdc_ecm_xfer_slot *)net_buf_user_data(buf);
}

/* Caller holds xfer_mutex; false means a cancellation already untracked the transfer. */
static bool untrack_xfer_slot(struct uhc_transfer *const xfer)
{
	struct cdc_ecm_xfer_slot *const slot = get_xfer_slot(xfer->buf);

	if (slot->xfer != xfer) {
		return false;
	}

	slot->xfer = NULL;
	sys_dlist_remove(&slot->node);

	return true;
}

/* Caller holds xfer_mutex; untrack slots before dequeue so late completions free themselves. */
static void cancel_xfer_list(struct cdc_ecm_host_data *const host_data, sys_dlist_t *const list,
			     const char *const name)
{
	struct cdc_ecm_xfer_slot *slot;
	struct cdc_ecm_xfer_slot *next;
	struct uhc_transfer *xfer;
	int err;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(list, slot, next, node) {
		xfer = slot->xfer;
		slot->xfer = NULL;

		if (xfer != NULL) {
			err = usbh_xfer_dequeue(host_data->udev, xfer);
			if (err != 0) {
				LOG_WRN("Failed to cancel %s transfer: %d", name, err);
			}
		}

		sys_dlist_remove(&slot->node);
	}

	sys_dlist_init(list);
}

/* Caller holds xfer_mutex while publishing comm_in_xfer and enqueueing the transfer. */
static int arm_interrupt_in_xfer(struct cdc_ecm_host_data *const host_data,
				 struct uhc_transfer *const xfer)
{
	int ret;

	host_data->notif_buf =
		net_buf_alloc_len(host_data->ctrl_pool, CDC_ECM_NOTIF_BUF_SIZE, K_NO_WAIT);
	if (host_data->notif_buf == NULL) {
		LOG_ERR("Failed to allocate notification reassembly buffer");
		return -ENOMEM;
	}

	/*
	 * Publish comm_in_xfer before enqueueing: the controller may complete the transfer and
	 * queue the completion event before usbh_xfer_enqueue() returns; the callback runs on
	 * usbh_thread and checks comm_in_xfer under xfer_mutex before using notif_buf above.
	 */

	host_data->comm_in_xfer = xfer;

	ret = usbh_xfer_enqueue(host_data->udev, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to start interrupt IN transfer: %d", ret);
		host_data->comm_in_xfer = NULL;
		net_buf_unref(host_data->notif_buf);
		host_data->notif_buf = NULL;
	}

	return ret;
}

static int start_interrupt_in_xfer(struct cdc_ecm_host_data *const host_data)
{
	struct uhc_transfer *xfer;
	struct net_buf *buf = NULL;
	int ret;

	xfer = usbh_xfer_alloc(host_data->udev, host_data->desc.comm.ep_in->bEndpointAddress,
			       interrupt_in_req_cb, host_data);
	if (xfer == NULL) {
		LOG_ERR("Failed to allocate interrupt IN transfer");
		return -ENOMEM;
	}

	/*
	 * Read at most one endpoint packet per completion, capped at CDC_ECM_NOTIF_BUF_SIZE
	 * (the largest supported notification); reassemble_notification() handles notifications
	 * split across completions.
	 */

	buf = net_buf_alloc_len(
		host_data->ctrl_pool,
		MIN(host_data->desc.comm.ep_in->wMaxPacketSize & 0x7FF, CDC_ECM_NOTIF_BUF_SIZE),
		K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate buffer for interrupt IN transfer");
		ret = -ENOMEM;
		goto error;
	}

	ret = usbh_xfer_buf_add(host_data->udev, xfer, buf);
	if (ret != 0) {
		LOG_ERR("Failed to add buffer to interrupt IN transfer: %d", ret);
		goto error;
	}

	/* Ownership moves to xfer; clear buf so the error path does not unref it twice. */
	buf = NULL;

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	ret = arm_interrupt_in_xfer(host_data, xfer);

	k_mutex_unlock(&host_data->xfer_mutex);

	if (ret != 0) {
		goto error;
	}

	return 0;

error:
	if (buf != NULL) {
		net_buf_unref(buf);
	}

	free_xfer(xfer);

	return ret;
}

/* Caller clears CDC_ECM_DEVICE_FLAG_FORWARDING; xfer_mutex serializes notif_buf teardown. */
static void stop_interrupt_in_xfer(struct cdc_ecm_host_data *const host_data)
{
	struct uhc_transfer *xfer;
	int err;

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	xfer = host_data->comm_in_xfer;
	if (xfer != NULL) {
		host_data->comm_in_xfer = NULL;

		err = usbh_xfer_dequeue(host_data->udev, xfer);
		if (err != 0) {
			LOG_WRN("Failed to cancel interrupt IN transfer: %d", err);
		}
	}

	if (host_data->notif_buf != NULL) {
		net_buf_unref(host_data->notif_buf);
		host_data->notif_buf = NULL;
	}

	k_mutex_unlock(&host_data->xfer_mutex);
}

/* Caller holds xfer_mutex so notif_buf cannot be freed while logs yield in this function. */
static void parse_notification(struct cdc_ecm_host_data *const host_data, struct net_buf *const buf)
{
	const struct cdc_notification_packet *notif;
	const struct cdc_connection_speed_change *speed_change;
	uint16_t wValue;
	uint16_t wLength;
	size_t expected_len;

	notif = (const struct cdc_notification_packet *)buf->data;
	if (buf->len < sizeof(*notif)) {
		return;
	}

	wValue = sys_le16_to_cpu(notif->wValue);
	wLength = sys_le16_to_cpu(notif->wLength);
	expected_len = sizeof(*notif) + wLength;
	if (expected_len > buf->size) {
		LOG_WRN("CDC notification length %zu exceeds buffer size %u", expected_len,
			buf->size);
		net_buf_reset(buf);
		return;
	}

	switch (notif->bNotificationCode) {
	case USB_CDC_NETWORK_CONNECTION:
		if (wLength != 0) {
			LOG_WRN("Wrong CDC Network Connection message");
			net_buf_reset(buf);
			return;
		}

		switch (wValue) {
		case USB_CDC_NETWORK_CONNECTION_CONNECTED:
			net_eth_carrier_on(host_data->iface);
			break;
		case USB_CDC_NETWORK_CONNECTION_DISCONNECT:
			net_eth_carrier_off(host_data->iface);
			break;
		default:
			LOG_WRN("Unknown CDC Network Connection value 0x%04x", wValue);
			break;
		}
		break;

	case USB_CDC_CONNECTION_SPEED_CHANGE:
		if (wLength != sizeof(struct cdc_connection_speed_change)) {
			LOG_WRN("Wrong CDC Connection Speed Change message");
			net_buf_reset(buf);
			return;
		}

		if (buf->len < expected_len) {
			return;
		}

		speed_change = (const struct cdc_connection_speed_change *)(notif + 1);
		LOG_DBG("Link speed changed: downlink %u bit/s, uplink %u bit/s",
			sys_le32_to_cpu(speed_change->DLBitRate),
			sys_le32_to_cpu(speed_change->ULBitRate));
		break;

	default:
		if (buf->len < expected_len) {
			return;
		}

		LOG_WRN("Unknown CDC notification code 0x%02x", notif->bNotificationCode);
		break;
	}

	if (buf->len > expected_len) {
		LOG_WRN("Ignoring %zu trailing bytes in CDC notification", buf->len - expected_len);
	}

	net_buf_reset(buf);
}

/* Reassembles notification fragments across completions; see start_interrupt_in_xfer(). */
static bool reassemble_notification(struct net_buf *const notif_buf,
				    const struct net_buf *const buf)
{
	if (buf->len == 0) {
		if (notif_buf->len != 0) {
			LOG_WRN("Dropped incomplete CDC notification on zero-length packet");
			net_buf_reset(notif_buf);
		}
		return false;
	}

	if (buf->len > net_buf_tailroom(notif_buf)) {
		LOG_WRN("Dropped CDC notification exceeding reassembly buffer by %zu bytes",
			buf->len - net_buf_tailroom(notif_buf));
		net_buf_reset(notif_buf);
		return false;
	}

	net_buf_add_mem(notif_buf, buf->data, buf->len);

	return true;
}

/* Caller holds xfer_mutex while parsing notifications and re-enqueueing xfer. */
static int rearm_interrupt_in_xfer(struct cdc_ecm_host_data *const host_data,
				   struct uhc_transfer *const xfer)
{
	struct net_buf *const buf = xfer->buf;
	int ret;

	if (xfer->err == 0) {
		if (reassemble_notification(host_data->notif_buf, buf)) {
			parse_notification(host_data, host_data->notif_buf);

			if (host_data->notif_buf->len != 0 && buf->len < buf->size) {
				LOG_WRN("Dropped incomplete CDC notification in short packet");
				net_buf_reset(host_data->notif_buf);
			}
		}
	} else {
		LOG_WRN("Interrupt IN transfer failed: %d", xfer->err);
		net_buf_reset(host_data->notif_buf);
	}

	net_buf_reset(buf);

	ret = usbh_xfer_enqueue(host_data->udev, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to continue interrupt IN transfer: %d", ret);
	}

	return ret;
}

static int interrupt_in_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct cdc_ecm_host_data *const host_data = xfer->priv;
	int ret = 0;

	ARG_UNUSED(udev);

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	if (host_data->comm_in_xfer != xfer) {
		free_xfer(xfer);
		goto unlock;
	}

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		goto release;
	}

	if (xfer->err == -ECONNRESET) {
		LOG_DBG("The interrupt IN transfer is cancelled");
		goto release;
	}

	/*
	 * Resubmitting to a halted endpoint would spin, and usbh_req_clear_sfs_halt() cannot be
	 * called from this callback because its synchronous completion is delivered by the same
	 * event thread. Keep notifications stopped until disable_function() and
	 * enable_function() run again, and lower carrier because the link state can no longer
	 * be updated from the notification channel.
	 */

	if (xfer->err == -EPIPE) {
		LOG_WRN("Interrupt IN endpoint halted, notifications stopped");
		goto stop_notifications;
	}

	ret = rearm_interrupt_in_xfer(host_data, xfer);
	if (ret != 0) {
		goto stop_notifications;
	}

	goto unlock;

stop_notifications:
	/* The notification channel is dead, so the carrier can no longer be updated. */
	net_eth_carrier_off(host_data->iface);

release:
	host_data->comm_in_xfer = NULL;
	free_xfer(xfer);

unlock:
	k_mutex_unlock(&host_data->xfer_mutex);

	return ret;
}

/* Caller holds xfer_mutex; false leaves buf to caller on empty, oversize, or work submit error. */
static bool rx_queue_push(struct cdc_ecm_host_data *const host_data, struct net_buf *const buf)
{
	uint16_t max_segment_size;
	int ret;

	/* Zero-length bulk IN packets carry no Ethernet frame. */
	if (buf->len == 0) {
		return false;
	}

	max_segment_size = sys_le16_to_cpu(host_data->desc.comm.cdc_ecm->wMaxSegmentSize);
	if (buf->len > max_segment_size) {
		LOG_WRN("Dropped received data (length %u exceeds device wMaxSegmentSize %u)",
			buf->len, max_segment_size);
		return false;
	}

	/* Queue depth is bounded by rx_pool's extra CONFIG_NET_PKT_RX_COUNT buffers. */
	sys_slist_append(&host_data->rx_queue, &buf->node);

	ret = k_work_submit_to_queue(&host_data->rx_work_q, &host_data->rx_work);
	if (ret < 0) {
		LOG_ERR("Failed to submit RX work: %d", ret);
		sys_slist_find_and_remove(&host_data->rx_queue, &buf->node);
		return false;
	}

	return true;
}

/* Caller holds xfer_mutex. */
static struct net_buf *rx_queue_pop(struct cdc_ecm_host_data *const host_data)
{
	sys_snode_t *const node = sys_slist_get(&host_data->rx_queue);

	return node != NULL ? CONTAINER_OF(node, struct net_buf, node) : NULL;
}

/* Caller holds xfer_mutex. */
static void rx_queue_flush(struct cdc_ecm_host_data *const host_data)
{
	struct net_buf *buf;

	while ((buf = rx_queue_pop(host_data)) != NULL) {
		net_buf_unref(buf);
	}
}

static int start_bulk_in_slot(struct cdc_ecm_host_data *const host_data, const unsigned int index)
{
	struct uhc_transfer *xfer = NULL;
	struct net_buf *buf = NULL;
	struct cdc_ecm_xfer_slot *slot;
	int ret;

	buf = net_buf_alloc(host_data->rx_pool, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate buffer for bulk IN transfer %u", index);
		return -ENOMEM;
	}

	xfer = usbh_xfer_alloc(host_data->udev, host_data->desc.data.ep_in->bEndpointAddress,
			       bulk_in_req_cb, host_data);
	if (xfer == NULL) {
		LOG_ERR("Failed to allocate bulk IN transfer %u", index);
		ret = -ENOMEM;
		goto error;
	}

	ret = usbh_xfer_buf_add(host_data->udev, xfer, buf);
	if (ret != 0) {
		LOG_ERR("Failed to add buffer to bulk IN transfer %u: %d", index, ret);
		goto error;
	}

	slot = get_xfer_slot(buf);

	/* Ownership moves to xfer; see start_interrupt_in_xfer(). */
	buf = NULL;

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	slot->xfer = xfer;
	sys_dlist_append(&host_data->data_in_list, &slot->node);

	ret = usbh_xfer_enqueue(host_data->udev, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to start bulk IN transfer %u: %d", index, ret);
		slot->xfer = NULL;
		sys_dlist_remove(&slot->node);
		k_mutex_unlock(&host_data->xfer_mutex);
		goto error;
	}

	k_mutex_unlock(&host_data->xfer_mutex);

	return 0;

error:
	if (buf != NULL) {
		net_buf_unref(buf);
	}

	if (xfer != NULL) {
		free_xfer(xfer);
	}

	return ret;
}

/* Starts all RX slots; enable_function() tears down already-started slots on failure. */
static int start_bulk_in_xfer(struct cdc_ecm_host_data *const host_data)
{
	int ret;

	for (unsigned int i = 0; i < CONFIG_USBH_CDC_ECM_RX_PIPELINE_DEPTH; i++) {
		ret = start_bulk_in_slot(host_data, i);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/* Caller clears CDC_ECM_DEVICE_FLAG_FORWARDING first; also flushes queued RX frames. */
static void stop_bulk_in_xfer(struct cdc_ecm_host_data *const host_data)
{
	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	rx_queue_flush(host_data);
	cancel_xfer_list(host_data, &host_data->data_in_list, "bulk IN");

	k_mutex_unlock(&host_data->xfer_mutex);
}

static int forward_datagram(const struct cdc_ecm_host_data *const host_data,
			    struct net_buf *const buf)
{
	struct net_pkt *pkt;
	int ret;

	pkt = net_pkt_rx_alloc(K_NO_WAIT);
	if (pkt == NULL) {
		return -ENOMEM;
	}

	net_pkt_append_buffer(pkt, buf);

	/*
	 * On failure detach buf before releasing pkt so the caller can return the receive
	 * buffer to its pool.
	 */
	ret = net_recv_data(host_data->iface, pkt);
	if (ret != 0) {
		pkt->buffer = NULL;
		net_pkt_cursor_init(pkt);
		net_pkt_unref(pkt);
		return ret;
	}

	return 0;
}

/* Processes one queued frame per work submission; re-arms if frames remain. */
static void cdc_ecm_rx_work_handler(struct k_work *const work)
{
	struct cdc_ecm_host_data *const host_data =
		CONTAINER_OF(work, struct cdc_ecm_host_data, rx_work);
	struct net_buf *buf = NULL;
	atomic_val_t session = 0;
	bool more = false;
	int ret;

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	session = atomic_get(&host_data->session);

	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED) &&
	    atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		buf = rx_queue_pop(host_data);

		/* Only queued frames need re-arming; new frames submit work themselves. */
		more = !sys_slist_is_empty(&host_data->rx_queue);
	}

	k_mutex_unlock(&host_data->xfer_mutex);

	if (buf == NULL) {
		return;
	}

	/*
	 * Drop the frame if a new session started while unlocked; otherwise forward outside
	 * xfer_mutex because net_recv_data() may run inline.
	 */
	if (session != atomic_get(&host_data->session) || forward_datagram(host_data, buf) != 0) {
		net_buf_unref(buf);
	}

	if (more) {
		ret = k_work_submit_to_queue(&host_data->rx_work_q, &host_data->rx_work);
		if (ret < 0) {
			LOG_ERR("Failed to resubmit RX work: %d", ret);

			/* No work is pending; drop queued frames and return their buffers. */
			k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);
			rx_queue_flush(host_data);
			k_mutex_unlock(&host_data->xfer_mutex);
		}
	}
}

/* Caller holds xfer_mutex and has detached the old buffer from xfer. */
static int replace_bulk_in_buffer(struct cdc_ecm_host_data *const host_data,
				  struct uhc_transfer *const xfer,
				  struct cdc_ecm_xfer_slot **const slot)
{
	struct cdc_ecm_xfer_slot *const old_slot = *slot;
	struct cdc_ecm_xfer_slot *new_slot;
	struct net_buf *buf;
	int ret;

	buf = net_buf_alloc(host_data->rx_pool, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate new buffer for bulk IN transfer");
		return -ENOMEM;
	}

	ret = usbh_xfer_buf_add(host_data->udev, xfer, buf);
	if (ret != 0) {
		LOG_ERR("Failed to add buffer to bulk IN transfer: %d", ret);
		net_buf_unref(buf);
		return ret;
	}

	new_slot = get_xfer_slot(buf);
	new_slot->xfer = xfer;

	old_slot->xfer = NULL;
	sys_dlist_remove(&old_slot->node);
	sys_dlist_append(&host_data->data_in_list, &new_slot->node);
	*slot = new_slot;

	return 0;
}

/* Caller holds xfer_mutex while replacing the RX buffer and re-enqueueing xfer. */
static int rearm_bulk_in_xfer(struct cdc_ecm_host_data *const host_data,
			      struct uhc_transfer *const xfer,
			      struct cdc_ecm_xfer_slot **const slot, struct net_buf **const old_buf)
{
	int ret;

	if (xfer->err != 0) {
		LOG_WRN("Bulk IN transfer failed: %d", xfer->err);
		net_buf_reset(xfer->buf);
	} else {
		/*
		 * Detach the received buffer under the lock; the RX worker forwards it after
		 * the transfer critical section, so net_recv_data() never runs under xfer_mutex.
		 */
		*old_buf = xfer->buf;
		xfer->buf = NULL;

		ret = replace_bulk_in_buffer(host_data, xfer, slot);
		if (ret != 0) {
			/*
			 * Reuse the received buffer so a failed replacement drops the
			 * datagram without losing the RX slot.
			 */
			net_buf_reset(*old_buf);
			xfer->buf = *old_buf;
			*old_buf = NULL;
		}
	}

	ret = usbh_xfer_enqueue(host_data->udev, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to continue bulk IN transfer: %d", ret);
	}

	return ret;
}

static int bulk_in_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct cdc_ecm_host_data *const host_data = xfer->priv;
	struct cdc_ecm_xfer_slot *slot = get_xfer_slot(xfer->buf);
	struct net_buf *old_buf = NULL;
	int ret = 0;

	ARG_UNUSED(udev);

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	if (slot->xfer != xfer) {
		free_xfer(xfer);
		goto unlock;
	}

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		goto release;
	}

	if (xfer->err == -ECONNRESET) {
		LOG_DBG("The bulk IN transfer is cancelled");
		goto release;
	}

	/* See interrupt_in_req_cb(): the halted slot stays stopped until re-enabled. */
	if (xfer->err == -EPIPE) {
		LOG_WRN("Bulk IN endpoint halted, data recipient stopped");
		goto release;
	}

	ret = rearm_bulk_in_xfer(host_data, xfer, &slot, &old_buf);
	if (ret != 0) {
		goto release;
	}

	if (old_buf != NULL && rx_queue_push(host_data, old_buf)) {
		old_buf = NULL;
	}

	goto unlock;

release:
	slot->xfer = NULL;
	sys_dlist_remove(&slot->node);
	free_xfer(xfer);

unlock:
	k_mutex_unlock(&host_data->xfer_mutex);

	if (old_buf != NULL) {
		net_buf_unref(old_buf);
	}

	return ret;
}

static int prepare_bulk_out_xfer(struct cdc_ecm_host_data *const host_data,
				 struct net_buf *const buf, usbh_udev_cb_t cb,
				 const char *const name, struct uhc_transfer **const xfer)
{
	struct uhc_transfer *new_xfer;
	int ret;

	new_xfer = usbh_xfer_alloc(host_data->udev, host_data->desc.data.ep_out->bEndpointAddress,
				   cb, host_data);
	if (new_xfer == NULL) {
		LOG_ERR("Failed to allocate %s transfer", name);
		return -ENOMEM;
	}

	ret = usbh_xfer_buf_add(host_data->udev, new_xfer, buf);
	if (ret != 0) {
		LOG_ERR("Failed to add buffer to %s transfer: %d", name, ret);
		uhc_xfer_unref(new_xfer);
		return ret;
	}

	*xfer = new_xfer;

	return 0;
}

static int prepare_bulk_out_zlp(struct cdc_ecm_host_data *const host_data,
				struct uhc_transfer **const xfer,
				struct cdc_ecm_xfer_slot **const slot)
{
	struct cdc_ecm_xfer_slot *new_slot;
	struct uhc_transfer *new_xfer;
	struct net_buf *buf;
	int ret;

	buf = net_buf_alloc(host_data->zlp_pool, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate bulk OUT ZLP buffer");
		return -ENOMEM;
	}

	ret = prepare_bulk_out_xfer(host_data, buf, bulk_out_zlp_req_cb, "bulk OUT ZLP", &new_xfer);
	if (ret != 0) {
		net_buf_unref(buf);
		return ret;
	}

	new_slot = get_xfer_slot(buf);
	new_slot->xfer = new_xfer;
	*xfer = new_xfer;
	*slot = new_slot;

	return 0;
}

static int submit_bulk_out_xfer(struct cdc_ecm_host_data *const host_data,
				struct net_buf *const buf)
{
	struct usb_device *udev;
	struct cdc_ecm_xfer_slot *data_slot;
	struct cdc_ecm_xfer_slot *zlp_slot = NULL;
	struct uhc_transfer *data_xfer = NULL;
	struct uhc_transfer *zlp_xfer = NULL;
	uint16_t max_segment_size;
	int ret;

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED) ||
	    !atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		return -ENODEV;
	}

	udev = host_data->udev;
	if (udev == NULL) {
		return -ENODEV;
	}

	max_segment_size = sys_le16_to_cpu(host_data->desc.comm.cdc_ecm->wMaxSegmentSize);
	if (buf->len > max_segment_size) {
		LOG_WRN("Buffer length (%u) exceeds device wMaxSegmentSize (%u)", buf->len,
			max_segment_size);
		return -EMSGSIZE;
	}

	data_slot = get_xfer_slot(buf);

	ret = prepare_bulk_out_xfer(host_data, buf, bulk_out_req_cb, "bulk OUT", &data_xfer);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Prepare the ZLP before taking xfer_mutex; it becomes visible only after being added to
	 * data_out_list below.
	 */
	if (buf->len > 0 &&
	    (buf->len % (host_data->desc.data.ep_out->wMaxPacketSize & 0x7FF)) == 0) {
		ret = prepare_bulk_out_zlp(host_data, &zlp_xfer, &zlp_slot);
		if (ret != 0) {
			data_xfer->buf = NULL;
			uhc_xfer_unref(data_xfer);
			return ret;
		}
	}

	/*
	 * Publish slots and enqueue data/ZLP under xfer_mutex so completion callbacks and stop
	 * paths see a consistent data_out_list.
	 */

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	data_slot->xfer = data_xfer;
	sys_dlist_append(&host_data->data_out_list, &data_slot->node);
	if (zlp_slot != NULL) {
		sys_dlist_append(&host_data->data_out_list, &zlp_slot->node);
	}

	ret = usbh_xfer_enqueue(udev, data_xfer);
	if (ret != 0) {
		LOG_ERR("Failed to enqueue bulk OUT transfer: %d", ret);
		sys_dlist_remove(&data_slot->node);
		data_slot->xfer = NULL;
		if (zlp_slot != NULL) {
			sys_dlist_remove(&zlp_slot->node);
			zlp_slot->xfer = NULL;
		}
		goto error;
	}

	if (zlp_xfer != NULL) {
		ret = usbh_xfer_enqueue(udev, zlp_xfer);
		if (ret != 0) {
			/*
			 * The data transfer is already owned by the controller;
			 * keep the success result and only report the lost frame
			 * boundary.
			 */
			LOG_WRN("Failed to send bulk OUT ZLP: %d, frames may be lost", ret);
			sys_dlist_remove(&zlp_slot->node);
			zlp_slot->xfer = NULL;
			free_xfer(zlp_xfer);
		} else {
			/* Hold the data buffer in link_buf until the ZLP completes. */
			zlp_slot->link_buf = net_buf_ref(buf);
		}
	}

	ret = 0;
	goto unlock;

error:
	/*
	 * On failure the data buffer remains owned by the caller; release the transfer and any
	 * ZLP resources allocated here.
	 */

	if (data_xfer != NULL) {
		data_xfer->buf = NULL;
		uhc_xfer_unref(data_xfer);
	}

	if (zlp_xfer != NULL) {
		free_xfer(zlp_xfer);
	}

unlock:
	k_mutex_unlock(&host_data->xfer_mutex);

	return ret;
}

/* Caller clears CDC_ECM_DEVICE_FLAG_FORWARDING first; see stop_interrupt_in_xfer(). */
static void cancel_bulk_out_xfer(struct cdc_ecm_host_data *const host_data)
{
	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	cancel_xfer_list(host_data, &host_data->data_out_list, "bulk OUT");

	k_mutex_unlock(&host_data->xfer_mutex);
}

/* Untracks the slot under xfer_mutex; cancelled completions only release their own transfer. */
static int bulk_out_complete(struct usb_device *const udev, struct uhc_transfer *const xfer,
			     const bool is_zlp)
{
	struct cdc_ecm_host_data *const host_data = xfer->priv;
	struct cdc_ecm_xfer_slot *const slot = get_xfer_slot(xfer->buf);
	struct net_buf *link_buf = NULL;
	bool tracked;

	ARG_UNUSED(udev);

	k_mutex_lock(&host_data->xfer_mutex, K_FOREVER);

	if (is_zlp) {
		link_buf = slot->link_buf;
		slot->link_buf = NULL;
	}

	tracked = untrack_xfer_slot(xfer);

	k_mutex_unlock(&host_data->xfer_mutex);

	if (!tracked) {
		free_xfer(xfer);
		goto out;
	}

	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING) && xfer->err != 0) {
		if (xfer->err == -ECONNRESET) {
			LOG_DBG("The bulk OUT%s transfer is cancelled", is_zlp ? " ZLP" : "");
		} else {
			LOG_WRN("The bulk OUT%s transfer failed: %d", is_zlp ? " ZLP" : "",
				xfer->err);
		}
	}

	free_xfer(xfer);

out:
	if (link_buf != NULL) {
		net_buf_unref(link_buf);
	}

	return 0;
}

static int bulk_out_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	return bulk_out_complete(udev, xfer, false);
}

static int bulk_out_zlp_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	return bulk_out_complete(udev, xfer, true);
}

/* Caller clears CDC_ECM_DEVICE_FLAG_FORWARDING first. */
static void stop_transfers(struct cdc_ecm_host_data *const host_data)
{
	cancel_bulk_out_xfer(host_data);
	stop_interrupt_in_xfer(host_data);
	stop_bulk_in_xfer(host_data);
}

static void reset_states(struct cdc_ecm_host_data *const host_data)
{
	host_data->udev = NULL;
	host_data->pkt_filter_bitmap = 0;

	memset(&host_data->desc, 0, sizeof(struct cdc_ecm_descriptors));
}

static int configure_filters(struct cdc_ecm_host_data *const host_data)
{
	uint16_t filter_bitmap = PACKET_TYPE_DIRECTED | PACKET_TYPE_BROADCAST;
	int ret;

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE) &&
	    net_if_flag_is_set(host_data->iface, NET_IF_PROMISC)) {
		filter_bitmap |= PACKET_TYPE_PROMISCUOUS;
	}

	ret = set_packet_filter(host_data, filter_bitmap, true);
	if (ret != 0) {
		return ret;
	}

	return set_multicast_filters(host_data);
}

static int enable_function(struct cdc_ecm_host_data *const host_data)
{
	int ret;

	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		return 0;
	}

	atomic_inc(&host_data->session);

	ret = usbh_device_interface_set(host_data->udev,
					host_data->desc.data.iface->bInterfaceNumber,
					host_data->desc.data.iface->bAlternateSetting, false);
	if (ret != 0) {
		LOG_ERR("Failed to set data interface alternate setting: %d", ret);
		return ret;
	}

	/* SetInterface can reset the device filters; reprogram from a clean cache. */
	host_data->pkt_filter_bitmap = 0;

	ret = configure_filters(host_data);
	if (ret != 0) {
		goto error;
	}

	/*
	 * Set CDC_ECM_DEVICE_FLAG_FORWARDING before starting the pipes; the IN callbacks
	 * check it before processing or re-arming their transfers.
	 */
	atomic_set_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING);

	/*
	 * Start bulk IN before interrupt IN: a link-up notification can update
	 * carrier immediately, and that update must not survive a bulk IN start
	 * failure.
	 */
	ret = start_bulk_in_xfer(host_data);
	if (ret != 0) {
		goto error;
	}

	ret = start_interrupt_in_xfer(host_data);
	if (ret != 0) {
		goto error;
	}

	return 0;

error:
	atomic_clear_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING);

	host_data->pkt_filter_bitmap = 0;

	stop_transfers(host_data);

	if (usbh_device_interface_set(host_data->udev, host_data->desc.data.iface->bInterfaceNumber,
				      0, false) != 0) {
		LOG_ERR("Failed to reset data interface alternate setting");
	}

	return ret;
}

static void disable_function(struct cdc_ecm_host_data *const host_data)
{
	int err;

	if (!atomic_test_and_clear_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		return;
	}

	/* The data interface returns to alternate 0; discard the filter cache. */
	host_data->pkt_filter_bitmap = 0;

	stop_transfers(host_data);

	/*
	 * A disconnected device cannot answer usbh_device_interface_set();
	 * USB_SREQ_SET_CONFIGURATION resets alternate settings on reconfiguration anyway.
	 */
	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED)) {
		err = usbh_device_interface_set(
			host_data->udev, host_data->desc.data.iface->bInterfaceNumber, 0, false);
		if (err != 0) {
			LOG_ERR("Failed to reset data interface alternate setting: %d", err);
		}
	}
}

static int usbh_cdc_ecm_init(struct usbh_class_data *const c_data)
{
	struct cdc_ecm_host_data *const host_data = c_data->priv;

	sys_dlist_init(&host_data->data_in_list);
	sys_dlist_init(&host_data->data_out_list);
	sys_slist_init(&host_data->rx_queue);

	k_work_init(&host_data->rx_work, cdc_ecm_rx_work_handler);
	k_work_queue_init(&host_data->rx_work_q);
	k_work_queue_start(&host_data->rx_work_q, host_data->rx_stack,
			   K_KERNEL_STACK_SIZEOF(cdc_ecm_rx_worker_stacks[0]),
			   CONFIG_USBH_CDC_ECM_RX_WORKER_PRIORITY, NULL);

	return 0;
}

static int usbh_cdc_ecm_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			      const uint8_t iface)
{
	struct cdc_ecm_host_data *const host_data = c_data->priv;
	const struct cdc_ecm_comm_descriptors *const comm = &host_data->desc.comm;
	const struct cdc_ecm_data_descriptors *const data = &host_data->desc.data;
	struct net_eth_addr eth_mac;
	uint16_t max_segment_size;
	uint16_t mc_filters;
	int ret;

	if (iface == USBH_CLASS_IFNUM_DEVICE) {
		return -ENOTSUP;
	}

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	reset_states(host_data);

	host_data->udev = udev;

	ret = parse_descriptors(host_data, iface);
	if (ret != 0) {
		ret = -ENOTSUP;
		goto cleanup;
	}

	max_segment_size = sys_le16_to_cpu(comm->cdc_ecm->wMaxSegmentSize);
	mc_filters = sys_le16_to_cpu(comm->cdc_ecm->wNumberMCFilters);

	if (max_segment_size > NET_ETH_MAX_FRAME_SIZE) {
		LOG_ERR("Device max segment size (%u) exceeds the supported limit (%u)",
			max_segment_size, NET_ETH_MAX_FRAME_SIZE);
		ret = -ENOTSUP;
		goto cleanup;
	}

	if (max_segment_size < NET_ETH_MINIMAL_FRAME_SIZE) {
		LOG_WRN("Device max segment size (%u) is below the minimum Ethernet frame (%d)",
			max_segment_size, NET_ETH_MINIMAL_FRAME_SIZE);
	}

	/* Device filters directed frames by this MAC, so reject if it cannot be read. */
	ret = get_mac_address(host_data, &eth_mac);
	if (ret != 0) {
		goto cleanup;
	}

	/*
	 * net_if_set_link_addr() takes the interface lock, which net_if_up()/net_if_down()
	 * hold while calling eth_start()/eth_stop(), so unlock here. usbh_cdc_ecm_probe() and
	 * usbh_cdc_ecm_removed() are serialized.
	 */
	k_mutex_unlock(&host_data->mutex);

	ret = net_if_set_link_addr(host_data->iface, eth_mac.addr, NET_ETH_ADDR_LEN,
				   NET_LINK_ETHERNET);

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	if (ret != 0) {
		LOG_ERR("Failed to set MAC address: %d", ret);
		goto cleanup;
	}

	atomic_set_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED);

	LOG_INF("Device probed on net interface %d:\n"
		"\tCommunication Class Interface: NUM %u, EP 0x%02x\n"
		"\tData Class Interface: NUM %u, ALT %u, EP 0x%02x/0x%02x\n"
		"\tMAC Address: %02X:%02X:%02X:%02X:%02X:%02X\n"
		"\tMax Segment Size: %u bytes\n"
		"\tHardware Multicast Filters: %u (%s)",
		net_if_get_by_iface(host_data->iface), comm->iface->bInterfaceNumber,
		comm->ep_in->bEndpointAddress, data->iface->bInterfaceNumber,
		data->iface->bAlternateSetting, data->ep_in->bEndpointAddress,
		data->ep_out->bEndpointAddress, eth_mac.addr[0], eth_mac.addr[1], eth_mac.addr[2],
		eth_mac.addr[3], eth_mac.addr[4], eth_mac.addr[5], max_segment_size,
		mc_filters & 0x7FFF, mc_filters & BIT(15) ? "imperfect" : "perfect");

	/* Use CDC_ECM_DEVICE_FLAG_ADMIN_UP; net_if_is_admin_up() is not set before eth_start(). */
	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_ADMIN_UP)) {
		ret = enable_function(host_data);
		if (ret != 0) {
			goto cleanup;
		}
	}

	k_mutex_unlock(&host_data->mutex);

	return 0;

cleanup:
	atomic_clear_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED);

	reset_states(host_data);

	k_mutex_unlock(&host_data->mutex);

	return ret;
}

static int usbh_cdc_ecm_removed(struct usbh_class_data *const c_data)
{
	struct cdc_ecm_host_data *const host_data = c_data->priv;

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	/*
	 * Clear CDC_ECM_DEVICE_FLAG_CONNECTED first so disable_function() skips
	 * usbh_device_interface_set() for the gone device; disable_function() then clears
	 * CDC_ECM_DEVICE_FLAG_FORWARDING and stops transfers, so late completion callbacks
	 * only release their resources.
	 */

	atomic_clear_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED);

	disable_function(host_data);

	reset_states(host_data);

	LOG_INF("Device removed from net interface %d", net_if_get_by_iface(host_data->iface));

	k_mutex_unlock(&host_data->mutex);

	/*
	 * Bring the carrier down last: after disable_function() clears
	 * CDC_ECM_DEVICE_FLAG_FORWARDING, notifications no longer update carrier; this off
	 * overrides updates already submitted before teardown.
	 */
	net_eth_carrier_off(host_data->iface);

	return 0;
}

static void eth_iface_init(struct net_if *iface)
{
	const struct device *const dev = net_if_get_device(iface);
	struct cdc_ecm_host_data *const host_data = dev->data;
	uint8_t mac_addr[NET_ETH_ADDR_LEN];

	k_mutex_lock(&host_data->mutex, K_FOREVER);
	host_data->iface = iface;
	k_mutex_unlock(&host_data->mutex);

	gen_random_mac(mac_addr, 0x00, 0x00, 0x00);
	net_if_set_link_addr(iface, mac_addr, NET_ETH_ADDR_LEN, NET_LINK_ETHERNET);

	ethernet_init(iface);
	net_if_carrier_off(iface);
}

static int eth_start(const struct device *dev, struct net_if *iface)
{
	struct cdc_ecm_host_data *const host_data = dev->data;
	int ret = 0;

	ARG_UNUSED(iface);

	/*
	 * Check CDC_ECM_DEVICE_FLAG_CONNECTED under the class mutex:
	 * usbh_cdc_ecm_removed() clears it and tears down under the same lock before the
	 * USB device is freed.
	 */

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED)) {
		ret = enable_function(host_data);
	}

	if (ret == 0) {
		atomic_set_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_ADMIN_UP);
	}

	k_mutex_unlock(&host_data->mutex);

	return ret;
}

static int eth_stop(const struct device *dev, struct net_if *iface)
{
	struct cdc_ecm_host_data *const host_data = dev->data;

	ARG_UNUSED(iface);

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	atomic_clear_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_ADMIN_UP);

	if (atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED)) {
		disable_function(host_data);
	}

	k_mutex_unlock(&host_data->mutex);

	return 0;
}

static enum ethernet_hw_caps eth_get_capabilities(const struct device *dev, struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_HW_FILTERING |
	       (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE) ? ETHERNET_PROMISC_MODE : 0);
}

static int eth_set_config(const struct device *dev, struct net_if *iface,
			  enum ethernet_config_type type, const struct ethernet_config *config)
{
	struct cdc_ecm_host_data *const host_data = dev->data;
	bool connected;
	int ret = 0;

	ARG_UNUSED(iface);

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	connected = atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED);

	switch (type) {
	case ETHERNET_CONFIG_TYPE_FILTER:
		if (config->filter.type != ETHERNET_FILTER_TYPE_DST_MAC_ADDRESS ||
		    !net_eth_is_addr_multicast(
			    (struct net_eth_addr *)&config->filter.mac_address)) {
			ret = -ENOTSUP;
			goto unlock;
		}

		if (connected) {
			ret = set_multicast_filters(host_data);
		}
		break;

	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		if (connected) {
			ret = set_packet_filter(host_data, PACKET_TYPE_PROMISCUOUS,
						config->promisc_mode);
		}
		break;

	default:
		ret = -ENOTSUP;
		break;
	}

unlock:
	k_mutex_unlock(&host_data->mutex);

	return ret;
}

static int eth_send(const struct device *dev, struct net_pkt *pkt)
{
	struct cdc_ecm_host_data *const host_data = dev->data;
	struct net_buf *buf = NULL;
	atomic_val_t session;
	size_t total_len;
	int ret;

	session = atomic_get(&host_data->session);

	if (!atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_CONNECTED) ||
	    !atomic_test_bit(&host_data->flags, CDC_ECM_DEVICE_FLAG_FORWARDING)) {
		return -ENETDOWN;
	}

	total_len = net_pkt_get_len(pkt);
	if (total_len == 0) {
		return -ENODATA;
	}

	if (total_len > NET_ETH_MAX_FRAME_SIZE) {
		return -EMSGSIZE;
	}

	buf = net_buf_alloc(host_data->tx_pool, CDC_ECM_TX_TIMEOUT);
	if (buf == NULL) {
		LOG_WRN("Failed to allocate data transmitting buffer");
		return -ENOMEM;
	}

	ret = net_pkt_read(pkt, buf->data, total_len);
	if (ret != 0) {
		LOG_ERR("Failed to copy packet to data transmitting buffer: %d", ret);
		net_buf_unref(buf);
		return ret;
	}

	net_buf_add(buf, total_len);

	/*
	 * Keep the session check, submission, and failure cleanup under the class mutex so
	 * stop/start/probe/removed cannot interleave with them; buffer preparation above uses
	 * only the instance pools and a local buffer not yet published.
	 */

	k_mutex_lock(&host_data->mutex, K_FOREVER);

	if (session != atomic_get(&host_data->session)) {
		ret = -ENODEV;
	} else {
		ret = submit_bulk_out_xfer(host_data, buf);
	}

	if (ret != 0) {
		net_buf_unref(buf);
	}

	k_mutex_unlock(&host_data->mutex);

	return ret;
}

static struct usbh_class_api usbh_cdc_ecm_api = {
	.init = usbh_cdc_ecm_init,
	.probe = usbh_cdc_ecm_probe,
	.removed = usbh_cdc_ecm_removed,
};

static DEVICE_API(ethernet, eth_api) = {
	.iface_api.init = eth_iface_init,
	.start = eth_start,
	.stop = eth_stop,
	.get_capabilities = eth_get_capabilities,
	.set_config = eth_set_config,
	.send = eth_send,
};

static const struct usbh_class_filter cdc_ecm_filters[] = {
	{
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_BCC_CDC_CONTROL,
		.sub = ECM_SUBCLASS,
		.proto = 0x00,
	},
	{0},
};

#define USBH_CDC_ECM_DEVICE_DEFINE(x, _)                                                           \
	USB_BUF_POOL_VAR_DEFINE(cdc_ecm_ctrl_pool_##x, CDC_ECM_CTRL_POOL_COUNT,                    \
				CDC_ECM_CTRL_POOL_SIZE, 0, NULL);                                  \
	USB_BUF_POOL_DEFINE(cdc_ecm_rx_pool_##x,                                                   \
			    (CONFIG_USBH_CDC_ECM_RX_PIPELINE_DEPTH + CONFIG_NET_PKT_RX_COUNT),     \
			    NET_ETH_MAX_FRAME_SIZE, CDC_ECM_DATA_XFER_SLOT_UD_SIZE, NULL);         \
	USB_BUF_POOL_DEFINE(cdc_ecm_tx_pool_##x, CONFIG_USBH_CDC_ECM_TX_PIPELINE_DEPTH,            \
			    NET_ETH_MAX_FRAME_SIZE, CDC_ECM_DATA_XFER_SLOT_UD_SIZE, NULL);         \
	USB_BUF_POOL_DEFINE(cdc_ecm_zlp_pool_##x, CDC_ECM_ZLP_POOL_COUNT, CDC_ECM_ZLP_BUF_SIZE,    \
			    CDC_ECM_DATA_XFER_SLOT_UD_SIZE, NULL);                                 \
                                                                                                   \
	static struct cdc_ecm_host_data cdc_ecm_host_data_##x = {                                  \
		.mutex = Z_MUTEX_INITIALIZER(cdc_ecm_host_data_##x.mutex),                         \
		.xfer_mutex = Z_MUTEX_INITIALIZER(cdc_ecm_host_data_##x.xfer_mutex),               \
		.flags = ATOMIC_INIT(0),                                                           \
		.session = ATOMIC_INIT(0),                                                         \
		.ctrl_pool = &cdc_ecm_ctrl_pool_##x,                                               \
		.rx_pool = &cdc_ecm_rx_pool_##x,                                                   \
		.tx_pool = &cdc_ecm_tx_pool_##x,                                                   \
		.zlp_pool = &cdc_ecm_zlp_pool_##x,                                                 \
		.rx_stack = cdc_ecm_rx_worker_stacks[x],                                           \
	};                                                                                         \
                                                                                                   \
	ETH_NET_DEVICE_INIT(usbh_cdc_ecm_##x, CONFIG_USBH_CDC_ECM_ETH_DRV_NAME #x, NULL, NULL,     \
			    &cdc_ecm_host_data_##x, NULL, CONFIG_ETH_INIT_PRIORITY, &eth_api,      \
			    NET_ETH_MTU);                                                          \
                                                                                                   \
	USBH_DEFINE_CLASS(cdc_ecm_c_data_##x, &usbh_cdc_ecm_api, &cdc_ecm_host_data_##x,           \
			  cdc_ecm_filters)

LISTIFY(CONFIG_USBH_CDC_ECM_INSTANCES_COUNT, USBH_CDC_ECM_DEVICE_DEFINE, (;), _);
