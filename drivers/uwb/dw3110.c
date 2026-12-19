/*
 * Copyright (c) 2026 A Blue Thing In The Cloud S.L.U.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Zephyr SPI/GPIO device driver for the DW3110 C0 UWB radio.
 * @details The Qorvo 08.02.02 HAL handles silicon-specific RF initialization.
 * The driver owns reset, SPI, IRQ, state, timeout and error handling. The
 * vendor HAL is single-instance; all calls are serialized in thread context.
 */
#define DT_DRV_COMPAT qorvo_dw3110

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/uwb/dw3110.h>
#include "deca_device_api.h"
#include "deca_interface.h"

LOG_MODULE_REGISTER(dw3110, CONFIG_DW3110_LOG_LEVEL);

/** Device identifier observed on Glaz BIG development hardware. */
#define DW3110_DEVICE_ID 0xdeca0302U
/** Maximum initialization SPI frequency (Hz). */
#define DW3110_SLOW_SPI_HZ 2000000U
/** Maximum normal SPI frequency allowed by this driver (Hz). */
#define DW3110_MAX_SPI_HZ 8000000U
/** Maximum wait for IDLE_RC following reset, in milliseconds. */
#define DW3110_IDLE_TIMEOUT_MS 200U
/** Status recheck interval; also tolerates a missed GPIO interrupt. */
#define DW3110_POLL_MS 2U
/** Number of bytes in a hardware timestamp. */
#define DW3110_TIMESTAMP_BYTES 5U
/** Hardware FCS length, excluded from the caller's buffers. */
#define DW3110_FCS_LEN 2U
/** All transmit events that must be cleared between operations. */
#define DW3110_TX_EVENTS ((uint32_t)DWT_INT_TXFRS_BIT_MASK | \
			   (uint32_t)DWT_INT_TXPHS_BIT_MASK | \
			   (uint32_t)DWT_INT_TXPRS_BIT_MASK | \
			   (uint32_t)DWT_INT_TXFRB_BIT_MASK)
/** RX error events, including CIA failure and receiver overrun. */
#define DW3110_RX_ERRORS ((uint32_t)SYS_STATUS_ALL_RX_ERR | \
			  (uint32_t)DWT_INT_RXOVRR_BIT_MASK)
/** RX timeout events. */
#define DW3110_RX_TIMEOUTS ((uint32_t)SYS_STATUS_ALL_RX_TO)
/** A good frame is usable only after the CIA completes timestamp analysis. */
#define DW3110_RX_COMPLETE ((uint32_t)DWT_INT_RXFCG_BIT_MASK | \
			    (uint32_t)DWT_INT_CIADONE_BIT_MASK)
/** Transport/radio faults that invalidate the current configuration. */
#define DW3110_FATAL_EVENTS ((uint32_t)DWT_INT_SPICRCE_BIT_MASK | \
			     (uint32_t)DWT_INT_VWARN_BIT_MASK)
/** Only documented write-one-to-clear events; never clear CP_LOCK here. */
#define DW3110_CLEAR_EVENTS (DW3110_TX_EVENTS | (uint32_t)SYS_STATUS_ALL_RX_GOOD | \
			     DW3110_RX_ERRORS | DW3110_RX_TIMEOUTS | DW3110_FATAL_EVENTS)
/** IRQ sources that signal completion or error, not every intermediate event. */
#define DW3110_IRQ_EVENTS ((uint32_t)DWT_INT_TXFRS_BIT_MASK | DW3110_RX_COMPLETE | \
			   DW3110_RX_ERRORS | DW3110_RX_TIMEOUTS | DW3110_FATAL_EVENTS)

/** @brief Immutable board-derived configuration. */
struct dw3110_config {
	struct spi_dt_spec spi;     /**< Normal SPI configuration and GPIO CS. */
	struct gpio_dt_spec reset;  /**< Active-low, bidirectional RSTn. */
	struct gpio_dt_spec irq;    /**< Active-high interrupt output. */
};

/** @brief Runtime data for the single vendor HAL instance. */
struct dw3110_data {
	struct k_mutex mutex;               /**< Serializes the vendor HAL. */
	struct k_sem event;                 /**< GPIO IRQ notification, ISR-safe. */
	struct gpio_callback irq_callback;  /**< Callback owned by this device. */
	atomic_t irq_count;                 /**< Cumulative IRQ edges. */
	struct spi_dt_spec slow_spi;        /**< Separate slow SPI config for startup. */
	const struct spi_dt_spec *spi;      /**< Current SPI config; mutex protected. */
	int io_error;                       /**< Sticky first transport error. */
	uint32_t device_id;                 /**< Last successfully read device ID. */
	uint32_t last_status;               /**< Last observed low status word. */
	bool configured;                    /**< RF configuration has succeeded. */
};

