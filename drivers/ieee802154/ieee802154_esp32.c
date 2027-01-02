/*
 * Copyright (c) 2024 A Labs GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_ieee802154

#define LOG_MODULE_NAME ieee802154_esp32
#if defined(CONFIG_IEEE802154_DRIVER_LOG_LEVEL)
#define LOG_LEVEL CONFIG_IEEE802154_DRIVER_LOG_LEVEL
#else
#define LOG_LEVEL LOG_LEVEL_NONE
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/debug/stack.h>

#include <soc.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>

#if defined(CONFIG_NET_L2_OPENTHREAD)
#include <zephyr/net/openthread.h>
#include <zephyr/net/ieee802154_radio_openthread.h>
#endif

#include <zephyr/sys/byteorder.h>
#include <string.h>
#include <zephyr/random/random.h>

#include <zephyr/net/ieee802154_radio.h>
#include <zephyr/irq.h>

#include <zephyr/pm/policy.h>

#include "ieee802154_esp32.h"
#include <esp_ieee802154.h>
#include <esp_ieee802154_dev.h>
#include <esp_timer.h>
#include <esp_mac.h>

#define IEEE802154_ESP32_TX_TIMEOUT_MS (100)

struct ieee802154_esp32_rx_msg {
	/* PHR at [0], PSDU bytes follow (length per PHR, max IEEE802154_MAX_PHY_PACKET_SIZE). */
	uint8_t frame[IEEE802154_MAX_PHY_PACKET_SIZE + 1U];
	esp_ieee802154_frame_info_t info;
};

static struct ieee802154_esp32_data esp32_data;

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
static void esp32_ieee802154_pm_policy_state_lock_get(const struct device *dev)
{
	struct ieee802154_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	if (!data->pm_lock_held) {
		data->pm_lock_held = true;
		pm_policy_state_all_lock_get();
	}

	irq_unlock(key);
}

static void esp32_ieee802154_pm_policy_state_lock_put(const struct device *dev)
{
	struct ieee802154_esp32_data *data = dev->data;
	unsigned int key = irq_lock();

	if (data->pm_lock_held) {
		data->pm_lock_held = false;
		pm_policy_state_all_lock_put();
	}

	irq_unlock(key);
}

static void esp32_ieee802154_pm_policy_update(const struct device *dev)
{
	struct ieee802154_esp32_data *data = dev->data;

	/* Hold the PM lock while OpenThread is not attached. */
	if (data->iface != NULL && net_if_is_dormant(data->iface)) {
		esp32_ieee802154_pm_policy_state_lock_get(dev);
		(void)k_work_cancel_delayable(&data->pm_work);
		return;
	}

	if (esp_ieee802154_get_state() == ESP_IEEE802154_RADIO_SLEEP) {
		esp32_ieee802154_pm_policy_state_lock_put(dev);
		(void)k_work_cancel_delayable(&data->pm_work);
	} else {
		esp32_ieee802154_pm_policy_state_lock_get(dev);
	}
}

/*
 * HAL may call ieee802154_sleep() from next_operation() at the end of the MAC
 * ISR, after receive_done / transmit_done return. Defer the lock update to
 * thread context so esp_ieee802154_get_state() reflects the final state.
 */
static void esp32_ieee802154_pm_schedule_update(void)
{
	if (!k_work_delayable_is_pending(&esp32_data.pm_work)) {
		(void)k_work_schedule(&esp32_data.pm_work, K_NO_WAIT);
	}
}

static void esp32_ieee802154_pm_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	esp32_ieee802154_pm_policy_update(DEVICE_DT_INST_GET(0));
}

#endif /* CONFIG_IEEE802154_ESP32_SLEEP_ENABLE */

K_MSGQ_DEFINE_STATIC_TYPE(ieee802154_esp32_rx_msgq, struct ieee802154_esp32_rx_msg,
			  CONFIG_IEEE802154_ESP32_RX_BUFFER_SIZE);

