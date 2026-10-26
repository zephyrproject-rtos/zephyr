/* ieee802154_stm32wba.c - STM32WBxx 802.15.4 driver */

/*
 * Copyright (c) 2025 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <errno.h>
#include <string.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/debug/stack.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>

#if defined(CONFIG_NET_L2_OPENTHREAD)
#include <zephyr/net/openthread.h>
#include <zephyr/net/ieee802154_radio_openthread.h>
#endif /* CONFIG_NET_L2_OPENTHREAD */

#ifdef CONFIG_PM_DEVICE
#include <zephyr/pm/policy.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/pm.h>
#include "app_conf.h"
#include "linklayer_plat.h"
#include <stm32_ll_bus.h>
#include <stm32_ll_pwr.h>
#endif

#include <linklayer_plat_local.h>
#include <hci_if.h>
#include "ieee802154_stm32wba.h"
#include <stm32wba_802154_intf.h>

#define DT_DRV_COMPAT st_stm32wba_ieee802154

#define LOG_MODULE_NAME ieee802154_stm32wba

#define LOG_LEVEL _LOG_LEVEL_RESOLVE(CONFIG_IEEE802154_DRIVER_LOG_LEVEL)

LOG_MODULE_REGISTER(LOG_MODULE_NAME, LOG_LEVEL);

#if (SUPPORT_RADIO_SECURITY_OT_1_2 == 1)
#define STM32WBA_MAC_KEY_SIZE           16
#define STM32WBA_MAC_KEYS_ENTRIES_MAX   3
#define STM32WBA_MAC_KEY_PREV_INDEX     0
#define STM32WBA_MAC_KEY_CURR_INDEX     1
#define STM32WBA_MAC_KEY_NEXT_INDEX     2
#endif /* SUPPORT_RADIO_SECURITY_OT_1_2 */

static struct stm32wba_802154_data_t stm32wba_802154_data;
static volatile bool stm32wba_tx_wait_pending;
static volatile bool stm32wba_tx_abort_on_reset;

/* driver-allocated attribute memory - constant across all driver instances */
IEEE802154_DEFINE_PHY_SUPPORTED_CHANNELS(drv_attr, 11, 26);

#define NSEC_PER_TEN_SYMBOLS (10 * IEEE802154_PHY_OQPSK_780_TO_2450MHZ_SYMBOL_PERIOD_NS)

#define MAX_CSMA_BACKOFF 4
#define MAX_FRAME_RETRY  3
#define CCA_THRESHOLD    (-70)
/* Default maximum of energy detection */
#define DEFAULT_MAX_ED   (-36)
/* Default minimum of energy detection */
#define DEFAULT_MIN_ED   (-75)


static void stm32wba_802154_receive_done(uint8_t *p_buffer,
					 st_802154_ral_receive_done_metadata_t *p_metadata);
void stm32wba_802154_tx_ack_started(bool ack_fpb, bool ack_seb);
void stm32wba_802154_cbk_tx_started(uint64_t a_Timestamp);
static void stm32wba_802154_transmit_done(
				uint8_t *p_frame,
				st_802154_ral_error_t error,
				const st_802154_ral_transmit_done_metadata_t *p_metadata);
static void stm32wba_802154_cca_done(uint8_t error);
static void stm32wba_802154_energy_scan_done(int8_t ed_result);

#if defined(CONFIG_BT_STM32WBA)
extern int bt_ble_ctlr_init(void);
#endif

static const struct device *stm32wba_802154_get_device(void)
{
	LOG_DBG("Getting device instance");

	return net_if_get_device(stm32wba_802154_data.iface);
}

static void stm32wba_802154_get_eui64(uint8_t *mac)
{
	st_802154_ral_eui64_get(mac);

	LOG_DBG("Device EUI64: %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
		mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], mac[6], mac[7]);
}

static void stm32wba_802154_rx_thread(void *arg1, void *arg2, void *arg3)
{
	struct stm32wba_802154_data_t *stm32wba_radio = (struct stm32wba_802154_data_t *)arg1;
	struct net_pkt *pkt;
	struct stm32wba_802154_rx_frame *rx_frame;
	uint8_t pkt_len;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	LOG_DBG("RX thread started");

	while (1) {
		pkt = NULL;

		rx_frame = k_fifo_get(&stm32wba_radio->rx_fifo, K_FOREVER);

		__ASSERT_NO_MSG(rx_frame->psdu != NULL);

		/* The length is supplied by the radio firmware; reject one that
		 * cannot hold the FCS before subtracting it.
		 */
		if (rx_frame->length < IEEE802154_FCS_LENGTH) {
			LOG_ERR("Invalid frame length %u", rx_frame->length);
			rx_frame->psdu = NULL;
			continue;
		}

		/* Depending on the net L2 layer, the FCS may be included in length or not */
		if (IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)) {
			pkt_len = rx_frame->length;
		} else {
			pkt_len = rx_frame->length - IEEE802154_FCS_LENGTH;
		}

#if defined(CONFIG_NET_BUF_DATA_SIZE)
		if (pkt_len > CONFIG_NET_BUF_DATA_SIZE) {
			LOG_ERR("Frame too long: %u", pkt_len);
			rx_frame->psdu = NULL;
			continue;
		}
#endif

		LOG_DBG("Frame received - sequence nb: %u, length: %u", rx_frame->psdu[2],
			pkt_len);

		/* Block the RX thread until net_pkt is available, so that we
		 * don't drop already ACKed frame in case of temporary net_pkt
		 * scarcity. The STM32WBA 802154 radio driver will accumulate any
		 * incoming frames until it runs out of internal buffers (and
		 * thus stops acknowledging consecutive frames).
		 */
		pkt = net_pkt_rx_alloc_with_buffer(stm32wba_radio->iface, pkt_len,
						   NET_AF_UNSPEC, 0, K_FOREVER);

		if (net_pkt_write(pkt, rx_frame->psdu, pkt_len) != 0) {
			LOG_ERR("Failed to write packet data");
			net_pkt_unref(pkt);
		} else {
			net_pkt_set_ieee802154_lqi(pkt, rx_frame->lqi);
			net_pkt_set_ieee802154_rssi_dbm(pkt, rx_frame->rssi);
			net_pkt_set_ieee802154_ack_fpb(pkt, rx_frame->ack_fpb);

#if defined(CONFIG_NET_L2_OPENTHREAD)
			net_pkt_set_ieee802154_ack_seb(pkt, rx_frame->ack_seb);
#endif /* CONFIG_NET_L2_OPENTHREAD */

			if (net_recv_data(stm32wba_radio->iface, pkt) < 0) {
				LOG_ERR("Packet dropped by NET stack");
				net_pkt_unref(pkt);
			} else {
				if (LOG_LEVEL >= LOG_LEVEL_DBG) {
					log_stack_usage(&stm32wba_radio->rx_thread);
				}
			}
		}
		rx_frame->psdu = NULL;
	}
}