/* The pinned Qorvo compatibility layer and silicon driver hold global state.
 * Do not silently advertise multi-instance support or expose their API to apps.
 */
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "The DW3110 HAL supports exactly one enabled instance");
BUILD_ASSERT(DT_SPI_DEV_HAS_CS_GPIOS(DT_DRV_INST(0)),
	     "DW3110 needs a GPIO chip select for the wake-up pulse");
BUILD_ASSERT(DT_INST_PROP(0, spi_max_frequency) > 0U,
	     "DW3110 SPI frequency must be nonzero");
BUILD_ASSERT(DT_INST_PROP(0, spi_max_frequency) <= DW3110_MAX_SPI_HZ,
	     "DW3110 SPI frequency exceeds supported controller rate");

/** Active device used by vendor callbacks without a context argument. */
static const struct device *hal_device;

/** @brief Vendor descriptor; its definition is in the pinned DW3000 HAL. */
extern const struct dwt_driver_s dw3000_driver;

/**
 * @brief Preserve the first negative transport result across void HAL calls.
 * @param data Device runtime data (mutex held).
 * @param ret Zephyr API return code.
 * @return Vendor success or failure indication.
 */
static int32_t remember_io(struct dw3110_data *data, int ret)
{
	if (ret != 0) {
		if (data->io_error == 0) {
			data->io_error = (ret < 0) ? ret : -EIO;
		}
		return DWT_ERROR;
	}

	return DWT_SUCCESS;
}

/**
 * @brief Vendor SPI read callback, holding CS for header and data.
 * @param header_len SPI header length.
 * @param header SPI header bytes (vendor-owned).
 * @param body_len Number of bytes to receive.
 * @param[out] body Destination (vendor-owned).
 * @return DWT_SUCCESS or DWT_ERROR; original errno is retained in runtime data.
 */
static int32_t hal_spi_read(uint16_t header_len, uint8_t *header,
			    uint16_t body_len, uint8_t *body)
{
	struct dw3110_data *data = hal_device->data;
	const struct spi_buf tx_bufs[] = {
		{.buf = header, .len = header_len},
		{.buf = NULL, .len = body_len},
	};
	const struct spi_buf rx_bufs[] = {
		{.buf = NULL, .len = header_len},
		{.buf = body, .len = body_len},
	};
	const struct spi_buf_set tx = {.buffers = tx_bufs, .count = ARRAY_SIZE(tx_bufs)};
	const struct spi_buf_set rx = {.buffers = rx_bufs, .count = ARRAY_SIZE(rx_bufs)};
	int ret;

	if ((header == NULL) || (header_len == 0U) || (body == NULL) || (body_len == 0U)) {
		return remember_io(data, -EINVAL);
	}

	/* The vendor HAL can ignore the callback result. Zero stale input and
	 * preserve the fault so that the enclosing operation cannot succeed.
	 */
	(void)memset(body, 0, body_len);
	if (data->io_error != 0) {
		return DWT_ERROR;
	}

	ret = spi_transceive_dt(data->spi, &tx, &rx);
	if (ret != 0) {
		(void)memset(body, 0, body_len);
	}
	return remember_io(data, ret);
}

/**
 * @brief Write a vendor command/header, optional payload and optional CRC.
 * @param header_len SPI header length.
 * @param header SPI header bytes.
 * @param body_len Number of payload bytes, zero for a fast command.
 * @param body Payload (may be NULL for a fast command).
 * @param with_crc Append a CRC byte when true.
 * @param crc CRC byte calculated by the vendor HAL.
 * @return Vendor success or failure code.
 */