static void ieee802154_esp32_rx_deliver(const struct ieee802154_esp32_rx_msg *rx)
{
	struct ieee802154_esp32_data *data = &esp32_data;
	struct net_pkt *pkt;
	const uint8_t *raw = rx->frame;
	const esp_ieee802154_frame_info_t *frame_info = &rx->info;
	const uint8_t *payload;
	uint8_t len;
	int err;

#ifndef CONFIG_IEEE802154_RAW_MODE
	if (data->iface == NULL) {
		return;
	}
#endif

	/* The ESP-IDF HAL handles FCS already and drops frames with bad checksum. The checksum at
	 * the end of a valid frame is replaced with RSSI and LQI values.
	 * Zephyr L2 expects only valid frames, so checksum is not needed for a re-check.
	 */
	/* raw[0] is the PHR; reject a length that cannot hold the FCS before
	 * subtracting it.
	 */
	if (raw[0] < IEEE802154_FCS_LENGTH) {
		LOG_ERR("Invalid frame length %u", raw[0]);
		return;
	}

	if (IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)) {
		len = raw[0];
	} else {
		len = raw[0] - IEEE802154_FCS_LENGTH;
	}

#ifdef CONFIG_NET_BUF_DATA_SIZE
	if (len > CONFIG_NET_BUF_DATA_SIZE) {
		LOG_ERR("Frame too long: %u", len);
		return;
	}
#endif

	payload = raw + 1;

	LOG_HEXDUMP_DBG(payload, len, "RX buffer:");

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (!pkt) {
		LOG_ERR("No pkt available");
		return;
	}

	err = net_pkt_write(pkt, payload, len);
	if (err != 0) {
		LOG_ERR("Failed to write to a packet: %d", err);
		net_pkt_unref(pkt);
		return;
	}

	net_pkt_set_ieee802154_lqi(pkt, frame_info->lqi);
	net_pkt_set_ieee802154_rssi_dbm(pkt, frame_info->rssi);
	net_pkt_set_ieee802154_ack_fpb(pkt, frame_info->pending);
#if defined(CONFIG_NET_PKT_TIMESTAMP)
	net_pkt_set_timestamp_ns(pkt, frame_info->timestamp * NSEC_PER_USEC);
#endif

	err = net_recv_data(data->iface, pkt);
	if (err != 0) {
		LOG_ERR("RCV Packet dropped by NET stack: %d", err);
		net_pkt_unref(pkt);
	}
}

static void ieee802154_esp32_rx_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct ieee802154_esp32_rx_msg rx;

	for (;;) {
		k_msgq_get(&ieee802154_esp32_rx_msgq, &rx, K_FOREVER);
		ieee802154_esp32_rx_deliver(&rx);
	}
}

K_KERNEL_THREAD_DEFINE(ieee802154_esp32_rx, CONFIG_IEEE802154_ESP32_RX_STACK_SIZE,
		       ieee802154_esp32_rx_thread_fn, NULL, NULL, NULL,
		       K_PRIO_PREEMPT(CONFIG_IEEE802154_ESP32_RX_THREAD_PRIORITY), 0, 0);

/* Override weak function in components/ieee802154/esp_ieee802154.c */
void IRAM_ATTR esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *frame_info)
{
	struct ieee802154_esp32_rx_msg msg = {0};
	uint8_t phr_len = frame[0];

	if (phr_len > IEEE802154_MAX_PHY_PACKET_SIZE) {
		goto done;
	}

	memcpy(msg.frame, frame, (size_t)phr_len + 1U);
	msg.info = *frame_info;

	if (k_msgq_put(&ieee802154_esp32_rx_msgq, &msg, K_NO_WAIT) != 0) {
		LOG_ERR("RX queue full, frame dropped");
	}

done:
	esp_ieee802154_receive_handle_done(frame);

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_schedule_update();
#endif
}

static enum ieee802154_hw_caps esp32_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Espressif 802.15.4 MAC (ESP32-H2, ESP32-C6, ESP32-C5):
	 * HW FCS, frame filter, promiscuous mode, CSMA/CA, HW TX/RX ACK,
	 * energy detect, Rx-on-when-idle.
	 *
	 * Not advertised until driver support is complete:
	 * TXTIME, RXTIME (CSL), TX_SEC, RETRANSMISSION, SELECTIVE_TXCHANNEL.
	 */
	enum ieee802154_hw_caps caps = IEEE802154_HW_FCS | IEEE802154_HW_FILTER |
				       IEEE802154_HW_PROMISC | IEEE802154_HW_CSMA |
				       IEEE802154_HW_TX_RX_ACK | IEEE802154_HW_RX_TX_ACK |
				       IEEE802154_HW_ENERGY_SCAN;

	/*
	 * Do not advertise Rx-on-when-idle when 802.15.4 light sleep is on.
	 * That capability lets the radio interrupt turn the receiver on or off
	 * after each frame, and that switching prevents a reliable attach.
	 * Omitting it leaves Sleep/Receive to OpenThread.
	 */
	if (!IS_ENABLED(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)) {
		caps |= IEEE802154_RX_ON_WHEN_IDLE;
	}

	return caps;
}