static void stm32wba_802154_receive_failed(st_802154_ral_error_t error)
{
	const struct device *dev = stm32wba_802154_get_device();
	enum ieee802154_rx_fail_reason reason;

	switch (error) {
	case ST_802154_RAL_ERROR_FCS:
		reason = IEEE802154_RX_FAIL_INVALID_FCS;
		break;
	case ST_802154_RAL_ERROR_NO_FRAME_RECEIVED:
		reason = IEEE802154_RX_FAIL_NOT_RECEIVED;
		break;
	case ST_802154_RAL_ERROR_DESTINATION_ADDRESS_FILTERED:
		reason = IEEE802154_RX_FAIL_ADDR_FILTERED;
		break;
	default:
		reason = IEEE802154_RX_FAIL_OTHER;
		break;
	}

	if (IS_ENABLED(CONFIG_IEEE802154_STM32WBA_LOG_RX_FAILURES)) {
		LOG_INF("Receive failed, error = %d", error);
	}

	stm32wba_802154_data.last_frame_ack_fpb = false;
	stm32wba_802154_data.last_frame_ack_seb = false;

	if (stm32wba_802154_data.event_handler != NULL) {
		stm32wba_802154_data.event_handler(dev, IEEE802154_EVENT_RX_FAILED, &reason);
	}
}

#if defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
static int stm32wba_802154_configure_extended(enum ieee802154_stm32wba_config_type type,
					      const struct ieee802154_stm32wba_config *config)
{
	st_802154_ral_error_t ret;

	switch (type) {
	case IEEE802154_STM32WBA_CONFIG_CCA_THRESHOLD:
		LOG_DBG("Setting CCA_THRESHOLD: %d", config->cca_thr);
		ret = st_802154_ral_set_cca_energy_detect_threshold(config->cca_thr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -EIO;
		}
		break;

	case IEEE802154_STM32WBA_CONFIG_CONTINUOUS_RECEPTION:
		LOG_DBG("Setting CONTINUOUS_RECEPTION: %u", config->en_cont_rec);
		st_802154_ral_set_continuous_reception(config->en_cont_rec);
		break;

	case IEEE802154_STM32WBA_CONFIG_MAX_FRAME_RETRIES:
		LOG_DBG("Setting MAX_FRAME_RETRIES: %u", config->max_frm_retries);
		stm32wba_802154_data.max_frame_retries = config->max_frm_retries;
		st_802154_ral_set_max_frame_retries(config->max_frm_retries);
		break;

	case IEEE802154_STM32WBA_CONFIG_MAX_CSMA_FRAME_RETRIES:
		LOG_DBG("Setting MAX_CSMA_FRAME_RETRIES: %u", config->max_csma_frm_retries);
		st_802154_ral_set_max_csma_frame_retries(config->max_csma_frm_retries);
		break;

	case IEEE802154_STM32WBA_CONFIG_MIN_CSMA_BE:
		LOG_DBG("Setting MIN_CSMA_BE: %u", config->min_csma_be);
		st_802154_ral_set_min_csma_be(config->min_csma_be);
		break;

	case IEEE802154_STM32WBA_CONFIG_MAX_CSMA_BE:
		LOG_DBG("Setting MAX_CSMA_BE: %u", config->max_csma_be);
		st_802154_ral_set_max_csma_be(config->max_csma_be);
		break;

	case IEEE802154_STM32WBA_CONFIG_MAX_CSMA_BACKOFF:
		LOG_DBG("Setting MAX_CSMA_BACKOFF: %u", config->max_csma_backoff);
		st_802154_ral_set_max_csma_backoff(config->max_csma_backoff);
		break;

	case IEEE802154_STM32WBA_CONFIG_IMPLICIT_BROADCAST:
		LOG_DBG("Setting IMPLICIT_BROADCAST: %u", config->impl_brdcast);
		st_802154_ral_set_implicit_broadcast(config->impl_brdcast);
		break;

	case IEEE802154_STM32WBA_CONFIG_ANTENNA_DIV:
		LOG_DBG("Setting ANTENNA_DIV: %u", config->ant_div);
		ret = st_802154_ral_set_ant_div_enable(config->ant_div);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -EIO;
		}
		break;

	case IEEE802154_STM32WBA_CONFIG_RADIO_RESET:
		LOG_DBG("Setting RADIO_RESET");
		/* Unblock any waiter and mark current TX as aborted. */
		stm32wba_tx_abort_on_reset = true;
		stm32wba_tx_wait_pending = false;
		stm32wba_802154_data.tx_result = ST_802154_RAL_ERROR_ABORT;
		stm32wba_802154_data.tx_psdu_from_tx_done = false;
		stm32wba_802154_data.ack_frame.psdu = NULL;
		stm32wba_802154_data.ack_frame.length = 0;

		ret = st_802154_ral_radio_reset();
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -EIO;
		}
		break;

	case IEEE802154_STM32WBA_CONFIG_CCA_ENABLE:
		LOG_DBG("Setting CCA_ENABLE: %u", config->cca_enable);
		st_802154_ral_set_cca_en(config->cca_enable);
		break;

	case IEEE802154_STM32WBA_CONFIG_CSMA_ENABLE:
		LOG_DBG("Setting CSMA_ENABLE: %u", config->csma_enable);
		st_802154_ral_set_csma_en(config->csma_enable);
		break;

	default:
		LOG_ERR("Unsupported configuration type: %d", type);
		return -EINVAL;
	}

	return 0;
}

static int stm32wba_802154_attr_get_extended(enum ieee802154_stm32wba_attr attr,
					     struct ieee802154_stm32wba_attr_value *value)
{
	st_802154_ral_error_t ret;

