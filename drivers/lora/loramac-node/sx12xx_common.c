/*
 * Copyright (c) 2019 Manivannan Sadhasivam
 * Copyright (c) 2020 Grinn
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/kernel.h>

/* LoRaMac-node specific includes */
#include <radio.h>

#include "sx12xx_common.h"

#define STATE_FREE      0
#define STATE_BUSY      1
#define STATE_CLEANUP   2

/* The library reaches the FSK modem through its SX126x radio only: the SX127x
 * one leaves the sync word and the whitening alone, so a frame it sent would
 * match nothing. HAS_SEMTECH_SX126X is what puts that radio in the build.
 */
#if defined(CONFIG_LORA_GFSK) && defined(CONFIG_HAS_SEMTECH_SX126X)
#define SX12XX_GFSK 1

/* GFSK modulation limits (from SX1261/2 datasheet Table 4-1) */
#define SX12XX_GFSK_BR_MIN_BPS     600U
#define SX12XX_GFSK_BR_MAX_BPS     300000U
#define SX12XX_GFSK_FDEV_MIN_HZ    600U
#define SX12XX_GFSK_FDEV_MAX_HZ    200000U
/* Deviation plus half the bit rate, the occupied bandwidth the part is rated for */
#define SX12XX_GFSK_FDEV_BR_MAX_HZ 250000U
#endif

LOG_MODULE_REGISTER(sx12xx_common, CONFIG_LORA_LOG_LEVEL);

struct sx12xx_rx_params {
	uint8_t *buf;
	uint8_t *size;
	int16_t *rssi;
	int8_t *snr;
};

static struct sx12xx_data {
	const struct device *dev;
	struct k_poll_signal *operation_done;
	lora_recv_cb async_rx_cb;
	void *async_user_data;
	RadioEvents_t events;
	/* Modem the last configuration set the radio up for, and the
	 * configuration itself. The two are mutually exclusive.
	 */
	RadioModems_t modem;
	union {
		struct lora_modem_config lora_cfg;
#ifdef SX12XX_GFSK
		struct lora_modem_config_gfsk gfsk_cfg;
#endif
	};
	atomic_t modem_usage;
	struct sx12xx_rx_params rx_params;
} dev_data;