/* override weak function in components/ieee802154/esp_ieee802154.c of ESP-IDF */
void IRAM_ATTR esp_ieee802154_cca_done(bool channel_free)
{
	esp32_data.channel_free = channel_free;
	k_sem_give(&esp32_data.cca_wait);
}

static int esp32_cca(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct ieee802154_esp32_data *data = dev->data;
	int err;

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_state_lock_get(dev);
#endif

	if (ieee802154_cca() != 0) {
		LOG_DBG("CCA failed");
#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
		esp32_ieee802154_pm_policy_update(dev);
#endif
		return -EBUSY;
	}

	err = k_sem_take(&data->cca_wait, K_MSEC(1000));
	if (err == -EAGAIN) {
		LOG_DBG("CCA timed out");
#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
		esp32_ieee802154_pm_policy_update(dev);
#endif
		return -EIO;
	}

	LOG_DBG("Channel free? %d", data->channel_free);

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif

	return data->channel_free ? 0 : -EBUSY;
}

static int esp32_set_channel(const struct device *dev, uint16_t channel)
{
	int err;

	ARG_UNUSED(dev);

	LOG_DBG("Channel: %u", channel);

	if (channel > 26) {
		return -EINVAL;
	} else if (channel < 11) {
		return -ENOTSUP;
	}

	err = esp_ieee802154_set_channel(channel);

	return err == 0 ? 0 : -EIO;
}

static int esp32_filter(const struct device *dev, bool set, enum ieee802154_filter_type type,
			const struct ieee802154_filter *filter)
{
	int err;

	LOG_DBG("Applying filter %u", type);

	if (!set) {
		return -ENOTSUP;
	}

	switch (type) {
	case IEEE802154_FILTER_TYPE_IEEE_ADDR:
		err = esp_ieee802154_set_extended_address(filter->ieee_addr);
		break;
	case IEEE802154_FILTER_TYPE_SHORT_ADDR:
		err = esp_ieee802154_set_short_address(filter->short_addr);
		break;
	case IEEE802154_FILTER_TYPE_PAN_ID:
		err = esp_ieee802154_set_panid(filter->pan_id);
		break;
	default:
		return -ENOTSUP;
	}

	return err == 0 ? 0 : -EIO;
}

static int esp32_set_txpower(const struct device *dev, int16_t dbm)
{
	int err;

	ARG_UNUSED(dev);

	LOG_DBG("TX power: %u dBm", dbm);

	if (dbm > CONFIG_ESP32_PHY_MAX_TX_POWER) {
		return -EINVAL;
	}

	err = esp_ieee802154_set_txpower(dbm);

	return err == 0 ? 0 : -EIO;
}