	switch ((uint32_t)attr) {
	case IEEE802154_STM32WBA_ATTR_CCA_THRESHOLD:
		static int8_t l_cca_thr;

		LOG_DBG("Getting CCA_THRESHOLD attribute");
		ret = st_802154_ral_get_cca_energy_detect_threshold(&l_cca_thr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -ENOENT;
		}
		value->cca_thr = &l_cca_thr;
		break;

	case IEEE802154_STM32WBA_ATTR_IEEE_EUI64:
		uint8_t l_eui64[sizeof(value->eui64)];

		LOG_DBG("Getting IEEE_EUI64 attribute");
		st_802154_ral_eui64_get(l_eui64);
		memcpy(value->eui64, l_eui64, sizeof(l_eui64));
		break;

	case IEEE802154_STM32WBA_ATTR_TX_POWER:
		static uint8_t l_tx_power;

		LOG_DBG("Getting TX_POWER attribute");
		ret = st_802154_ral_tx_power_get(&l_tx_power);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -ENOENT;
		}
		value->tx_power = &l_tx_power;
		break;

	case IEEE802154_STM32WBA_ATTR_RAND_NUM:
		static uint8_t l_rand_num;

		LOG_DBG("Getting RAND_NUM attribute");
		ret = st_802154_ral_mac_gen_rnd_num(&l_rand_num, 1, true);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			return -ENOENT;
		}
		value->rand_num = &l_rand_num;
		break;

	case IEEE802154_STM32WBA_ATTR_CCA_ENABLE:
		LOG_DBG("Getting CCA_ENABLE attribute");
		value->cca_enable = st_802154_ral_get_cca_en();
		break;

	case IEEE802154_STM32WBA_ATTR_CSMA_ENABLE:
		LOG_DBG("Getting CSMA_ENABLE attribute");
		value->csma_enable = st_802154_ral_get_csma_en();
		break;

	case IEEE802154_STM32WBA_ATTR_RADIO_STATE:
		LOG_DBG("Getting RADIO_STATE attribute");
		value->radio_state = st_802154_ral_get_state();
		break;

	case IEEE802154_STM32WBA_ATTR_PROMISCUOUS:
		LOG_DBG("Getting PROMISCUOUS attribute");
		value->promiscuous = st_802154_ral_promiscuous_get();
		break;

	case IEEE802154_STM32WBA_ATTR_RSSI:
		LOG_DBG("Getting RSSI attribute");
		value->rssi = st_802154_ral_get_rssi();
		break;

	default:
		LOG_ERR("Unsupported attribute: %u", attr);
		return -ENOENT;
	}

	return 0;
}
#endif


/* Radio device API */

static enum ieee802154_hw_caps stm32wba_802154_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	return IEEE802154_HW_ENERGY_SCAN |
		IEEE802154_HW_FCS |
		IEEE802154_HW_FILTER |
		IEEE802154_HW_PROMISC |
#ifdef CONFIG_IEEE802154_STM32WBA_CSMA_CA_ENABLED
		IEEE802154_HW_CSMA |
#endif
		IEEE802154_HW_TX_RX_ACK |
		IEEE802154_HW_RETRANSMISSION |
		IEEE802154_HW_RX_TX_ACK |
#if (STM32WBA_802154_CSL_TRANSMITTER_ENABLE == 1)
		IEEE802154_HW_TXTIME |
#endif
#if (STM32WBA_802154_CSL_RECEIVER_ENABLE == 1)
		IEEE802154_HW_RXTIME |
#endif
#if (SUPPORT_RADIO_SECURITY_OT_1_2 == 1)
		IEEE802154_HW_TX_SEC |
#endif
		IEEE802154_RX_ON_WHEN_IDLE;
}

static int stm32wba_802154_cca(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct stm32wba_802154_data_t *stm32wba_radio = dev->data;

	if (st_802154_ral_cca() != ST_802154_RAL_ERROR_NONE) {
		LOG_DBG("CCA failed");
		return -EBUSY;
	}

	/* The STM32WBA driver guarantees that a callback will be called once
	 * the CCA function is done, thus unlocking the semaphore.
	 */
	k_sem_take(&stm32wba_radio->cca_wait, K_FOREVER);

	LOG_DBG("Channel free? %d", stm32wba_radio->channel_free);

	return stm32wba_radio->channel_free ? 0 : -EBUSY;
}

static int stm32wba_802154_set_channel(const struct device *dev, uint16_t channel)
{
	ARG_UNUSED(dev);

	if (channel < drv_attr.phy_channel_range.from_channel ||
	    channel > drv_attr.phy_channel_range.to_channel) {
		LOG_ERR("Invalid channel: %u (valid range: %u to %u)", channel,
			drv_attr.phy_channel_range.from_channel,
			drv_attr.phy_channel_range.to_channel);
		return channel < drv_attr.phy_channel_range.from_channel ? -ENOTSUP : -EINVAL;
	}

	LOG_DBG("Setting channel %u", channel);
	st_802154_ral_set_channel(channel);

	stm32wba_802154_data.channel = channel;

	return 0;
}

static int stm32wba_802154_energy_scan_start(const struct device *dev,
					     uint16_t duration,
					     energy_scan_done_cb_t done_cb)
{
	int err = 0;
	st_802154_ral_error_t ret;
	st_802154_ral_scan_ed_metadata_t metadata;

	ARG_UNUSED(dev);

	LOG_DBG("Starting energy scan with duration: %u ms", duration);

	if (stm32wba_802154_data.energy_scan_done_cb == NULL) {
		stm32wba_802154_data.energy_scan_done_cb = done_cb;
		metadata.channel = stm32wba_802154_data.channel;
		ret = st_802154_ral_energy_detection(duration, &metadata);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Energy detection failed, device is busy");
			stm32wba_802154_data.energy_scan_done_cb = NULL;
			err = -EBUSY;
		}
	} else {
		LOG_ERR("Energy scan already in progress");
		err = -EALREADY;
	}

	return err;
}

static int stm32wba_802154_filter(const struct device *dev, bool set,
				  enum ieee802154_filter_type type,
				  const struct ieee802154_filter *filter)
{
	int err = 0;

	if (!set) {
		LOG_ERR("Filter unset, operation is not supported");
		return -ENOTSUP;
	}

	switch (type) {
	case IEEE802154_FILTER_TYPE_IEEE_ADDR:
		LOG_DBG("Setting extended address filter to "
			"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
			filter->ieee_addr[0], filter->ieee_addr[1], filter->ieee_addr[2],
			filter->ieee_addr[3], filter->ieee_addr[4], filter->ieee_addr[5],
			filter->ieee_addr[6], filter->ieee_addr[7]);
		st_802154_ral_extended_address_set(filter->ieee_addr);
		break;

	case IEEE802154_FILTER_TYPE_SHORT_ADDR:
		LOG_DBG("Setting short address filter to 0x%04x", filter->short_addr);
		st_802154_ral_short_address_set(filter->short_addr);
		break;

	case IEEE802154_FILTER_TYPE_PAN_ID:
		LOG_DBG("Setting PAN ID filter to 0x%04x", filter->pan_id);
		st_802154_ral_pan_id_set(filter->pan_id);
		break;

	default:
		LOG_ERR("Unsupported filter type: %u", type);
		err = -ENOTSUP;
		break;
	}

	return err;
}

