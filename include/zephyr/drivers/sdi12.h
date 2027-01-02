/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 transport driver interface
 * @ingroup sdi12_transport_interface
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_SDI12_H_
#define ZEPHYR_INCLUDE_DRIVERS_SDI12_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Characters and line timing between the SDI-12 subsystem and the bus
 * @defgroup sdi12_transport_interface SDI-12 transport driver
 * @since 4.6
 * @version 0.1.0
 * @ingroup io_interfaces
 *
 * This interface carries characters between the SDI-12 subsystem and the data
 * line. It owns the line timing of SDI-12 specification version 1.4 section
 * 7.0 and nothing above it. Command composition, addressing, the CRC and the
 * retry rules belong to the subsystem.
 *
 * A transport holds the state of one transfer at a time and does not serialize
 * its callers. The subsystem serializes them per bus, so nothing else may
 * drive a transport directly while the bus is in use.
 *
 * @{
 */

/**
 * @name SDI-12 line timing
 *
 * Values from SDI-12 specification version 1.4, section 7.0. Each carries a
 * tolerance of +/- 400 us except @ref SDI12_CHAR_GAP_MAX_US, which the
 * specification states has no tolerance.
 *
 * @{
 */

/** Minimum time the data line is held spacing to transmit a break. */
#define SDI12_BREAK_MIN_US 12000U

/** Minimum marking after a break before the first character of a command. */
#define SDI12_MARKING_MIN_US 8330U

/** Maximum time to relinquish the data line after the last stop bit. */
#define SDI12_RELEASE_MAX_US 7500U

/** Maximum marking between the stop bit of one character and the next start bit. */
#define SDI12_CHAR_GAP_MAX_US 1660U

/** Time to transmit one ten bit character at the bus bit rate. */
#define SDI12_CHAR_US 8330U

/** Maximum time between the arrival of two consecutive characters. */
#define SDI12_CHAR_PERIOD_MAX_US (SDI12_CHAR_US + SDI12_CHAR_GAP_MAX_US)

/** Maximum time from the last stop bit of a command to the response start bit. */
#define SDI12_RESPONSE_MAX_US 15000U

/** Maximum time a sensor takes to wake up after detecting a break. */
#define SDI12_WAKE_MAX_US 100000U

/** Marking after which a sensor returns to low-power standby. */
#define SDI12_STANDBY_MIN_US 100000U

/** Marking after which the next command must be preceded by a break. */
#define SDI12_BREAK_AFTER_US 87000U

/** Earliest retry after a command receives no response. */
#define SDI12_RETRY_MIN_US 16670U

/** @} */

/** Byte frame format on the SDI-12 data line. */
enum sdi12_format {
	/** 1200 baud, 7 data bits, even parity, 1 stop bit (section 4.1). */
	SDI12_FORMAT_7E1 = 0,
	/** 1200 baud, 8 data bits, no parity, 1 stop bit (section 5.0). */
	SDI12_FORMAT_8N1,
};

/**
 * @brief Callback API for transmitting a break
 *
 * See @a sdi12_transport_send_break() for argument description.
 */
typedef int (*sdi12_api_send_break_t)(const struct device *dev, uint32_t break_us,
				      uint32_t marking_us);

/**
 * @brief Callback API for transmitting characters
 *
 * See @a sdi12_transport_write() for argument description.
 */
typedef int (*sdi12_api_write_t)(const struct device *dev, const uint8_t *buf, size_t len);

/**
 * @brief Callback API for receiving characters
 *
 * See @a sdi12_transport_read() for argument description.
 */
typedef int (*sdi12_api_read_t)(const struct device *dev, uint8_t *buf, size_t len,
				k_timeout_t timeout);

/**
 * @brief Callback API for waiting for a break
 *
 * See @a sdi12_transport_wait_break() for argument description.
 */
typedef int (*sdi12_api_wait_break_t)(const struct device *dev, k_timeout_t timeout);

/**
 * @brief Callback API for selecting the byte frame format
 *
 * See @a sdi12_transport_set_format() for argument description.
 */
typedef int (*sdi12_api_set_format_t)(const struct device *dev, enum sdi12_format format);

/**
 * @driver_ops{SDI-12 transport}
 */
__subsystem struct sdi12_driver_api {
	/**
	 * @driver_ops_mandatory @copybrief sdi12_transport_send_break
	 */
	sdi12_api_send_break_t send_break;
	/**
	 * @driver_ops_mandatory @copybrief sdi12_transport_write
	 */
	sdi12_api_write_t write;
	/**
	 * @driver_ops_mandatory @copybrief sdi12_transport_read
	 */
	sdi12_api_read_t read;
	/**
	 * @driver_ops_optional @copybrief sdi12_transport_wait_break
	 */
	sdi12_api_wait_break_t wait_break;
	/**
	 * @driver_ops_optional @copybrief sdi12_transport_set_format
	 */
	sdi12_api_set_format_t set_format;
};

/**
 * @brief Transmit a break followed by marking
 *
 * Holds the data line spacing for @p break_us, then marking for @p marking_us.
 * Returns once the marking time has elapsed.
 *
 * @param dev SDI-12 transport device
 * @param break_us Spacing time in microseconds, at least @ref SDI12_BREAK_MIN_US
 * @param marking_us Marking time in microseconds, at least @ref SDI12_MARKING_MIN_US
 *
 * @retval 0 Success
 * @retval -EINVAL A timing argument is below the value the specification requires
 * @retval -ENOTSUP The transport cannot hold the line spacing for @p break_us
 * @retval -EIO The transport failed to drive the line
 * @retval -errno The error the underlying controller reported
 */
static inline int sdi12_transport_send_break(const struct device *dev, uint32_t break_us,
					     uint32_t marking_us)
{
	const struct sdi12_driver_api *api = DEVICE_API_GET(sdi12, dev);

	return api->send_break(dev, break_us, marking_us);
}

/**
 * @brief Transmit characters and release the data line
 *
 * Transmits @p len characters with no gap between them exceeding
 * @ref SDI12_CHAR_GAP_MAX_US, then releases the data line within
 * @ref SDI12_RELEASE_MAX_US of the last stop bit. Returns once the line is
 * released.
 *
 * @param dev SDI-12 transport device
 * @param buf Characters to transmit
 * @param len Number of characters in @p buf
 *
 * @retval 0 Success
 * @retval -EINVAL @p len is zero
 * @retval -EIO The transport failed to drive the line
 * @retval -errno The error the underlying controller reported
 */
static inline int sdi12_transport_write(const struct device *dev, const uint8_t *buf, size_t len)
{
	const struct sdi12_driver_api *api = DEVICE_API_GET(sdi12, dev);

	return api->write(dev, buf, len);
}

/**
 * @brief Receive characters until the line goes idle
 *
 * Returns once @p len characters have been received, or once the line has been
 * marking for longer than @ref SDI12_CHAR_PERIOD_MAX_US after at least one
 * character, or once @p timeout elapses.
 *
 * @param dev SDI-12 transport device
 * @param buf Buffer for the received characters
 * @param len Size of @p buf in characters
 * @param timeout Time the whole reception has to complete in
 *
 * @retval -EINVAL @p len is zero
 * @retval -EIO A parity or framing error occurred
 * @return Number of characters received, zero or more
 */
static inline int sdi12_transport_read(const struct device *dev, uint8_t *buf, size_t len,
				       k_timeout_t timeout)
{
	const struct sdi12_driver_api *api = DEVICE_API_GET(sdi12, dev);

	return api->read(dev, buf, len, timeout);
}

/**
 * @brief Wait for a break on the data line
 *
 * Returns once the data line has been spacing for long enough to be a break,
 * discarding whatever the line carried until then. Only the sensor role needs
 * this operation.
 *
 * @param dev SDI-12 transport device
 * @param timeout Time to wait for a break
 *
 * @retval 0 A break was received
 * @retval -EAGAIN @p timeout elapsed without a break
 * @retval -ENOSYS The transport does not implement this operation
 */
static inline int sdi12_transport_wait_break(const struct device *dev, k_timeout_t timeout)
{
	const struct sdi12_driver_api *api = DEVICE_API_GET(sdi12, dev);

	if (api->wait_break == NULL) {
		return -ENOSYS;
	}

	return api->wait_break(dev, timeout);
}

/**
 * @brief Select the byte frame format
 *
 * The transport starts in @ref SDI12_FORMAT_7E1. Only the transparent mode of
 * section 4.4.14 and the binary responses of section 5.0 need another format.
 *
 * @param dev SDI-12 transport device
 * @param format Frame format to select
 *
 * @retval 0 Success
 * @retval -ENOSYS The transport does not implement this operation
 * @retval -ENOTSUP The transport cannot produce @p format
 * @retval -errno The error the underlying controller reported
 */
static inline int sdi12_transport_set_format(const struct device *dev, enum sdi12_format format)
{
	const struct sdi12_driver_api *api = DEVICE_API_GET(sdi12, dev);

	if (api->set_format == NULL) {
		return -ENOSYS;
	}

	return api->set_format(dev, format);
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_SDI12_H_ */