static int32_t hal_spi_write_common(uint16_t header_len, const uint8_t *header,
				    uint16_t body_len, const uint8_t *body,
				    bool with_crc, uint8_t crc)
{
	struct dw3110_data *data = hal_device->data;
	/* Zephyr's SPI API uses void * for TX buffers. It never writes to the
	 * header or payload. This is a localized const-qualification deviation.
	 */
	struct spi_buf bufs[3] = {{.buf = (void *)header, .len = header_len}};
	size_t count = 1U;
	int ret;

	if ((header == NULL) || (header_len == 0U) || ((body_len > 0U) && (body == NULL))) {
		return remember_io(data, -EINVAL);
	}
	if (data->io_error != 0) {
		return DWT_ERROR;
	}

	if (body_len > 0U) {
		bufs[count].buf = (void *)body;
		bufs[count].len = body_len;
		++count;
	}
	if (with_crc) {
		bufs[count].buf = &crc;
		bufs[count].len = sizeof(crc);
		++count;
	}

	const struct spi_buf_set tx = {.buffers = bufs, .count = count};

	ret = spi_write_dt(data->spi, &tx);
	return remember_io(data, ret);
}

/**
 * @brief Vendor SPI write callback.
 * @param header_len SPI header length.
 * @param header Header bytes.
 * @param body_len Payload length (may be zero).
 * @param body Payload bytes.
 * @return Vendor success or failure code.
 */
static int32_t hal_spi_write(uint16_t header_len, const uint8_t *header,
			     uint16_t body_len, const uint8_t *body)
{
	return hal_spi_write_common(header_len, header, body_len, body, false, 0U);
}

/**
 * @brief Vendor SPI write-with-CRC callback.
 * @param header_len SPI header length.
 * @param header Header bytes.
 * @param body_len Payload length.
 * @param body Payload bytes.
 * @param crc Vendor-calculated CRC byte.
 * @return Vendor success or failure code.
 */
static int32_t hal_spi_write_crc(uint16_t header_len, const uint8_t *header,
				 uint16_t body_len, const uint8_t *body, uint8_t crc)
{
	return hal_spi_write_common(header_len, header, body_len, body, true, crc);
}

/** @brief Select the startup SPI configuration; mutex held. */
static void hal_spi_slow(void)
{
	struct dw3110_data *data = hal_device->data;

	data->spi = &data->slow_spi;
}

/** @brief Select the normal SPI configuration after PLL lock; mutex held. */
static void hal_spi_fast(void)
{
	struct dw3110_data *data = hal_device->data;
	const struct dw3110_config *config = hal_device->config;

	data->spi = &config->spi;
}

/**
 * @brief Wake a device via active-low CS before the vendor probe.
 * @note The UWB bus has one device. The pulse occurs outside an SPI transfer.
 */
static void hal_wakeup(void)
{
	const struct dw3110_config *config = hal_device->config;
	struct dw3110_data *data = hal_device->data;
	const struct gpio_dt_spec *cs = &config->spi.config.cs.gpio;
	int ret = gpio_pin_set_dt(cs, 1);

	if (ret == 0) {
		k_busy_wait(600U);
		ret = gpio_pin_set_dt(cs, 0);
		k_msleep(2);
	}
	(void)remember_io(data, ret);
}

/**
 * @brief Vendor IRQ critical-section hook.
 * @return Dummy saved state: the IRQ never calls the HAL.
 * @note The outer device mutex serializes all HAL calls. Disabling MCU IRQs
 * would be unsafe with interrupt-driven SPIM; our GPIO ISR only gives a semaphore.
 */
decaIrqStatus_t decamutexon(void)
{
	return 0;
}

/**
 * @brief Restore vendor IRQ state (no additional masking is needed).
 * @param state State returned by decamutexon().
 */
void decamutexoff(decaIrqStatus_t state)
{
	ARG_UNUSED(state);
}

/**
 * @brief Vendor millisecond delay in thread context.
 * @param time_ms Delay in milliseconds.
 */
void deca_sleep(unsigned int time_ms)
{
	k_sleep(K_MSEC(time_ms));
}

/**
 * @brief Vendor short RF calibration delay.
 * @param time_us Delay in microseconds (vendor uses short delays).
 */
void deca_usleep(unsigned long time_us)
{
	k_busy_wait((uint32_t)time_us);
}

/** Vendor's callback interface; owned for the lifetime of the HAL. */
static struct dwt_spi_s hal_spi = {
	.readfromspi = hal_spi_read,
	.writetospi = hal_spi_write,
	.writetospiwithcrc = hal_spi_write_crc,
	.setslowrate = hal_spi_slow,
	.setfastrate = hal_spi_fast,
};

/**
 * @brief GPIO IRQ handler. No SPI, vendor API or blocking calls from ISR.
 * @param port GPIO controller (unused).
 * @param cb Callback embedded in runtime data.
 * @param pins GPIO event mask (unused; callback has one pin).
 */