static int handle_ack(struct ieee802154_esp32_data *data)
{
	uint8_t ack_len;
	struct net_pkt *ack_pkt;
	int err = 0;

	if (data->ack_frame == NULL || data->ack_frame_info == NULL) {
		/* no ACK received, nothing to do */
		return 0;
	}

	if (!IS_ENABLED(CONFIG_NET_L2_PHY_IEEE802154)) {
		goto free_esp_ack;
	}

	if (IS_ENABLED(CONFIG_IEEE802154_L2_PKT_INCL_FCS)) {
		ack_len = data->ack_frame[0];
	} else {
		ack_len = data->ack_frame[0] - IEEE802154_FCS_LENGTH;
	}

	ack_pkt = net_pkt_rx_alloc_with_buffer(data->iface, ack_len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (!ack_pkt) {
		LOG_ERR("No free packet available.");
		err = -ENOMEM;
		goto free_esp_ack;
	}

	/* Upper layers expect the frame to start at the MAC header, skip the
	 * PHY header (PHR byte containing the length).
	 */
	if (net_pkt_write(ack_pkt, data->ack_frame + 1, ack_len) < 0) {
		LOG_ERR("Failed to write to a packet.");
		err = -ENOMEM;
		goto free_net_ack;
	}

	net_pkt_set_ieee802154_lqi(ack_pkt, data->ack_frame_info->lqi);
	net_pkt_set_ieee802154_rssi_dbm(ack_pkt, data->ack_frame_info->rssi);

#if defined(CONFIG_NET_PKT_TIMESTAMP)
	net_pkt_set_timestamp_ns(ack_pkt, data->ack_frame_info->timestamp * NSEC_PER_USEC);
#endif

	net_pkt_cursor_init(ack_pkt);

	if (ieee802154_handle_ack(data->iface, ack_pkt) != NET_OK) {
		LOG_INF("ACK packet not handled - releasing.");
	}

free_net_ack:
	net_pkt_unref(ack_pkt);

free_esp_ack:
	esp_ieee802154_receive_handle_done(data->ack_frame);
	data->ack_frame = NULL;
	data->ack_frame_info = NULL;

	return err;
}

/* override weak function in components/ieee802154/esp_ieee802154.c of ESP-IDF */
void IRAM_ATTR esp_ieee802154_transmit_done(const uint8_t *tx_frame, const uint8_t *ack_frame,
					    esp_ieee802154_frame_info_t *ack_frame_info)
{
	esp32_data.ack_frame = ack_frame;
	esp32_data.ack_frame_info = ack_frame_info;
	esp32_data.tx_error = ESP_IEEE802154_TX_ERR_NONE;

	k_sem_give(&esp32_data.tx_wait);

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_schedule_update();
#endif
}

/* override weak function in components/ieee802154/esp_ieee802154.c of ESP-IDF */
void IRAM_ATTR esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
	esp32_data.tx_error = error;

	k_sem_give(&esp32_data.tx_wait);

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_schedule_update();
#endif
}

static int esp32_tx(const struct device *dev, enum ieee802154_tx_mode tx_mode, struct net_pkt *pkt,
		    struct net_buf *frag)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct ieee802154_esp32_data *data = dev->data;
	uint8_t payload_len = frag->len;
	uint8_t *payload = frag->data;
	uint64_t net_time_us;
	int err;

	if (payload_len > IEEE802154_MTU) {
		LOG_ERR("Payload too large: %d", payload_len);
		return -EMSGSIZE;
	}

	LOG_HEXDUMP_DBG(payload, payload_len, "TX buffer:");

	data->tx_psdu[0] = payload_len + IEEE802154_FCS_LENGTH;
	memcpy(data->tx_psdu + 1, payload, payload_len);

	k_sem_reset(&data->tx_wait);
	data->tx_error = ESP_IEEE802154_TX_ERR_NONE;

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_state_lock_get(dev);
#endif

	/* Start from a clean state: a transmission that times out never reaches
	 * handle_ack(), so pointers from the previous transmission would
	 * otherwise stay live and be released a second time.
	 */
	data->ack_frame = NULL;
	data->ack_frame_info = NULL;

	switch (tx_mode) {
	case IEEE802154_TX_MODE_DIRECT:
		err = esp_ieee802154_transmit(data->tx_psdu, false);
		break;
	case IEEE802154_TX_MODE_CSMA_CA:
		/*
		 * The second parameter of esp_ieee802154_transmit is called CCA, but actually
		 * means CSMA/CA (see also ESP-IDF implementation of OpenThread interface).
		 */
		err = esp_ieee802154_transmit(data->tx_psdu, true);
		break;
	case IEEE802154_TX_MODE_TXTIME:
	case IEEE802154_TX_MODE_TXTIME_CCA:
		/* The esp_ieee802154_transmit_at() takes the low 32 bits of
		 * esp_timer_get_time() in microseconds. The HAL compares the value
		 * modulo 2^32 and programs the MAC timer with the difference, so the
		 * target only has to stay within 2^31 us (about 35 minutes) of the
		 * current time; a target already in the past fires immediately.
		 * esp32_get_time() reports that same clock and the packet timestamp is
		 * referred to it, so the truncation below loses nothing.
		 *
		 * Before this path can be reached, esp32_get_capabilities() has to
		 * advertise IEEE802154_HW_TXTIME and the driver has to implement
		 * get_sch_acc(). The target then also needs the offset from the packet
		 * timestamp to the start of the SHR, which the ramp-up compensation in
		 * the HAL does not cover.
		 *
		 * See hal_espressif/components/ieee802154/driver/esp_ieee802154_timer.c
		 * for the comparison against esp_timer.
		 */
		net_time_us = net_pkt_timestamp_ns(pkt) / NSEC_PER_USEC;
		err = esp_ieee802154_transmit_at(data->tx_psdu,
						 tx_mode == IEEE802154_TX_MODE_TXTIME_CCA,
						 (uint32_t)net_time_us);
		break;
	default:
		LOG_ERR("TX mode %d not supported", tx_mode);
		err = -ENOTSUP;
		goto done;
	}

	if (err != 0) {
		LOG_ERR("TX start failed: %d", err);
		err = -EIO;
		goto done;
	}

	err = k_sem_take(&data->tx_wait, K_MSEC(IEEE802154_ESP32_TX_TIMEOUT_MS));
	if (err != 0) {
		LOG_ERR("TX timeout");
		err = -EIO;
		goto done;
	}

	switch (data->tx_error) {
	case ESP_IEEE802154_TX_ERR_NONE:
		err = 0;
		break;
	case ESP_IEEE802154_TX_ERR_CCA_BUSY:
	case ESP_IEEE802154_TX_ERR_COEXIST:
		err = -EBUSY;
		break;
	case ESP_IEEE802154_TX_ERR_NO_ACK:
	case ESP_IEEE802154_TX_ERR_INVALID_ACK:
		err = -ENOMSG;
		break;
	case ESP_IEEE802154_TX_ERR_SECURITY:
		err = -EINVAL;
		break;
	default:
		err = -EIO;
		break;
	}

	if (err == 0) {
		handle_ack(data);
	}

