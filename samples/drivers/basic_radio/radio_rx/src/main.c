/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/basic_radio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(basic_radio_rx, LOG_LEVEL_INF);

#define BASIC_RADIO_NODE DT_NODELABEL(basic_radio0)

static const struct device *const rf_dev = DEVICE_DT_GET(BASIC_RADIO_NODE);

#define LED0_NODE DT_ALIAS(led0)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED0_NODE, gpios);

#define RX_BUF_LEN   255
#define RX_QUEUE_LEN 8

/* A received packet, copied out of the radio buffer by the callback */
struct rx_pkt {
	uint64_t timestamp_us;
	uint16_t len;
	int8_t rssi;
	uint8_t data[RX_BUF_LEN];
};

K_MSGQ_DEFINE(rx_queue, sizeof(struct rx_pkt), RX_QUEUE_LEN, 4);

/*
 * Packet copy passed to k_msgq_put(). It is static because the callback may
 * run on the interrupt stack, which is small. The callback never runs twice
 * at the same time, so one copy is enough.
 */
static struct rx_pkt rx_scratch;

/* Given by the callback whenever main() has something to do */
static K_SEM_DEFINE(rx_wake, 0, K_SEM_MAX_LIMIT);

/* Packets the callback could not queue because main() fell behind */
static atomic_t rx_dropped;

/* Set by the callback when reception ends, with its status */
static atomic_t rx_done;
static int rx_done_status;

/*
 * The callback may run in interrupt context, and the radio holds its RX
 * buffer until the callback returns. So it only copies the packet and wakes
 * main(), which does the logging.
 */
static void rx_cb(const struct device *dev, const struct basic_radio_evt *evt, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	switch (evt->type) {
	case BASIC_RADIO_EVT_RX_PKT:
		rx_scratch.timestamp_us = evt->timestamp_us;
		rx_scratch.len = MIN(evt->len, RX_BUF_LEN);
		rx_scratch.rssi = evt->info.rssi;
		memcpy(rx_scratch.data, evt->data, rx_scratch.len);

		if (k_msgq_put(&rx_queue, &rx_scratch, K_NO_WAIT) != 0) {
			atomic_inc(&rx_dropped);
		}

		k_sem_give(&rx_wake);
		break;

	case BASIC_RADIO_EVT_RX_DONE:
		rx_done_status = evt->status;
		atomic_set(&rx_done, 1);
		k_sem_give(&rx_wake);
		break;

	default:
		break;
	}
}

static void rx_pkt_print(const struct rx_pkt *pkt, uint32_t cnt)
{
	if (pkt->rssi == BASIC_RADIO_RSSI_INVALID) {
		LOG_INF("RX #%u: %u bytes at %llu us", cnt, pkt->len,
			(unsigned long long)pkt->timestamp_us);
	} else {
		LOG_INF("RX #%u: %u bytes at %llu us RSSI=%d dBm", cnt, pkt->len,
			(unsigned long long)pkt->timestamp_us, pkt->rssi);
	}

	LOG_HEXDUMP_INF(pkt->data, pkt->len, "payload");
}

int main(void)
{
	struct rx_pkt pkt;
	uint32_t cnt = 0U;
	int ret;

	if (!device_is_ready(rf_dev)) {
		LOG_ERR("basic_radio device not ready");
		return -ENODEV;
	}

	if (!device_is_ready(led.port)) {
		LOG_ERR("LED device not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	if (ret != 0) {
		LOG_ERR("LED configure failed: %d", ret);
		return ret;
	}

	/*
	 * The radio starts on its default PHY, with that PHY's default
	 * frequency and sync word. Only the maximum packet length is set here.
	 *
	 * To use another PHY, set .phy to its pointer. The radio backend
	 * defines the PHY objects in its header; the radio's devicetree
	 * binding says which header that is:
	 *
	 *   .phy = other_phy,  (const struct basic_radio_phy *)
	 *
	 * The transmitter must use the same PHY.
	 */
	const struct basic_radio_config cfg = {
		.phy = NULL,
		.flags = BASIC_RADIO_CFG_MAX_PACKET_LEN,
		.max_packet_len = RX_BUF_LEN,
	};

	ret = basic_radio_config(rf_dev, &cfg);
	if (ret != 0) {
		LOG_ERR("basic_radio_config failed: %d", ret);
		return ret;
	}

	struct basic_radio_caps caps;

	ret = basic_radio_get_caps(rf_dev, &caps);
	if (ret == 0) {
		LOG_INF("caps: flags=0x%08x freq=%llu-%llu Hz power=%d..%d dBm", caps.flags,
			(unsigned long long)caps.freq_min, (unsigned long long)caps.freq_max,
			caps.tx_power_min_dbm, caps.tx_power_max_dbm);
	}

	LOG_INF("Listening for packets");
	ret = basic_radio_recv_async(rf_dev, NULL, rx_cb, NULL);
	if (ret != 0) {
		LOG_ERR("recv_async failed: %d", ret);
		return ret;
	}

	while (true) {
		k_sem_take(&rx_wake, K_FOREVER);

		while (k_msgq_get(&rx_queue, &pkt, K_NO_WAIT) == 0) {
			cnt++;
			rx_pkt_print(&pkt, cnt);
			gpio_pin_toggle_dt(&led);
		}

		atomic_val_t dropped = atomic_clear(&rx_dropped);

		if (dropped != 0) {
			LOG_WRN("%ld packets dropped: queue full", (long)dropped);
		}

		if (!atomic_cas(&rx_done, 1, 0)) {
			continue;
		}

		/* Continuous reception ends only on stop or error: restart it */
		if (rx_done_status == -ENOBUFS) {
			LOG_WRN("RX ran out of buffers, restarting");
		} else {
			LOG_INF("RX done: %d, restarting", rx_done_status);
		}

		ret = basic_radio_recv_async(rf_dev, NULL, rx_cb, NULL);
		if (ret != 0) {
			LOG_ERR("recv_async failed: %d", ret);
			return ret;
		}
	}

	return 0;
}