static void dw3110_irq_handler(const struct device *port, struct gpio_callback *cb,
			       gpio_port_pins_t pins)
{
	struct dw3110_data *data = CONTAINER_OF(cb, struct dw3110_data, irq_callback);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	(void)atomic_inc(&data->irq_count);
	k_sem_give(&data->event);
}

/**
 * @brief Hold RSTn asserted when communication or calibration is unsafe.
 * @param dev DW3110 device; mutex held.
 * @param error Original negative failure code.
 * @return Original failure, or GPIO failure if it was the only failure.
 */
static int dw3110_fault(const struct device *dev, int error)
{
	const struct dw3110_config *config = dev->config;
	struct dw3110_data *data = dev->data;
	int ret;

	data->configured = false;
	ret = gpio_pin_configure_dt(&config->reset, GPIO_OUTPUT_ACTIVE | GPIO_OPEN_DRAIN);
	if (ret != 0) {
		LOG_ERR("Unable to hold DW3110 reset: %d", ret);
	}
	return (error != 0) ? error : ret;
}

/**
 * @brief Apply hardware reset, then release the bidirectional RSTn line.
 * @param dev DW3110 device; mutex held.
 * @return 0 or a negative GPIO error.
 */
static int dw3110_reset(const struct device *dev)
{
	const struct dw3110_config *config = dev->config;
	int ret = gpio_pin_configure_dt(&config->reset,
					GPIO_OUTPUT_ACTIVE | GPIO_OPEN_DRAIN);

	if (ret == 0) {
		k_msleep(10);
		ret = gpio_pin_configure_dt(&config->reset, GPIO_INPUT);
		if (ret == 0) {
			k_msleep(50);
		}
	}
	return ret;
}

/**
 * @brief Translate the public PHY profile into the pinned vendor configuration.
 * @param radio Public radio settings.
 * @param[out] phy Vendor configuration; initialized by this function.
 * @return 0 or negative errno for unsupported settings.
 */
static int dw3110_phy_config(const struct dw3110_radio_config *radio, dwt_config_t *phy)
{
	if ((radio == NULL) || ((radio->channel != 5U) && (radio->channel != 9U))) {
		return -EINVAL;
	}

	*phy = (dwt_config_t){
		.chan = radio->channel,
		.txCode = 9U,
		.rxCode = 9U,
		.sfdType = DWT_SFD_DW_8,
		.phrMode = DWT_PHRMODE_STD,
		.phrRate = DWT_PHRRATE_STD,
		.stsMode = DWT_STS_MODE_OFF,
		.stsLength = DWT_STS_LEN_64,
		.pdoaMode = DWT_PDOA_M0,
	};

	switch (radio->profile) {
	case DW3110_PHY_128_6M8:
		phy->txPreambLength = DWT_PLEN_128;
		phy->rxPAC = DWT_PAC8;
		phy->dataRate = DWT_BR_6M8;
		phy->sfdTO = 129U; /* 128 + 1 + 8 - 8 */
		break;
	case DW3110_PHY_1024_850K:
		phy->txPreambLength = DWT_PLEN_1024;
		phy->rxPAC = DWT_PAC32;
		phy->dataRate = DWT_BR_850K;
		phy->sfdTO = 1001U; /* 1024 + 1 + 8 - 32 */
		break;
	default:
		return -ENOTSUP;
	}
	return 0;
}

/**
 * @brief Initialize vendor HAL with the exact DW3110 C0 silicon identity.
 * @param dev Device; mutex held and radio unconfigured.
 * @param phy Validated vendor PHY configuration.
 * @param radio Public RF and antenna settings.
 * @return 0 or negative errno; error stage is logged.
 */