static int stm32wba_802154_set_txpower(const struct device *dev, int16_t dbm)
{
	int err = 0;

	ARG_UNUSED(dev);

	if (!IN_RANGE(dbm, STM32WBA_PWR_MIN, STM32WBA_PWR_MAX)) {
		LOG_ERR("Invalid TX power: %d dBm (valid range: %d to %d dBm)",
			dbm, STM32WBA_PWR_MIN, STM32WBA_PWR_MAX);
		err = -EINVAL;
	} else {

		if (st_802154_ral_tx_power_set(dbm) != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Failed to set TX power: %d dBm", dbm);
			err = -EIO;
		} else {
			LOG_DBG("Setting TX power to %d dBm", dbm);
			stm32wba_802154_data.txpwr = dbm;
		}
	}

	return err;
}

static int handle_ack(struct stm32wba_802154_data_t *stm32wba_radio)
{
	uint8_t ack_len;
	struct net_pkt *ack_pkt;
	int err = 0;

	if (IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)) {
		ack_len = stm32wba_radio->ack_frame.length;
	} else {
		ack_len = stm32wba_radio->ack_frame.length - IEEE802154_FCS_LENGTH;
	}

	ack_pkt = net_pkt_rx_alloc_with_buffer(stm32wba_radio->iface, ack_len,
					       NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (ack_pkt == NULL) {
		LOG_ERR("No free packet available.");
		return -ENOMEM;
	}

	if (net_pkt_write(ack_pkt, stm32wba_radio->ack_frame.psdu, ack_len) < 0) {
		LOG_ERR("Failed to write to a packet.");
		err = -ENOMEM;
		goto free_net_ack;
	}

	net_pkt_set_ieee802154_lqi(ack_pkt, stm32wba_radio->ack_frame.lqi);
	net_pkt_set_ieee802154_rssi_dbm(ack_pkt, stm32wba_radio->ack_frame.rssi);

	net_pkt_cursor_init(ack_pkt);

	if (ieee802154_handle_ack(stm32wba_radio->iface, ack_pkt) != NET_OK) {
		LOG_WRN("ACK packet not handled - releasing.");
	} else {
		LOG_DBG("ACK packet received - sequence nb: %u",
			stm32wba_radio->ack_frame.psdu[2]);
	}

free_net_ack:
	net_pkt_unref(ack_pkt);

	return err;
}

static void stm32wba_802154_tx_started(const struct device *dev,
				       struct net_pkt *pkt,
				       struct net_buf *frag)
{
	ARG_UNUSED(pkt);

	if (stm32wba_802154_data.event_handler != NULL) {
		stm32wba_802154_data.event_handler(dev, IEEE802154_EVENT_TX_STARTED, frag);
	}
}

static st_802154_ral_error_t stm32wba_802154_transmit(struct net_pkt *pkt,
						      uint8_t *payload,
						      uint8_t payload_len,
						      bool cca)
{
	LOG_DBG("TX frame - sequence nb: %u, length: %u", payload[2], payload_len);

	st_802154_ral_transmit_metadata_t metadata = {
		.is_secured = net_pkt_ieee802154_frame_secured(pkt),
		.dynamic_data_is_set = net_pkt_ieee802154_mac_hdr_rdy(pkt),
		.cca = cca,
		.tx_power = stm32wba_802154_data.txpwr,
		.tx_channel = st_802154_ral_channel_get(),
		.is_retx = 0,/*net_pkt_ieee802154_frame_is_retx(pkt),*/
		.csl_present = 0,/*manage this when CSL feature is supported*/
#if defined(CONFIG_NET_L2_OPENTHREAD)
		.max_csma_backoffs = 4,
		.max_frame_retries = 0,
#else
		.max_csma_backoffs = stm32wba_802154_data.max_csma_backoffs,
		.max_frame_retries = stm32wba_802154_data.max_frame_retries,
#endif /* CONFIG_NET_L2_OPENTHREAD */
		.tx_delay = 0,
		.tx_delay_base_time = 0,
		.timestamp = 0,
		.ie_info_ptr = NULL,
		.aes_key_ptr = NULL,
		.rx_channel_after_tx_done = st_802154_ral_channel_get(),

	};

	return st_802154_ral_transmit(payload, payload_len, &metadata);
}