int __sx12xx_configure_pin(const struct gpio_dt_spec *gpio, gpio_flags_t flags)
{
	int err;

	if (!device_is_ready(gpio->port)) {
		LOG_ERR("GPIO device not ready %s", gpio->port->name);
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(gpio, flags);
	if (err) {
		LOG_ERR("Cannot configure gpio %s %d: %d", gpio->port->name,
			gpio->pin, err);
		return err;
	}

	return 0;
}

/**
 * @brief Attempt to acquire the modem for operations
 *
 * @param data common sx12xx data struct
 *
 * @retval true if modem was acquired
 * @retval false otherwise
 */
static inline bool modem_acquire(struct sx12xx_data *data)
{
	return atomic_cas(&data->modem_usage, STATE_FREE, STATE_BUSY);
}

/**
 * @brief Safely release the modem from any context
 *
 * This function can be called from any context and guarantees that the
 * release operations will only be run once.
 *
 * @param data common sx12xx data struct
 *
 * @retval true if modem was released by this function
 * @retval false otherwise
 */
static bool modem_release(struct sx12xx_data *data)
{
	/* Increment atomic so both acquire and release will fail */
	if (!atomic_cas(&data->modem_usage, STATE_BUSY, STATE_CLEANUP)) {
		return false;
	}
	/* Put radio back into sleep mode */
	Radio.Sleep();
	/* Completely release modem */
	data->operation_done = NULL;
	atomic_clear(&data->modem_usage);
	return true;
}

static void sx12xx_ev_rx_done(uint8_t *payload, uint16_t size, int16_t rssi,
			      int8_t snr)
{
	struct k_poll_signal *sig = dev_data.operation_done;

	/* Receiving in asynchronous mode */
	if (dev_data.async_rx_cb) {
		/* Start receiving again */
		Radio.Rx(0);
		/* Run the callback */
		dev_data.async_rx_cb(dev_data.dev, payload, size, rssi, snr,
				   dev_data.async_user_data);
		/* Don't run the synchronous code */
		return;
	}

	/* Manually release the modem instead of just calling modem_release
	 * as we need to perform cleanup operations while still ensuring
	 * others can't use the modem.
	 */
	if (!atomic_cas(&dev_data.modem_usage, STATE_BUSY, STATE_CLEANUP)) {
		return;
	}
	/* We can make two observations here:
	 *  1. lora_recv hasn't already exited due to a timeout.
	 *         (modem_release would have been successfully called)
	 *  2. If the k_poll in lora_recv times out before we raise the signal,
	 *     but while this code is running, it will block on the
	 *     signal again.
	 * This lets us guarantee that the operation_done signal and pointers
	 * in rx_params are always valid in this function.
	 */

	/* Store actual size */
	if (size < *dev_data.rx_params.size) {
		*dev_data.rx_params.size = size;
	}
	/* Copy received data to output buffer */
	memcpy(dev_data.rx_params.buf, payload,
	       *dev_data.rx_params.size);
	/* Output RSSI and SNR */
	if (dev_data.rx_params.rssi) {
		*dev_data.rx_params.rssi = rssi;
	}
	if (dev_data.rx_params.snr) {
		*dev_data.rx_params.snr = snr;
	}
	/* Put radio back into sleep mode */
	Radio.Sleep();
	/* Completely release modem */
	dev_data.operation_done = NULL;
	atomic_clear(&dev_data.modem_usage);
	/* Notify caller RX is complete */
	k_poll_signal_raise(sig, 0);
}

static void sx12xx_ev_tx_done(void)
{
	struct k_poll_signal *sig = dev_data.operation_done;

	if (modem_release(&dev_data)) {
		/* Raise signal if provided */
		if (sig) {
			k_poll_signal_raise(sig, 0);
		}
	}
}

static void sx12xx_ev_tx_timed_out(void)
{
	/* Just release the modem */
	modem_release(&dev_data);
}

static void sx12xx_ev_rx_error(void)
{
	struct k_poll_signal *sig = dev_data.operation_done;

	/* Receiving in asynchronous mode */
	if (dev_data.async_rx_cb) {
		/* Start receiving again */
		Radio.Rx(0);
		/* Don't run the synchronous code */
		return;
	}

	/* Finish synchronous receive with error */
	if (modem_release(&dev_data)) {
		/* Raise signal if provided */
		if (sig) {
			k_poll_signal_raise(sig, -EIO);
		}
	}
}

/**
 * @brief Convert Zephyr bandwidth enum to loramac-node bandwidth index
 *
 * The loramac-node library expects bandwidth as an index (0, 1, 2) into its
 * internal Bandwidths[] array, not the actual kHz value.
 *
 * @param bandwidth Zephyr lora_signal_bandwidth enum value
 * @param bw_idx Pointer to store the resulting bandwidth index
 * @return 0 on success, -EINVAL if bandwidth is not supported
 */
static int sx12xx_get_bandwidth_idx(enum lora_signal_bandwidth bandwidth,
				    uint32_t *bw_idx)
{
	switch (bandwidth) {
	case BW_125_KHZ:
		*bw_idx = 0;
		break;
	case BW_250_KHZ:
		*bw_idx = 1;
		break;
	case BW_500_KHZ:
		*bw_idx = 2;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

uint32_t sx12xx_airtime(const struct device *dev, uint32_t data_len)
{
	uint32_t bw_idx;

#ifdef SX12XX_GFSK
	if (dev_data.modem == MODEM_FSK) {
		/* Under FSK the datarate argument carries the bit rate and
		 * the bandwidth is not read at all.
		 */
		return Radio.TimeOnAir(MODEM_FSK, 0, dev_data.gfsk_cfg.bitrate, 0,
				       dev_data.gfsk_cfg.preamble_len,
				       dev_data.gfsk_cfg.fixed_len,
				       dev_data.gfsk_cfg.fixed_len
					       ? dev_data.gfsk_cfg.payload_len
					       : data_len,
				       !dev_data.gfsk_cfg.packet_crc_disable);
	}
#endif /* SX12XX_GFSK */

	/* Translate bandwidth to loramac-node index, default to 0 if invalid */
	if (sx12xx_get_bandwidth_idx(dev_data.lora_cfg.bandwidth, &bw_idx) < 0) {
		bw_idx = 0;
	}

	return Radio.TimeOnAir(MODEM_LORA,
			       bw_idx,
			       dev_data.lora_cfg.datarate,
			       dev_data.lora_cfg.coding_rate,
			       dev_data.lora_cfg.preamble_len,
			       dev_data.lora_cfg.explicit_header_disable,
			       data_len,
			       !dev_data.lora_cfg.packet_crc_disable);
}

/* Whether the modem in use has been given a transmit configuration */
static bool have_tx_config(void)
{
#ifdef SX12XX_GFSK
	if (dev_data.modem == MODEM_FSK) {
		return dev_data.gfsk_cfg.tx && dev_data.gfsk_cfg.frequency != 0;
	}
#endif
	return dev_data.lora_cfg.tx && dev_data.lora_cfg.frequency != 0;
}

/* Whether the modem in use has been given a receive configuration */
static bool have_rx_config(void)
{
#ifdef SX12XX_GFSK
	if (dev_data.modem == MODEM_FSK) {
		return !dev_data.gfsk_cfg.tx && dev_data.gfsk_cfg.frequency != 0;
	}
#endif
	return !dev_data.lora_cfg.tx && dev_data.lora_cfg.frequency != 0;
}

int sx12xx_lora_send(const struct device *dev, uint8_t *data,
		     uint32_t data_len)
{
	struct k_poll_signal done = K_POLL_SIGNAL_INITIALIZER(done);
	struct k_poll_event evt = K_POLL_EVENT_INITIALIZER(
		K_POLL_TYPE_SIGNAL,
		K_POLL_MODE_NOTIFY_ONLY,
		&done);
	uint32_t air_time;
	int ret;

	ret = sx12xx_lora_send_async(dev, data, data_len, &done);
	if (ret < 0) {
		return ret;
	}

	/* Calculate expected airtime of the packet */
	air_time = sx12xx_airtime(dev, data_len);
	LOG_DBG("Expected air time of %u bytes = %u ms", data_len, air_time);

	/* Wait for the packet to finish transmitting.
	 * Use twice the tx duration to ensure that we are actually detecting
	 * a failed transmission, and not some minor timing variation between
	 * modem and driver.
	 */
	ret = k_poll(&evt, 1, K_MSEC(2 * air_time));
	if (ret < 0) {
		LOG_ERR("Packet transmission failed!");
		if (!modem_release(&dev_data)) {
			/* TX done interrupt is currently running */
			k_poll(&evt, 1, K_FOREVER);
		}
	}
	return ret;
}

int sx12xx_lora_send_async(const struct device *dev, uint8_t *data,
			   uint32_t data_len, struct k_poll_signal *async)
{
	/* Ensure available, freed by sx12xx_ev_tx_done */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	/* Validate that we have a TX configuration */
	if (!have_tx_config()) {
		modem_release(&dev_data);
		return -EINVAL;
	}

#ifdef SX12XX_GFSK
	/* A fixed-length frame carries no length byte, so the receiver only
	 * matches the length it was configured with.
	 */
	if (dev_data.modem == MODEM_FSK && dev_data.gfsk_cfg.fixed_len &&
	    data_len != dev_data.gfsk_cfg.payload_len) {
		LOG_ERR("Fixed-length GFSK takes %u bytes, got %u",
			dev_data.gfsk_cfg.payload_len, data_len);
		modem_release(&dev_data);
		return -EINVAL;
	}
#endif /* SX12XX_GFSK */

	if (dev_data.modem == MODEM_LORA &&
		dev_data.lora_cfg.explicit_header_disable &&
		dev_data.lora_cfg.implicit_packet_length != data_len) {
		modem_release(&dev_data);
		return -EINVAL;
	}

	/* Store signal */
	dev_data.operation_done = async;

	Radio.SetMaxPayloadLength(dev_data.modem, data_len);

	Radio.Send(data, data_len);

	return 0;
}

int sx12xx_lora_recv(const struct device *dev, uint8_t *data, uint8_t size,
		     k_timeout_t timeout, int16_t *rssi, int8_t *snr)
{
	struct k_poll_signal done = K_POLL_SIGNAL_INITIALIZER(done);
	struct k_poll_event evt = K_POLL_EVENT_INITIALIZER(
		K_POLL_TYPE_SIGNAL,
		K_POLL_MODE_NOTIFY_ONLY,
		&done);
	int ret;
	uint8_t data_len = 255;

	/* Ensure available, decremented by sx12xx_ev_rx_done or on timeout */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	if (!have_rx_config()) {
		modem_release(&dev_data);
		return -EINVAL;
	}

	dev_data.async_rx_cb = NULL;
	/* Store operation signal */
	dev_data.operation_done = &done;
	/* Set data output location */
	dev_data.rx_params.buf = data;
	dev_data.rx_params.size = &size;
	dev_data.rx_params.rssi = rssi;
	dev_data.rx_params.snr = snr;

	if (dev_data.modem == MODEM_LORA && dev_data.lora_cfg.explicit_header_disable) {
		data_len = dev_data.lora_cfg.implicit_packet_length;
	}

	Radio.SetMaxPayloadLength(dev_data.modem, data_len);
	Radio.Rx(0);

	ret = k_poll(&evt, 1, timeout);
	if (ret < 0) {
		if (!modem_release(&dev_data)) {
			/* Releasing the modem failed, which means that
			 * the RX callback is currently running. Wait until
			 * the RX callback finishes and we get our packet.
			 */
			k_poll(&evt, 1, K_FOREVER);

			/* We did receive a packet */
			return size;
		}
		LOG_INF("Receive timeout");
		return ret;
	}

	if (done.result < 0) {
		LOG_ERR("Receive error");
		return done.result;
	}

	return size;
}

int sx12xx_lora_recv_async(const struct device *dev, lora_recv_cb cb, void *user_data)
{
	/* Cancel ongoing reception */
	if (cb == NULL) {
		if (!modem_release(&dev_data)) {
			/* Not receiving or already being stopped */
			return -EINVAL;
		}
		return 0;
	}

	/* Ensure available */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	if (!have_rx_config()) {
		modem_release(&dev_data);
		return -EINVAL;
	}

	/* Store parameters */
	dev_data.async_rx_cb = cb;
	dev_data.async_user_data = user_data;

	uint8_t data_len = 255;

	if (dev_data.modem == MODEM_LORA && dev_data.lora_cfg.explicit_header_disable) {
		data_len = dev_data.lora_cfg.implicit_packet_length;
	}

	/* Start reception */
	Radio.SetMaxPayloadLength(dev_data.modem, data_len);
	Radio.Rx(0);

	return 0;
}

int sx12xx_lora_config(const struct device *dev,
		       const struct lora_modem_config *config)
{
	bool crc = !config->packet_crc_disable;
	bool fix_len = config->explicit_header_disable;
	uint32_t bw_idx;
	int ret;

	ret = sx12xx_get_bandwidth_idx(config->bandwidth, &bw_idx);
	if (ret < 0) {
		LOG_ERR("Unsupported bandwidth: %d", config->bandwidth);
		return ret;
	}

	/* Ensure available, decremented after configuration */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	Radio.SetChannel(config->frequency);
	dev_data.modem = MODEM_LORA;
	dev_data.lora_cfg = *config;

	if (config->tx) {
		/* Configure radio driver */
		Radio.SetTxConfig(MODEM_LORA, config->tx_power, 0,
				  bw_idx, config->datarate,
				  config->coding_rate, config->preamble_len,
				  fix_len, crc, 0, 0, config->iq_inverted, 4000);
	} else {
		/* TODO: Get symbol timeout value from config parameters */
		Radio.SetRxConfig(MODEM_LORA, bw_idx,
				  config->datarate, config->coding_rate,
				  0, config->preamble_len, 10, fix_len,
				  fix_len ? config->implicit_packet_length : 0,
				  crc, false, 0, config->iq_inverted, true);
	}

	if (config->sync_word) {
		/* Radio_s API doesn't expose SYNC word functionality */
		LOG_WRN_ONCE("loramac-node doesn't support custom SYNC words");
	}
	Radio.SetPublicNetwork(config->public_network);

	modem_release(&dev_data);
	return 0;
}

#ifdef SX12XX_GFSK
/* What the library writes to the radio without asking, in RadioSetTxConfig()
 * and RadioSetRxConfig(). A caller wanting anything else is turned down rather
 * than handed a link that quietly will not carry.
 */
static const uint8_t fsk_sync_word[] = {0xC1, 0x94, 0xC1};

int sx12xx_lora_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *config)
{
	bool crc = !config->packet_crc_disable;
	/* The library states its FSK bandwidths across one sideband and
	 * doubles them for the radio, where this API states them across both.
	 * It reads the bandwidth in either direction, unlike its LoRa setup,
	 * and turns an unset one into the narrowest filter it has.
	 */
	uint32_t bw_ssb = config->bandwidth / 2;

	if (config->packet_len_cb != NULL || config->tx_fill_cb != NULL ||
	    config->rx_drain_cb != NULL) {
		LOG_ERR("GFSK packet length and streaming callbacks not supported");
		return -ENOTSUP;
	}

	if (config->bitrate < SX12XX_GFSK_BR_MIN_BPS || config->bitrate > SX12XX_GFSK_BR_MAX_BPS) {
		LOG_ERR("GFSK bit rate out of range: %u", config->bitrate);
		return -EINVAL;
	}

	if (config->freq_deviation < SX12XX_GFSK_FDEV_MIN_HZ ||
	    config->freq_deviation > SX12XX_GFSK_FDEV_MAX_HZ) {
		LOG_ERR("GFSK deviation out of range: %u", config->freq_deviation);
		return -EINVAL;
	}

	if (config->freq_deviation + config->bitrate / 2 > SX12XX_GFSK_FDEV_BR_MAX_HZ) {
		LOG_ERR("GFSK deviation and bit rate occupy too much bandwidth");
		return -EINVAL;
	}

	if (config->preamble_len > LORA_GFSK_PREAMBLE_MAX) {
		LOG_ERR("GFSK preamble too long: %u", config->preamble_len);
		return -EINVAL;
	}

	if (config->pulse_shape != LORA_GFSK_PULSE_SHAPE_BT_1_0) {
		LOG_ERR("loramac-node shapes the FSK pulse at BT 1.0 only");
		return -ENOTSUP;
	}

	if (!config->whitening) {
		LOG_ERR("loramac-node whitens every FSK payload");
		return -ENOTSUP;
	}

	if (config->sync_word_len != sizeof(fsk_sync_word) ||
	    memcmp(config->sync_word, fsk_sync_word, sizeof(fsk_sync_word)) != 0) {
		LOG_ERR("loramac-node fixes the FSK sync word at C194C1");
		return -ENOTSUP;
	}

	/* Ensure available, decremented after configuration */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	Radio.SetChannel(config->frequency);
	dev_data.modem = MODEM_FSK;
	dev_data.gfsk_cfg = *config;

	if (config->tx) {
		Radio.SetTxConfig(MODEM_FSK, config->tx_power, config->freq_deviation, bw_ssb,
				  config->bitrate, 0, config->preamble_len, config->fixed_len, crc,
				  0, 0, false, 4000);
	} else {
		Radio.SetRxConfig(MODEM_FSK, bw_ssb, config->bitrate, 0, bw_ssb,
				  config->preamble_len, 0, config->fixed_len, config->payload_len,
				  crc, false, 0, false, true);
	}

	modem_release(&dev_data);
	return 0;
}
#endif /* SX12XX_GFSK */

int sx12xx_lora_test_cw(const struct device *dev, uint32_t frequency,
			int8_t tx_power,
			uint16_t duration)
{
	/* Ensure available, freed in sx12xx_ev_tx_done */
	if (!modem_acquire(&dev_data)) {
		return -EBUSY;
	}

	Radio.SetTxContinuousWave(frequency, tx_power, duration);
	return 0;
}

int sx12xx_lora_rssi(const struct device *dev, int16_t *rssi)
{
	/*
	 * Deliberately no modem_acquire(): that claims the radio for one
	 * exclusive operation, and reading the RSSI is a query on the receive
	 * already in progress. The bus access itself is serialised one layer
	 * down.
	 */
	*rssi = Radio.Rssi(dev_data.modem);

	return 0;
}

int sx12xx_init(const struct device *dev)
{
	atomic_set(&dev_data.modem_usage, 0);

	dev_data.dev = dev;
	dev_data.events.TxDone = sx12xx_ev_tx_done;
	dev_data.events.RxDone = sx12xx_ev_rx_done;
	dev_data.events.RxError = sx12xx_ev_rx_error;
	/* TX timeout event raises at the end of the test CW transmission */
	dev_data.events.TxTimeout = sx12xx_ev_tx_timed_out;
	Radio.Init(&dev_data.events);

	/*
	 * Automatically place the radio into sleep mode upon boot.
	 * The required `lora_config` call before transmission or reception
	 * will bring the radio out of sleep mode before it is used. The radio
	 * is automatically placed back into sleep mode upon TX or RX
	 * completion.
	 */
	Radio.Sleep();

	return 0;
}