static int dw3110_configure_locked(const struct device *dev, dwt_config_t *phy,
				   const struct dw3110_radio_config *radio)
{
	struct dw3110_data *data = dev->data;
	const struct dw3110_config *config = dev->config;
	/* The legacy HAL's driver_list is not const-correct. The descriptor is
	 * read-only; the cast is isolated to the vendor API boundary.
	 */
	static struct dwt_driver_s *driver_list[] = {(struct dwt_driver_s *)&dw3000_driver};
	struct dwt_probe_s probe = {
		.dw = NULL,
		.spi = &hal_spi,
		.wakeup_device_with_io = hal_wakeup,
		.driver_list = driver_list,
		.dw_driver_num = (uint8_t)ARRAY_SIZE(driver_list),
	};
	dwt_txconfig_t tx_rf = {
		.PGdly = radio->pg_delay,
		.power = radio->tx_power,
		.PGcount = 0U, /* fixed reference PG delay, no automatic power changes */
	};
	int64_t deadline;
	int ret;
	int32_t hal_ret;
	bool idle = false;

	data->configured = false;
	data->io_error = 0;
	data->device_id = 0U;
	data->last_status = 0U;
	hal_spi_slow();
	k_sem_reset(&data->event);

	ret = dw3110_reset(dev);
	if (ret != 0) {
		LOG_ERR("DW3110 reset failed: %d", ret);
		return ret;
	}

	hal_ret = dwt_probe(&probe);
	if ((hal_ret != DWT_SUCCESS) || (data->io_error != 0)) {
		LOG_ERR("DW3110 probe failed: HAL=%d SPI=%d", (int)hal_ret, data->io_error);
		return (data->io_error != 0) ? data->io_error : -ENODEV;
	}
	data->device_id = dwt_readdevid();
	if (data->io_error != 0) {
		return data->io_error;
	}
	if (data->device_id != DW3110_DEVICE_ID) {
		LOG_ERR("Unsupported DW device 0x%08x", (unsigned int)data->device_id);
		return -ENODEV;
	}

	deadline = k_uptime_get() + (int64_t)DW3110_IDLE_TIMEOUT_MS;
	do {
		idle = (dwt_checkidlerc() != 0U);
		if ((data->io_error != 0) || idle) {
			break;
		}
		k_msleep(1);
	} while (k_uptime_get() < deadline);
	if (data->io_error != 0) {
		return data->io_error;
	}
	if (!idle) {
		LOG_ERR("DW3110 IDLE_RC timeout");
		return -ETIMEDOUT;
	}

	hal_ret = dwt_initialise(DWT_DW_INIT);
	if ((hal_ret != DWT_SUCCESS) || (data->io_error != 0)) {
		LOG_ERR("DW3110 initialization failed: HAL=%d SPI=%d",
			(int)hal_ret, data->io_error);
		return (data->io_error != 0) ? data->io_error : -EIO;
	}

	/* Keep the SPI clock at <=2 MHz until the PLL has locked. The vendor
	 * configure routine performs both PLL and RX PGF calibration.
	 */
	hal_ret = dwt_configure(phy);
	data->last_status = dwt_readsysstatuslo();
	if ((hal_ret != DWT_SUCCESS) || (data->io_error != 0) ||
	    ((data->last_status & (uint32_t)DWT_INT_CP_LOCK_BIT_MASK) == 0U)) {
		LOG_ERR("DW3110 PLL/PGF failed: HAL=%d SPI=%d status=0x%08x",
			(int)hal_ret, data->io_error, (unsigned int)data->last_status);
		return (data->io_error != 0) ? data->io_error : -EIO;
	}

	hal_spi_fast();
	/* Confirm that the normal SPI descriptor works before enabling RF. */
	if ((dwt_readdevid() != DW3110_DEVICE_ID) || (data->io_error != 0)) {
		LOG_ERR("DW3110 normal-speed SPI ID verification failed");
		return (data->io_error != 0) ? data->io_error : -EIO;
	}

	dwt_configuretxrf(&tx_rf);
	dwt_settxantennadelay(radio->tx_antenna_delay);
	dwt_setrxantennadelay(radio->rx_antenna_delay);
	dwt_setpreambledetecttimeout(0U);
	dwt_setinterrupt(DW3110_IRQ_EVENTS, 0U, DWT_ENABLE_INT_ONLY);
	dwt_writesysstatuslo(DW3110_CLEAR_EVENTS);
	if (data->io_error != 0) {
		return data->io_error;
	}

	data->configured = true;
	LOG_INF("DW3110 ready: ID=0x%08x SPI=%u Hz CH=%u",
		(unsigned int)data->device_id, (unsigned int)config->spi.config.frequency,
		(unsigned int)radio->channel);
	return 0;
}

/**
 * @brief Device API implementation: validate and configure the radio.
 * @param dev DW3110 device.
 * @param radio Public radio configuration.
 * @return 0 or negative errno.
 */