static int stm32wba_802154_tx(const struct device *dev,
			      enum ieee802154_tx_mode mode,
			      struct net_pkt *pkt,
			      struct net_buf *frag)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint8_t payload_len = frag->len + IEEE802154_FCS_LENGTH;
	uint8_t *payload = frag->data;
	st_802154_ral_error_t err;

	if (payload_len > IEEE802154_MTU + IEEE802154_FCS_LENGTH) {
		LOG_ERR("Payload too large: %d", payload_len);
		return -EMSGSIZE;
	}

	memcpy(stm32wba_802154_data.tx_psdu, payload, payload_len);
	stm32wba_802154_data.tx_psdu_len = payload_len;
	stm32wba_802154_data.tx_psdu_from_tx_done = false;
	stm32wba_tx_abort_on_reset = false;

	/* Reset semaphore in case ACK was received after timeout */
	k_sem_reset(&stm32wba_802154_data.tx_wait);

	stm32wba_tx_wait_pending = true;

	switch (mode) {
	case IEEE802154_TX_MODE_DIRECT:
	case IEEE802154_TX_MODE_CCA:
		err = stm32wba_802154_transmit(pkt,
					       stm32wba_802154_data.tx_psdu,
					       payload_len,
					       false);
		break;
#ifdef CONFIG_IEEE802154_STM32WBA_CSMA_CA_ENABLED
	case IEEE802154_TX_MODE_CSMA_CA:
		err = stm32wba_802154_transmit(pkt,
					       stm32wba_802154_data.tx_psdu,
					       payload_len,
					       true);
		break;
#endif
	default:
		LOG_ERR("TX mode %d not supported", mode);
		return -ENOTSUP;
	}

	if (err != ST_802154_RAL_ERROR_NONE) {
		stm32wba_tx_wait_pending = false;
		LOG_ERR("Cannot send frame");
		return -EIO;
	}

	stm32wba_802154_tx_started(dev, pkt, frag);

	/* Wait for the callback from the radio driver. */
	k_sem_take(&stm32wba_802154_data.tx_wait, K_FOREVER);

	stm32wba_tx_wait_pending = false;

	/* Propagate tx_done frame updates whenever callback provides frame bytes. */
	if (stm32wba_802154_data.tx_psdu_from_tx_done &&
	    (stm32wba_802154_data.tx_psdu_len <= payload_len)) {
		memcpy(payload, stm32wba_802154_data.tx_psdu, stm32wba_802154_data.tx_psdu_len);
	}

	LOG_DBG("Transmit done, result: %d", stm32wba_802154_data.tx_result);

	net_pkt_set_ieee802154_frame_secured(pkt, stm32wba_802154_data.tx_frame_is_secured);
	net_pkt_set_ieee802154_mac_hdr_rdy(pkt, stm32wba_802154_data.tx_frame_mac_hdr_rdy);

	switch (stm32wba_802154_data.tx_result) {
	case ST_802154_RAL_ERROR_NONE:
		if (stm32wba_802154_data.ack_frame.psdu == NULL) {
			/* No ACK was requested. */
			return 0;
		}
		/* Handle ACK packet. */
		return handle_ack(&stm32wba_802154_data);
	case ST_802154_RAL_ERROR_NO_BUFS:
		return -ENOBUFS;
	case ST_802154_RAL_ERROR_CHANNEL_ACCESS_FAILURE:
	case ST_802154_RAL_ERROR_INVALID_STATE:
		return -EBUSY;
	case ST_802154_RAL_ERROR_NO_ACK:
		return -ENOMSG;
	case ST_802154_RAL_ERROR_ABORT:
	default:
		return -EIO;
	}
}

static net_time_t stm32wba_802154_get_time(const struct device *dev)
{
	ARG_UNUSED(dev);

	return (net_time_t)st_802154_ral_time_get() * NSEC_PER_USEC;
}

static uint8_t stm32wba_802154_get_acc(const struct device *dev)
{
	ARG_UNUSED(dev);

	return CONFIG_IEEE802154_STM32WBA_DELAY_TRX_ACC;
}

static int stm32wba_802154_start(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Set Channel */
	st_802154_ral_set_channel(stm32wba_802154_data.channel);

	st_802154_ral_tx_power_set(stm32wba_802154_data.txpwr);

	/* Configure continuous reception mode */
	st_802154_ral_set_continuous_reception(stm32wba_802154_data.rx_on_when_idle);

	/* Set the radio in Receive State */
	if (st_802154_ral_receive(stm32wba_802154_data.channel) != ST_802154_RAL_ERROR_NONE) {
		LOG_ERR("Failed to enter receive state");
		return -EIO;
	}

	LOG_DBG("802.15.4 radio started on channel: %u",
		st_802154_ral_channel_get());

	return 0;
}

static int stm32wba_802154_stop(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Disable continuous reception mode */
	st_802154_ral_set_continuous_reception(false);

	/* Set the radio in Sleep state */
	if (st_802154_ral_sleep() != ST_802154_RAL_ERROR_NONE) {
		LOG_ERR("Error while stopping radio");
		return -EIO;
	}

	LOG_DBG("802.15.4 radio stopped");

	return 0;
}

static int stm32wba_802154_driver_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Initialization of the thread dedicated to Link Layer Controller IP */
	stm32wba_ll_ctlr_thread_init();

	k_fifo_init(&stm32wba_802154_data.rx_fifo);
	k_sem_init(&stm32wba_802154_data.tx_wait, 0, 1);
	k_sem_init(&stm32wba_802154_data.cca_wait, 0, 1);

	k_thread_create(&stm32wba_802154_data.rx_thread, stm32wba_802154_data.rx_stack,
			CONFIG_IEEE802154_STM32WBA_RX_STACK_SIZE,
			stm32wba_802154_rx_thread, &stm32wba_802154_data, NULL, NULL,
			K_PRIO_COOP(2), 0, K_NO_WAIT);

	k_thread_name_set(&stm32wba_802154_data.rx_thread, "stm32wba_rx");

	LOG_DBG("STM32WBA 802.15.4 radio initialized");

	return 0;
}

static void stm32wba_802154_iface_init(struct net_if *iface)
{
	static struct st_802154_ral_cbk_dispatch_tbl ll_cbk_dispatch_tbl = {
		.st_802154_ral_cbk_ed_scan_done = stm32wba_802154_energy_scan_done,
		.st_802154_ral_cbk_tx_done = stm32wba_802154_transmit_done,
		.st_802154_ral_cbk_rx_done = stm32wba_802154_receive_done,
		.st_802154_ral_cbk_cca_done = stm32wba_802154_cca_done,
		.st_802154_ral_cbk_tx_ack_started = stm32wba_802154_tx_ack_started,
		.st_802154_ral_cbk_tx_started = stm32wba_802154_cbk_tx_started,
	};

	link_layer_register_isr();
#if defined(CONFIG_BT_STM32WBA)
	if (bt_ble_ctlr_init() != 0) {
		return;
	}
#endif

#if defined(CONFIG_NET_L2_OPENTHREAD)
	st_802154_ral_set_config_lib_params(1, 0, 0);
#else
	st_802154_ral_set_config_lib_params(0, 1, 0);
#endif /* CONFIG_NET_L2_OPENTHREAD */
	st_802154_ral_init();
	st_802154_ral_promiscuous_set(false);
#if !defined(CONFIG_NET_L2_CUSTOM_IEEE802154_STM32WBA) && !defined(CONFIG_NET_L2_OPENTHREAD)
	stm32wba_802154_data.rx_on_when_idle = true;
#else
	stm32wba_802154_data.rx_on_when_idle = false;
#endif /* CONFIG_NET_L2_CUSTOM_IEEE802154_STM32WBA && CONFIG_NET_L2_OPENTHREAD */
	st_802154_ral_set_continuous_reception(stm32wba_802154_data.rx_on_when_idle);

	stm32wba_802154_data.channel = 0;
#if !defined(CONFIG_NET_L2_CUSTOM_IEEE802154_STM32WBA)
	ll_sys_thread_init();
	/* Intentionally discard the return values */
	(void)st_802154_ral_set_max_csma_backoff(MAX_CSMA_BACKOFF);
	(void)st_802154_ral_set_max_frame_retries(MAX_FRAME_RETRY);
	(void)st_802154_ral_set_cca_energy_detect_threshold(CCA_THRESHOLD);

	stm32wba_802154_data.max_csma_backoffs = MAX_CSMA_BACKOFF;
	stm32wba_802154_data.max_frame_retries = MAX_FRAME_RETRY;
#endif
	st_802154_ral_call_back_funcs_init(&ll_cbk_dispatch_tbl);

	stm32wba_802154_get_eui64(stm32wba_802154_data.mac);
	net_if_set_link_addr(iface, stm32wba_802154_data.mac,
				sizeof(stm32wba_802154_data.mac), NET_LINK_IEEE802154);

	stm32wba_802154_data.iface = iface;

	ieee802154_init(iface);

#if defined(CONFIG_NET_L2_CUSTOM_IEEE802154_STM32WBA)
	ll_sys_mac_cntrl_init();
#endif
}