done:
#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif

	return err;
}

static int esp32_start(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err = esp_ieee802154_receive();

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif

	if (err != 0) {
		LOG_ERR("Failed to start radio");
		return -EIO;
	}

	return 0;
}

static int esp32_stop(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err = esp_ieee802154_sleep();

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif

	if (err != 0) {
		LOG_ERR("Failed to stop radio");
		return -EIO;
	}

	return 0;
}

static net_time_t esp32_get_time(const struct device *dev)
{
	ARG_UNUSED(dev);

	return (net_time_t)esp_timer_get_time() * NSEC_PER_USEC;
}

static void esp32_ed_scan_work_handler(struct k_work *work)
{
	energy_scan_done_cb_t callback = esp32_data.energy_scan_done;
	int8_t power;

	ARG_UNUSED(work);

	if (callback == NULL) {
		LOG_WRN("No callback available");
	} else {
		power = esp32_data.ed_scan_power;
		esp32_data.energy_scan_done = NULL;
		callback(net_if_get_device(esp32_data.iface), power);
	}

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(DEVICE_DT_INST_GET(0));
#endif
}

/* Override weak function in components/ieee802154/esp_ieee802154.c of ESP-IDF */
void IRAM_ATTR esp_ieee802154_energy_detect_done(int8_t power)
{
	if (esp32_data.energy_scan_done == NULL) {
		return;
	}

	/* Defer the user callback so the caller stays responsive. */
	esp32_data.ed_scan_power = power;
	k_work_submit(&esp32_data.ed_scan_work);
}

static int esp32_ed_scan(const struct device *dev, uint16_t duration, energy_scan_done_cb_t done_cb)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	if (esp32_data.energy_scan_done) {
		return -EALREADY;
	}

	esp32_data.energy_scan_done = done_cb;

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_state_lock_get(dev);
#endif

	/* Duration in symbol units (16 us); the channel noise floor is reported
	 * asynchronously via esp_ieee802154_energy_detect_done().
	 */
	if (esp_ieee802154_energy_detect(duration * USEC_PER_MSEC / US_PER_SYMBOL) != 0) {
		esp32_data.energy_scan_done = NULL;
#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
		esp32_ieee802154_pm_policy_update(dev);
#endif
		return -EBUSY;
	}

	return 0;
}