static int dw3110_configure_impl(const struct device *dev,
				  const struct dw3110_radio_config *radio)
{
	struct dw3110_data *data = dev->data;
	dwt_config_t phy;
	int ret = dw3110_phy_config(radio, &phy);
	int unlock_ret;

	if (ret != 0) {
		return ret;
	}
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	ret = dw3110_configure_locked(dev, &phy, radio);
	if (ret != 0) {
		ret = dw3110_fault(dev, ret);
	}
	unlock_ret = k_mutex_unlock(&data->mutex);
	return (ret != 0) ? ret : unlock_ret;
}

/**
 * @brief Decode the five-byte little-endian hardware timestamp.
 * @param bytes Exactly five bytes from the vendor timestamp API.
 * @return Unsigned 40-bit timestamp in a 64-bit container.
 */
static uint64_t dw3110_timestamp(const uint8_t bytes[DW3110_TIMESTAMP_BYTES])
{
	uint64_t value = 0U;

	for (size_t i = 0U; i < DW3110_TIMESTAMP_BYTES; ++i) {
		value |= (uint64_t)bytes[i] << (8U * i);
	}
	return value;
}

/**
 * @brief Prepare a new operation with no stale status or semaphore event.
 * @param data Runtime data; mutex held.
 * @return 0 or negative errno.
 */
static int dw3110_prepare(struct dw3110_data *data)
{
	if (!data->configured) {
		return -EACCES;
	}
	data->io_error = 0;
	data->last_status = 0U;
	dwt_forcetrxoff();
	dwt_writesysstatuslo(DW3110_CLEAR_EVENTS);
	k_sem_reset(&data->event);
	return data->io_error;
}

/**
 * @brief Wait for completion via IRQ notifications and bounded status checks.
 * @param data Runtime data; mutex held.
 * @param complete Required status bits (all must be present).
 * @param receive True for receive operations, false for transmit.
 * @param timeout_ms Software deadline in milliseconds.
 * @return 0, -ETIMEDOUT, -EBADMSG, or negative transport/radio error.
 */
static int dw3110_wait(struct dw3110_data *data, uint32_t complete,
			bool receive, uint32_t timeout_ms)
{
	const int64_t deadline = k_uptime_get() + (int64_t)timeout_ms;
	int64_t remaining;
	int ret;

	for (;;) {
		data->last_status = dwt_readsysstatuslo();
		if (data->io_error != 0) {
			return data->io_error;
		}
		if ((data->last_status & DW3110_FATAL_EVENTS) != 0U) {
			return -EIO;
		}
		if (receive && ((data->last_status & DW3110_RX_ERRORS) != 0U)) {
			return -EBADMSG;
		}
		if ((data->last_status & complete) == complete) {
			return 0;
		}
		if (receive && ((data->last_status & DW3110_RX_TIMEOUTS) != 0U)) {
			return -ETIMEDOUT;
		}
		remaining = deadline - k_uptime_get();
		if (remaining <= 0) {
			return -ETIMEDOUT;
		}
		ret = k_sem_take(&data->event, K_MSEC(MIN(remaining, (int64_t)DW3110_POLL_MS)));
		if ((ret != 0) && (ret != -EAGAIN)) {
			return ret;
		}
	}
}

/**
 * @brief Leave the radio idle after an operation; fail closed on SPI errors.
 * @param dev DW3110 device; mutex held.
 * @param ret Operation return code.
 * @return Operation error, cleanup error, or zero.
 */
static int dw3110_finish(const struct device *dev, int ret)
{
	struct dw3110_data *data = dev->data;

	if (!data->configured) {
		return ret;
	}
	if (data->io_error != 0) {
		return dw3110_fault(dev, data->io_error);
	}
	if (ret == -EIO) {
		return dw3110_fault(dev, ret);
	}

	dwt_forcetrxoff();
	dwt_writesysstatuslo(DW3110_CLEAR_EVENTS);
	if (data->io_error != 0) {
		return dw3110_fault(dev, data->io_error);
	}
	return ret;
}

/**
 * @brief Device API implementation: immediate TX with actual TX timestamp.
 * @param dev DW3110 device.
 * @param frame MAC frame bytes, excluding FCS.
 * @param length MAC frame length.
 * @param timeout_ms Completion deadline in milliseconds.
 * @param[out] timestamp Actual TX timestamp, published only on success.
 * @return 0 or negative errno.
 */