static int stm32wba_802154_set_ack_fpb(const struct ieee802154_config *config)
{
	int err = 0;
	st_802154_ral_error_t ret;

	if (config->ack_fpb.extended) {
		ret = st_802154_ral_pending_bit_for_ext_addr_set(
							(const uint8_t *)config->ack_fpb.addr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Failed to set ACK_FPB for extended address: "
				"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
				config->ack_fpb.addr[0], config->ack_fpb.addr[1],
				config->ack_fpb.addr[2], config->ack_fpb.addr[3],
				config->ack_fpb.addr[4], config->ack_fpb.addr[5],
				config->ack_fpb.addr[6], config->ack_fpb.addr[7]);
			err = -ENOMEM;
		} else {
			LOG_DBG("Set ACK_FPB for extended address: "
				"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
				config->ack_fpb.addr[0], config->ack_fpb.addr[1],
				config->ack_fpb.addr[2], config->ack_fpb.addr[3],
				config->ack_fpb.addr[4], config->ack_fpb.addr[5],
				config->ack_fpb.addr[6], config->ack_fpb.addr[7]);
		}
	} else {
		uint16_t short_addr = (uint16_t)config->ack_fpb.addr[0] |
				      (uint16_t)(config->ack_fpb.addr[1] << 8);

		ret = st_802154_ral_pending_bit_for_short_addr_set(short_addr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Failed to set ACK_FPB for short address: 0x%02X%02X",
				config->ack_fpb.addr[1],
				config->ack_fpb.addr[0]);
			err = -ENOMEM;
		} else {
			LOG_DBG("Set ACK_FPB for short address: 0x%02X%02X",
				config->ack_fpb.addr[1],
				config->ack_fpb.addr[0]);
		}
	}
	return err;
}

static int stm32wba_802154_clear_ack_fpb(const struct ieee802154_config *config)
{
	int err = 0;
	st_802154_ral_error_t ret;

	if (config->ack_fpb.extended) {
		ret = st_802154_ral_pending_bit_for_ext_addr_clear(
						(const uint8_t *)config->ack_fpb.addr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Failed to clear ACK_FPB for extended address: "
				"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
				config->ack_fpb.addr[0], config->ack_fpb.addr[1],
				config->ack_fpb.addr[2], config->ack_fpb.addr[3],
				config->ack_fpb.addr[4], config->ack_fpb.addr[5],
				config->ack_fpb.addr[6], config->ack_fpb.addr[7]);
			err = -ENOENT;
		} else {
			LOG_DBG("Clear ACK_FPB for extended address: "
				"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
				config->ack_fpb.addr[0], config->ack_fpb.addr[1],
				config->ack_fpb.addr[2], config->ack_fpb.addr[3],
				config->ack_fpb.addr[4], config->ack_fpb.addr[5],
				config->ack_fpb.addr[6], config->ack_fpb.addr[7]);
		}
	} else {
		uint16_t short_addr = (uint16_t)config->ack_fpb.addr[0] |
				     (uint16_t)(config->ack_fpb.addr[1] << 8);

		ret = st_802154_ral_pending_bit_for_short_addr_clear(short_addr);
		if (ret != ST_802154_RAL_ERROR_NONE) {
			LOG_ERR("Failed to clear ACK_FPB for short address: 0x%02X%02X",
				config->ack_fpb.addr[1],
				config->ack_fpb.addr[0]);
			err = -ENOENT;
		} else {
			LOG_DBG("Clear ACK_FPB for short address: 0x%02X%02X",
				config->ack_fpb.addr[1],
				config->ack_fpb.addr[0]);
		}
	}
	return err;
}

static int stm32wba_802154_clear_all_ack_fpb(const struct ieee802154_config *config)
{
	if (config->ack_fpb.extended) {
		st_802154_ral_pending_bit_for_ext_addr_reset();
		LOG_DBG("Clear ACK_FPB for all extended addresses");
	} else {
		st_802154_ral_pending_bit_for_short_addr_reset();
		LOG_DBG("Clear ACK_FPB for all short addresses");
	}
	return 0;
}

static int stm32wba_802154_configure_ack_fpb(const struct ieee802154_config *config)
{
	int ret;

	if (config->ack_fpb.enabled) {
		/* Set ACK pending bit for an addr (short or extended) */
		ret = stm32wba_802154_set_ack_fpb(config);
	} else if (config->ack_fpb.addr != NULL) {
		/* Clear ACK pending bit for an addr (short or extended) */
		ret = stm32wba_802154_clear_ack_fpb(config);
	} else {
		/* Clear all ACK pending bit for addr (short or extended) */
		ret = stm32wba_802154_clear_all_ack_fpb(config);
	}

	return ret;
}

#if (SUPPORT_RADIO_SECURITY_OT_1_2 == 1)

static void stm32wba_802154_configure_mac_key(struct ieee802154_key *mac_keys)
{
	uint8_t aPrevKey[STM32WBA_MAC_KEY_SIZE] = {0};
	uint8_t aCurrKey[STM32WBA_MAC_KEY_SIZE] = {0};
	uint8_t aNextKey[STM32WBA_MAC_KEY_SIZE] = {0};
	uint8_t aKeyIdMode = 0;
	uint8_t aKeyId = 0;
	uint8_t *keys[] = {aPrevKey, aCurrKey, aNextKey};

	for (uint8_t i = 0; i < STM32WBA_MAC_KEYS_ENTRIES_MAX; mac_keys++, i++) {

		if (mac_keys->key_value == NULL) {
			break;
		}

		if (i == STM32WBA_MAC_KEY_CURR_INDEX) {
			aKeyIdMode = mac_keys->key_id_mode;
			aKeyId = *(mac_keys->key_id);
		}
		memcpy(keys[i], mac_keys->key_value, STM32WBA_MAC_KEY_SIZE);
	}

	st_802154_ral_set_mac_key(aKeyIdMode,
				  aKeyId,
				  aPrevKey,
				  0,
				  aCurrKey,
				  0,
				  aNextKey,
				  0,
				  ST_802154_RAL_KEY_TYPE_LITERAL_KEY);
}
#endif /* SUPPORT_RADIO_SECURITY_OT_1_2 */