static int esp32_configure(const struct device *dev, enum ieee802154_config_type type,
			   const struct ieee802154_config *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	switch (type) {
	/* IEEE802154_CONFIG_ACK_FPB */
	/* IEEE802154_CONFIG_EVENT_HANDLER */
	case IEEE802154_CONFIG_PROMISCUOUS:
		esp_ieee802154_set_promiscuous(config->promiscuous);
		break;
	case IEEE802154_CONFIG_RX_ON_WHEN_IDLE:
		esp_ieee802154_set_rx_when_idle(config->rx_on_when_idle);
		break;
	default:
		return -ENOTSUP;
	}

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif

	return 0;
}

/* driver-allocated attribute memory - constant across all driver instances */
IEEE802154_DEFINE_PHY_SUPPORTED_CHANNELS(drv_attr, 11, 26);

static int esp32_attr_get(const struct device *dev, enum ieee802154_attr attr,
			  struct ieee802154_attr_value *value)
{
	ARG_UNUSED(dev);

	return ieee802154_attr_get_channel_page_and_range(
		attr, IEEE802154_ATTR_PHY_CHANNEL_PAGE_ZERO_OQPSK_2450_BPSK_868_915,
		&drv_attr.phy_supported_channels, value);
}

static int esp32_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct ieee802154_esp32_data *data = dev->data;

	k_sem_init(&data->cca_wait, 0, 1);
	k_sem_init(&data->tx_wait, 0, 1);
	k_work_init(&data->ed_scan_work, esp32_ed_scan_work_handler);
#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	k_work_init_delayable(&data->pm_work, esp32_ieee802154_pm_work_handler);
#endif

	if (esp_ieee802154_enable() != 0) {
		LOG_ERR("IEEE 802154 enabling failed!");
		return -EIO;
	}

	/* Default radio settings */
	esp_ieee802154_set_promiscuous(false);
	esp_ieee802154_set_rx_when_idle(true);

	LOG_INF("IEEE 802154 radio initialized");

	return 0;
}

static void esp32_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct ieee802154_esp32_data *data = dev->data;

	esp_efuse_mac_get_default(data->mac);
	net_if_set_link_addr(iface, data->mac, sizeof(data->mac), NET_LINK_IEEE802154);

	data->iface = iface;

	ieee802154_init(iface);

	LOG_INF("Iface initialized");

#if defined(CONFIG_IEEE802154_ESP32_SLEEP_ENABLE)
	esp32_ieee802154_pm_policy_update(dev);
#endif
}

static DEVICE_API(ieee802154_radio, esp32_radio_api) = {
	.iface_api.init = esp32_iface_init,
	.get_time         = esp32_get_time,
	.get_capabilities = esp32_get_capabilities,
	.cca              = esp32_cca,
	.set_channel      = esp32_set_channel,
	.filter           = esp32_filter,
	.set_txpower      = esp32_set_txpower,
	.tx               = esp32_tx,
	.start            = esp32_start,
	.stop             = esp32_stop,
	.ed_scan          = esp32_ed_scan,
	.configure        = esp32_configure,
	.attr_get         = esp32_attr_get,
};

#if defined(CONFIG_NET_L2_IEEE802154)
#define L2 IEEE802154_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(IEEE802154_L2)
#define MTU IEEE802154_MTU
#elif defined(CONFIG_NET_L2_OPENTHREAD)
#define L2 OPENTHREAD_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(OPENTHREAD_L2)
#define MTU 1280
#elif defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
#define L2 CUSTOM_IEEE802154_L2
#define L2_CTX_TYPE NET_L2_GET_CTX_TYPE(CUSTOM_IEEE802154_L2)
#define MTU CONFIG_NET_L2_CUSTOM_IEEE802154_MTU
#endif

/* clang-format off */
#if defined(CONFIG_IEEE802154_RAW_MODE)
DEVICE_DT_INST_DEFINE(0, esp32_init, NULL, &esp32_data, NULL,
		      POST_KERNEL,
		      CONFIG_IEEE802154_ESP32_INIT_PRIO,
		      &esp32_radio_api);
#else
NET_DEVICE_DT_INST_DEFINE(0, esp32_init, NULL, &esp32_data, NULL,
			  CONFIG_IEEE802154_ESP32_INIT_PRIO,
			  &esp32_radio_api,
			  L2,
			  L2_CTX_TYPE,
			  MTU);
#endif
/* clang-format on */
