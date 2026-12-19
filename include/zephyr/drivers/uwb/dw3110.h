/*
 * Copyright (c) 2026 A Blue Thing In The Cloud S.L.U.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Thread-context API for a DW3110 HRP-UWB transceiver.
 * @defgroup dw3110 DW3110 raw UWB radio
 * @ingroup io_interfaces
 * @{
 */
#ifndef ZEPHYR_INCLUDE_DRIVERS_UWB_DW3110_H_
#define ZEPHYR_INCLUDE_DRIVERS_UWB_DW3110_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/** IEEE 802.15.4 standard PHR PSDU limit, excluding the two-byte FCS. */
#define DW3110_MAX_FRAME_SIZE 125U
/** Maximum duration of a blocking radio operation, in milliseconds. */
#define DW3110_MAX_TIMEOUT_MS 500U
/** Native, wrapping 40-bit timestamp mask (device time units). */
#define DW3110_TIMESTAMP_MASK UINT64_C(0xffffffffff)

/** @brief Supported non-STS, standard-PHR HRP-UWB PHY profiles. */
enum dw3110_phy_profile {
	DW3110_PHY_128_6M8,    /**< 128-symbol preamble, PAC8, 6.8 Mbit/s. */
	DW3110_PHY_1024_850K,  /**< 1024-symbol preamble, PAC32, 850 kbit/s. */
};

/** @brief Radio settings; antenna delays and TX RF values are board-specific. */
struct dw3110_radio_config {
	enum dw3110_phy_profile profile; /**< PHY profile shared by both peers. */
	uint8_t channel;               /**< HRP-UWB channel: 5 or 9. */
	uint16_t tx_antenna_delay;      /**< TX delay in DW3110 device time units. */
	uint16_t rx_antenna_delay;      /**< RX delay in DW3110 device time units. */
	uint8_t pg_delay;               /**< Pulse-generator delay register value. */
	uint32_t tx_power;              /**< TX power register value; not dBm. */
};

/** @brief Cached diagnostic snapshot; safe to inspect after failed operations. */
struct dw3110_info {
	uint32_t device_id;    /**< Last identified chip ID, zero before probe. */
	uint32_t last_status;  /**< Last observed low SYS_STATUS word. */
	uint32_t irq_count;    /**< Cumulative GPIO IRQ edges since boot (wraps). */
	bool configured;       /**< Radio completed initialization and calibration. */
};

/** @brief Driver methods. Calls serialize individual operations internally. */
__subsystem struct dw3110_driver_api {
	/** Apply radio configuration after a hardware reset. */
	int (*configure)(const struct device *dev, const struct dw3110_radio_config *config);
	/** Send a frame and obtain its actual hardware TX timestamp. */
	int (*tx)(const struct device *dev, const uint8_t *frame, size_t length,
		  uint32_t timeout_ms, uint64_t *timestamp);
	/** Receive a CRC-valid frame and its actual hardware RX timestamp. */
	int (*rx)(const struct device *dev, uint8_t *frame, size_t capacity,
		  size_t *length, uint32_t timeout_ms, uint64_t *timestamp);
	/** Obtain diagnostic state without changing the radio. */
	int (*get_info)(const struct device *dev, struct dw3110_info *info);
};

/**
 * @brief Reset, identify, initialize and configure the radio, including RF calibration.
 * @param dev Ready device with compatible qorvo,dw3110.
 * @param config Valid configuration, consumed synchronously; caller retains ownership.
 * @return 0 on success; negative errno on invalid configuration, reset, SPI or RF failure.
 * @note Call in thread context. Failed configuration prevents TX/RX until configured again.
 */
static inline int dw3110_configure(const struct device *dev,
				   const struct dw3110_radio_config *config)
{
	const struct dw3110_driver_api *api;

	if ((dev == NULL) || !device_is_ready(dev)) {
		return -ENODEV;
	}

	api = DEVICE_API_GET(dw3110, dev);
	return api->configure(dev, config);
}

/**
 * @brief Transmit a raw MAC frame with hardware-generated FCS.
 * @param dev Ready, configured DW3110 device.
 * @param frame Frame bytes excluding FCS, valid until the call returns.
 * @param length Number of bytes in frame, 1..DW3110_MAX_FRAME_SIZE.
 * @param timeout_ms Completion deadline in ms, 1..DW3110_MAX_TIMEOUT_MS.
 * @param[out] timestamp Actual adjusted 40-bit TX timestamp on success only.
 * @return 0 on success; -ETIMEDOUT, -EIO, -EACCES or another negative errno.
 * @note Thread context only; the ranging client owns the radio for an entire exchange.
 */
static inline int dw3110_tx(const struct device *dev, const uint8_t *frame,
			    size_t length, uint32_t timeout_ms, uint64_t *timestamp)
{
	const struct dw3110_driver_api *api;

	if ((dev == NULL) || !device_is_ready(dev)) {
		return -ENODEV;
	}

	api = DEVICE_API_GET(dw3110, dev);
	return api->tx(dev, frame, length, timeout_ms, timestamp);
}

/**
 * @brief Receive one CRC-valid frame and its adjusted Ipatov RX timestamp.
 * @param dev Ready, configured DW3110 device.
 * @param[out] frame Destination buffer, valid until the call returns.
 * @param capacity Available buffer bytes (excluding FCS).
 * @param[out] length Received length excluding FCS, zero on failure.
 * @param timeout_ms Completion deadline in ms, 1..DW3110_MAX_TIMEOUT_MS.
 * @param[out] timestamp Adjusted 40-bit RX timestamp on success only.
 * @return 0 on success; -ETIMEDOUT if no frame, -EBADMSG for bad RX/CIA,
 *         -EMSGSIZE for oversized/invalid frame length, or another negative errno.
 * @note Thread context only. A timeout or invalid frame does not require reconfiguration.
 */
static inline int dw3110_rx(const struct device *dev, uint8_t *frame,
			    size_t capacity, size_t *length, uint32_t timeout_ms,
			    uint64_t *timestamp)
{
	const struct dw3110_driver_api *api;

	if ((dev == NULL) || !device_is_ready(dev)) {
		return -ENODEV;
	}

	api = DEVICE_API_GET(dw3110, dev);
	return api->rx(dev, frame, capacity, length, timeout_ms, timestamp);
}

/**
 * @brief Obtain a cached diagnostic snapshot.
 * @param dev Ready DW3110 device.
 * @param[out] info Destination for the diagnostic snapshot.
 * @return 0 on success or negative errno.
 * @note Thread context only; no SPI transfer is performed.
 */
static inline int dw3110_get_info(const struct device *dev, struct dw3110_info *info)
{
	const struct dw3110_driver_api *api;

	if ((dev == NULL) || !device_is_ready(dev)) {
		return -ENODEV;
	}

	api = DEVICE_API_GET(dw3110, dev);
	return api->get_info(dev, info);
}

#ifdef __cplusplus
}
#endif

/** @} */
#endif /* ZEPHYR_INCLUDE_DRIVERS_UWB_DW3110_H_ */