static int stm32wba_802154_configure(const struct device *dev,
				     enum ieee802154_config_type type,
				     const struct ieee802154_config *config)
{
	int ret = 0;

	ARG_UNUSED(dev);

	switch (type) {
	case IEEE802154_CONFIG_AUTO_ACK_FPB:
		LOG_DBG("Setting AUTO_ACK_FPB: enabled = %d", config->auto_ack_fpb.enabled);
		st_802154_ral_auto_pending_bit_set(config->auto_ack_fpb.enabled);
		break;

	case IEEE802154_CONFIG_ACK_FPB:
		ret = stm32wba_802154_configure_ack_fpb(config);
		break;

	case IEEE802154_CONFIG_PAN_COORDINATOR:
		LOG_DBG("Setting PAN_COORDINATOR: %d", config->pan_coordinator);
		st_802154_ral_pan_coord_set(config->pan_coordinator);
		break;

	case IEEE802154_CONFIG_PROMISCUOUS:
		LOG_DBG("Setting PROMISCUOUS mode: %d", config->promiscuous);
		st_802154_ral_promiscuous_set(config->promiscuous);
		break;

	case IEEE802154_CONFIG_EVENT_HANDLER:
		LOG_DBG("Setting EVENT_HANDLER");
		stm32wba_802154_data.event_handler = config->event_handler;
		break;

	case IEEE802154_CONFIG_RX_ON_WHEN_IDLE:
		LOG_DBG("Setting IEEE802154_CONFIG_RX_ON_WHEN_IDLE: enabled = %d",
			config->rx_on_when_idle);
		stm32wba_802154_data.rx_on_when_idle = config->rx_on_when_idle;
		st_802154_ral_set_continuous_reception(config->rx_on_when_idle);
		break;
#ifdef CONFIG_IEEE802154_STM32WBA_CSMA_CA_ENABLED
	case IEEE802154_CONFIG_CSMA_CA_BACKOFFS:
		LOG_DBG("Setting MAX_CSMA_BACKOFF: %u", config->csma_ca_backoffs);
		stm32wba_802154_data.max_csma_backoffs = config->csma_ca_backoffs;
		st_802154_ral_set_max_csma_backoff(config->csma_ca_backoffs);
		break;
#endif
#if (SUPPORT_RADIO_SECURITY_OT_1_2 == 1)
	case IEEE802154_CONFIG_FRAME_COUNTER_IF_LARGER:
		st_802154_ral_set_mac_frame_counter_if_larger(config->frame_counter);
		break;

	case IEEE802154_CONFIG_FRAME_COUNTER:
		st_802154_ral_set_mac_frame_counter(config->frame_counter);
		break;

	case IEEE802154_CONFIG_MAC_KEYS:
		stm32wba_802154_configure_mac_key(config->mac_keys);
		break;
#endif
	default:
#if defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
		ret = stm32wba_802154_configure_extended(
					(enum ieee802154_stm32wba_config_type)type,
					(const struct ieee802154_stm32wba_config *)config);
#else
		LOG_ERR("Unsupported configuration type: %d", type);
		ret = -EINVAL;
#endif
	}

	return ret;
}

static int stm32wba_802154_attr_get(const struct device *dev,
				    enum ieee802154_attr attr,
				    struct ieee802154_attr_value *value)
{
	ARG_UNUSED(dev);

	if (ieee802154_attr_get_channel_page_and_range(
			attr, IEEE802154_ATTR_PHY_CHANNEL_PAGE_ZERO_OQPSK_2450_BPSK_868_915,
			&drv_attr.phy_supported_channels, value) == 0) {
		LOG_DBG("Attribute successfully retrieved for channel page and range");
		return 0;
	}

#if defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
	return stm32wba_802154_attr_get_extended((enum ieee802154_stm32wba_attr)attr,
					  (struct ieee802154_stm32wba_attr_value *)value);
#else
	LOG_ERR("Unsupported attribute: %u", attr);
	return -ENOENT;
#endif
}

/* WBA radio driver callbacks */

static void stm32wba_802154_receive_done(uint8_t *p_buffer,
					 st_802154_ral_receive_done_metadata_t *p_metadata)
{
	if ((p_buffer == NULL) || (p_metadata->error != ST_802154_RAL_ERROR_NONE)) {
		stm32wba_802154_receive_failed(p_metadata->error);
		return;
	}

	for (uint32_t i = 0; i < ARRAY_SIZE(stm32wba_802154_data.rx_frames); i++) {
		if (stm32wba_802154_data.rx_frames[i].psdu != NULL) {
			continue;
		}

		stm32wba_802154_data.rx_frames[i].psdu = p_buffer;
		stm32wba_802154_data.rx_frames[i].length = p_metadata->length;
		stm32wba_802154_data.rx_frames[i].rssi = p_metadata->power;
		stm32wba_802154_data.rx_frames[i].lqi = p_metadata->lqi;
		stm32wba_802154_data.rx_frames[i].time = p_metadata->time;
		stm32wba_802154_data.rx_frames[i].ack_fpb = p_metadata->acked_with_frame_pending;
		stm32wba_802154_data.rx_frames[i].ack_seb = p_metadata->acked_with_sec_enh_ack;
		stm32wba_802154_data.last_frame_ack_fpb = false;
		stm32wba_802154_data.last_frame_ack_seb = false;

		k_fifo_put(&stm32wba_802154_data.rx_fifo, &stm32wba_802154_data.rx_frames[i]);

		return;
	}

	LOG_ERR("Not enough RX frames allocated for 802.15.4 driver");
}

void stm32wba_802154_tx_ack_started(bool ack_fpb, bool ack_seb)
{
	stm32wba_802154_data.last_frame_ack_fpb = ack_fpb;
	stm32wba_802154_data.last_frame_ack_seb = ack_seb;
}

void stm32wba_802154_cbk_tx_started(uint64_t a_Timestamp)
{

}