static int dw3110_tx_impl(const struct device *dev, const uint8_t *frame, size_t length,
			   uint32_t timeout_ms, uint64_t *timestamp)
{
	struct dw3110_data *data = dev->data;
	uint8_t tx_buf[DW3110_MAX_FRAME_SIZE];
	uint8_t ts[DW3110_TIMESTAMP_BYTES] = {0U};
	int ret;
	int unlock_ret;

	if ((frame == NULL) || (timestamp == NULL) || (length == 0U) ||
	    (length > DW3110_MAX_FRAME_SIZE) || (timeout_ms == 0U) ||
	    (timeout_ms > DW3110_MAX_TIMEOUT_MS)) {
		return -EINVAL;
	}

	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	ret = dw3110_prepare(data);
	if (ret == 0) {
		/* The HAL TX pointer is mutable, so use a bounded, owned RAM copy. */
		(void)memcpy(tx_buf, frame, length);
		if (dwt_writetxdata((uint16_t)length, tx_buf, 0U) != DWT_SUCCESS) {
			ret = -EIO;
		}
	}
	if (ret == 0) {
		dwt_writetxfctrl((uint16_t)(length + DW3110_FCS_LEN), 0U, 1U);
		if (data->io_error != 0) {
			ret = data->io_error;
		} else if (dwt_starttx(DWT_START_TX_IMMEDIATE) != DWT_SUCCESS) {
			ret = -EIO;
		} else {
			ret = dw3110_wait(data, (uint32_t)DWT_INT_TXFRS_BIT_MASK,
					  false, timeout_ms);
		}
	}
	if (ret == 0) {
		dwt_readtxtimestamp(ts);
		ret = data->io_error;
	}
	ret = dw3110_finish(dev, ret);
	if (ret == 0) {
		*timestamp = dw3110_timestamp(ts);
	}
	unlock_ret = k_mutex_unlock(&data->mutex);
	return (ret != 0) ? ret : unlock_ret;
}

/**
 * @brief Device API implementation: RX one CRC/CIA-valid frame.
 * @param dev DW3110 device.
 * @param[out] frame Caller-owned buffer, excluding FCS.
 * @param capacity Buffer size.
 * @param[out] length Received MAC frame length (zero on error).
 * @param timeout_ms Completion deadline in milliseconds.
 * @param[out] timestamp Actual adjusted RX timestamp on success.
 * @return 0 or negative errno.
 */
static int dw3110_rx_impl(const struct device *dev, uint8_t *frame, size_t capacity,
			   size_t *length, uint32_t timeout_ms, uint64_t *timestamp)
{
	struct dw3110_data *data = dev->data;
	uint8_t ts[DW3110_TIMESTAMP_BYTES] = {0U};
	uint8_t ranging = 0U;
	uint16_t psdu_length;
	size_t payload_length = 0U;
	int ret;
	int unlock_ret;

	if (length != NULL) {
		*length = 0U;
	}
	if ((frame == NULL) || (capacity == 0U) || (length == NULL) || (timestamp == NULL) ||
	    (timeout_ms == 0U) || (timeout_ms > DW3110_MAX_TIMEOUT_MS)) {
		return -EINVAL;
	}

	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	ret = dw3110_prepare(data);
	if (ret == 0) {
		/* 1 UUS = 1.0256 us. Hardware timeout slightly exceeds host deadline.
		 * Host deadline and force-off also cover a lost completion IRQ.
		 */
		dwt_setrxtimeout(timeout_ms * 1000U);
		if (data->io_error != 0) {
			ret = data->io_error;
		} else if (dwt_rxenable(DWT_START_RX_IMMEDIATE) != DWT_SUCCESS) {
			ret = -EIO;
		} else {
			ret = dw3110_wait(data, DW3110_RX_COMPLETE, true, timeout_ms);
		}
	}
	if (ret == 0) {
		psdu_length = dwt_getframelength(&ranging);
		if (data->io_error != 0) {
			ret = data->io_error;
		} else if ((psdu_length <= DW3110_FCS_LEN) ||
			   (psdu_length > (DW3110_MAX_FRAME_SIZE + DW3110_FCS_LEN))) {
			ret = -EMSGSIZE;
		} else {
			payload_length = (size_t)(psdu_length - DW3110_FCS_LEN);
			if (payload_length > capacity) {
				ret = -EMSGSIZE;
			}
		}
	}
	if (ret == 0) {
		dwt_readrxdata(frame, (uint16_t)payload_length, 0U);
		dwt_readrxtimestamp_ipatov(ts);
		ret = data->io_error;
	}
	ret = dw3110_finish(dev, ret);
	if (ret == 0) {
		*length = payload_length;
		*timestamp = dw3110_timestamp(ts);
	}
	unlock_ret = k_mutex_unlock(&data->mutex);
	return (ret != 0) ? ret : unlock_ret;
}