static void stm32wba_802154_transmit_done(
				uint8_t *p_frame,
				st_802154_ral_error_t error,
				const st_802154_ral_transmit_done_metadata_t *p_metadata)
{
	ARG_UNUSED(p_frame);

	/* Ignore stale completion after reset, or completion with no active waiter. */
	if (stm32wba_tx_abort_on_reset || !stm32wba_tx_wait_pending) {
		return;
	}

	if (p_frame != NULL) {
		memcpy(stm32wba_802154_data.tx_psdu, p_frame, stm32wba_802154_data.tx_psdu_len);
		stm32wba_802154_data.tx_psdu_from_tx_done = true;
	} else {
		stm32wba_802154_data.tx_psdu_from_tx_done = false;
	}

	stm32wba_802154_data.tx_result = error;
	stm32wba_802154_data.tx_frame_is_secured = p_metadata->is_secured;
	stm32wba_802154_data.tx_frame_mac_hdr_rdy = p_metadata->dynamic_data_is_set;
	stm32wba_802154_data.ack_frame.length = p_metadata->length;

	if (stm32wba_802154_data.ack_frame.length != 0) {
		stm32wba_802154_data.ack_frame.psdu = p_metadata->ack_ptr;
		stm32wba_802154_data.ack_frame.rssi = p_metadata->power;
		stm32wba_802154_data.ack_frame.lqi = p_metadata->lqi;
	} else {
		stm32wba_802154_data.ack_frame.psdu = NULL;
		stm32wba_802154_data.ack_frame.rssi = 0;
		stm32wba_802154_data.ack_frame.lqi = 0;
	}

	k_sem_give(&stm32wba_802154_data.tx_wait);
}

static void stm32wba_802154_cca_done(uint8_t error)
{
	if (error == 0) {
		stm32wba_802154_data.channel_free = true;
	}

	k_sem_give(&stm32wba_802154_data.cca_wait);
}

static int8_t stm32wba_802154_convert_ed_to_rssi(uint8_t ed_result)
{
	int8_t rssi_result;

	if (ed_result == 0xFF) {
		/*  Max dBm */
		rssi_result = DEFAULT_MAX_ED;
	} else if (ed_result == 0) {
		/* Min dBm */
		rssi_result = DEFAULT_MIN_ED;
	} else {
		rssi_result = (((uint32_t)(ed_result * 5) >> 5) + DEFAULT_MIN_ED);
	}

	return rssi_result;
}

static void stm32wba_802154_energy_scan_done(int8_t ed_result)
{
	if (stm32wba_802154_data.energy_scan_done_cb != NULL) {
		energy_scan_done_cb_t callback = stm32wba_802154_data.energy_scan_done_cb;
		int8_t rssi_result;

		/* Convert the normalized energy detected in dBm */
		rssi_result = stm32wba_802154_convert_ed_to_rssi((uint8_t)ed_result);

		stm32wba_802154_data.energy_scan_done_cb = NULL;
		callback(stm32wba_802154_get_device(), rssi_result);
	}
}

#ifdef CONFIG_PM_DEVICE
static int radio_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	static const struct stm32_pclken radio_clk[] =
		STM32_DT_CLOCKS(DT_PARENT(DT_DRV_INST(0)));
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		if (clock_control_on(clk, (clock_control_subsys_t) &radio_clk[0]) != 0) {
			LOG_ERR("clock op failed");
			return -EIO;
		}
#if defined(CONFIG_PM_S2RAM)
		stm32wba_radio_pm_resume();
#endif /* CONFIG_PM_S2RAM */
		LINKLAYER_PLAT_NotifyWFIExit();
		break;
	case PM_DEVICE_ACTION_SUSPEND:
#if defined(CONFIG_PM_S2RAM)
		stm32wba_radio_pm_suspend();
#endif /* CONFIG_PM_S2RAM */
		LINKLAYER_PLAT_NotifyWFIEnter();
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

PM_DEVICE_DT_INST_DEFINE(0, radio_pm_action);
#endif /* CONFIG_PM_DEVICE */

static DEVICE_API(ieee802154_radio, stm32wba_802154_radio_api) = {
	.iface_api.init = stm32wba_802154_iface_init,
	.get_capabilities = stm32wba_802154_get_capabilities,
	.cca = stm32wba_802154_cca,
	.set_channel = stm32wba_802154_set_channel,
	.filter = stm32wba_802154_filter,
	.set_txpower = stm32wba_802154_set_txpower,
	.start = stm32wba_802154_start,
	.stop = stm32wba_802154_stop,
	.tx = stm32wba_802154_tx,
	.ed_scan = stm32wba_802154_energy_scan_start,
	.get_time = stm32wba_802154_get_time,
	.get_sch_acc = stm32wba_802154_get_acc,
	.configure = stm32wba_802154_configure,
	.attr_get = stm32wba_802154_attr_get,
};

#if defined(CONFIG_NET_L2_IEEE802154)
#define L2		IEEE802154_L2
#define L2_CTX_TYPE	NET_L2_GET_CTX_TYPE(IEEE802154_L2)
#define MTU		IEEE802154_MTU
#elif defined(CONFIG_NET_L2_OPENTHREAD)
#define L2		OPENTHREAD_L2
#define L2_CTX_TYPE	NET_L2_GET_CTX_TYPE(OPENTHREAD_L2)
#define MTU		1280
#elif defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
#define L2		CUSTOM_IEEE802154_L2
#define L2_CTX_TYPE	NET_L2_GET_CTX_TYPE(CUSTOM_IEEE802154_L2)
#define MTU		CONFIG_NET_L2_CUSTOM_IEEE802154_MTU
#endif

#if defined(CONFIG_NET_L2_PHY_IEEE802154)
NET_DEVICE_DT_INST_DEFINE(0,
			  stm32wba_802154_driver_init,
			  PM_DEVICE_DT_INST_GET(0),
			  &stm32wba_802154_data,
			  NULL,
			  CONFIG_IEEE802154_STM32WBA_INIT_PRIO,
			  &stm32wba_802154_radio_api,
			  L2,
			  L2_CTX_TYPE,
			  MTU);
#else
DEVICE_DT_INST_DEFINE(0,
		      stm32wba_802154_driver_init,
		      PM_DEVICE_DT_INST_GET(0),
		      &stm32wba_802154_data,
		      NULL,
		      POST_KERNEL,
		      CONFIG_IEEE802154_STM32WBA_INIT_PRIO,
		      &stm32wba_802154_radio_api);
#endif