/**
 * @brief Device API implementation: return cached diagnostic state.
 * @param dev DW3110 device.
 * @param[out] info Destination for diagnostic state.
 * @return 0 or negative errno.
 */
static int dw3110_info_impl(const struct device *dev, struct dw3110_info *info)
{
	struct dw3110_data *data = dev->data;
	int ret;

	if (info == NULL) {
		return -EINVAL;
	}
	ret = k_mutex_lock(&data->mutex, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	info->device_id = data->device_id;
	info->last_status = data->last_status;
	info->irq_count = (uint32_t)atomic_get(&data->irq_count);
	info->configured = data->configured;
	return k_mutex_unlock(&data->mutex);
}

/** @brief Native Zephyr device's raw UWB operations. */
static DEVICE_API(dw3110, dw3110_api) = {
	.configure = dw3110_configure_impl,
	.tx = dw3110_tx_impl,
	.rx = dw3110_rx_impl,
	.get_info = dw3110_info_impl,
};

/**
 * @brief Initialize the Zephyr device's SPI and GPIO resources.
 * @param dev Device registered through Devicetree.
 * @return 0 or negative errno; RF remains unconfigured until configure().
 */
static int dw3110_init(const struct device *dev)
{
	const struct dw3110_config *config = dev->config;
	struct dw3110_data *data = dev->data;
	int ret;

	if (!spi_is_ready_dt(&config->spi) || !gpio_is_ready_dt(&config->reset) ||
	    !gpio_is_ready_dt(&config->irq)) {
		return -ENODEV;
	}
	ret = k_mutex_init(&data->mutex);
	if (ret != 0) {
		return ret;
	}
	ret = k_sem_init(&data->event, 0U, 1U);
	if (ret != 0) {
		return ret;
	}
	data->slow_spi = config->spi;
	data->slow_spi.config.frequency = MIN(config->spi.config.frequency, DW3110_SLOW_SPI_HZ);
	data->spi = &data->slow_spi;
	ret = gpio_pin_configure_dt(&config->spi.config.cs.gpio, GPIO_OUTPUT_INACTIVE);
	if (ret != 0) {
		return ret;
	}
	/* Keep RF in reset until explicitly configured. */
	ret = gpio_pin_configure_dt(&config->reset, GPIO_OUTPUT_ACTIVE | GPIO_OPEN_DRAIN);
	if (ret != 0) {
		return ret;
	}
	ret = gpio_pin_configure_dt(&config->irq, GPIO_INPUT);
	if (ret != 0) {
		return ret;
	}
	gpio_init_callback(&data->irq_callback, dw3110_irq_handler, BIT(config->irq.pin));
	ret = gpio_add_callback(config->irq.port, &data->irq_callback);
	if (ret != 0) {
		return ret;
	}
	ret = gpio_pin_interrupt_configure_dt(&config->irq, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		int remove_ret = gpio_remove_callback(config->irq.port, &data->irq_callback);

		if (remove_ret != 0) {
			LOG_ERR("DW3110 IRQ callback cleanup failed: %d", remove_ret);
		}
		return ret;
	}
	hal_device = dev;
	return 0;
}

/** @brief Instantiate the driver with board-derived SPI and GPIO resources. */
#define DW3110_DEFINE(inst) \
	static struct dw3110_data dw3110_data_##inst; \
	static const struct dw3110_config dw3110_config_##inst = { \
		.spi = SPI_DT_SPEC_GET(DT_DRV_INST(inst), SPI_WORD_SET(8) | SPI_TRANSFER_MSB), \
		.reset = GPIO_DT_SPEC_INST_GET(inst, reset_gpios), \
		.irq = GPIO_DT_SPEC_INST_GET(inst, irq_gpios), \
	}; \
	DEVICE_DT_INST_DEFINE(inst, dw3110_init, NULL, &dw3110_data_##inst, \
			      &dw3110_config_##inst, POST_KERNEL, CONFIG_DW3110_INIT_PRIORITY, \
			      &dw3110_api);

DT_INST_FOREACH_STATUS_OKAY(DW3110_DEFINE)
