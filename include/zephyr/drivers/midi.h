/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi.h
 * @brief Generic MIDI device driver interface.
 * @ingroup midi_interface
 *
 * Defines a transport-independent Zephyr device API exchanging Universal MIDI
 * Packets (``struct midi_ump`` from ``<zephyr/audio/midi.h>``).
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MIDI_H_
#define ZEPHYR_INCLUDE_DRIVERS_MIDI_H_

#include <errno.h>
#include <stdint.h>

#include <zephyr/audio/midi.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup midi_interface MIDI Driver Interface
 * @ingroup io_interfaces
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Application callbacks for a MIDI device.
 *
 * Instances of this structure may reside in read-only memory (ROM).
 */
struct midi_ops {
	/**
	 * @brief Invoked when a complete Universal MIDI Packet is received.
	 *
	 * @param dev       MIDI device instance.
	 * @param ump       Received Universal MIDI Packet.
	 * @param user_data Opaque pointer supplied to midi_set_ops().
	 */
	void (*rx_packet_cb)(const struct device *dev, const struct midi_ump ump, void *user_data);
};

/**
 * @brief Buffer overrun counters reported by a MIDI device.
 */
struct midi_stats {
	/** @brief Number of incoming wire bytes dropped due to a full RX queue. */
	uint32_t rx_overruns;
	/** @brief Number of normal TX packets rejected due to a full TX buffer. */
	uint32_t tx_overruns;
	/** @brief Number of System Real-Time TX packets rejected due to a full RT buffer. */
	uint32_t tx_rt_overruns;
};

/**
 * @brief Driver callback type for registering application callbacks.
 *
 * @param dev       MIDI device instance.
 * @param ops       Pointer to callback table, or NULL to clear callbacks.
 * @param user_data Opaque pointer forwarded to callbacks.
 * @return 0 on success, or negative errno on failure.
 */
typedef int (*midi_set_ops_t)(const struct device *dev, const struct midi_ops *ops,
			      void *user_data);

/**
 * @brief Driver callback type for transmitting a Universal MIDI Packet.
 *
 * @param dev MIDI device instance.
 * @param ump Universal MIDI Packet to transmit.
 * @return 0 on success, or negative errno on failure.
 */
typedef int (*midi_send_t)(const struct device *dev, const struct midi_ump ump);

/**
 * @brief Driver callback type for processing incoming MIDI data.
 *
 * @param dev     MIDI device instance.
 * @param timeout Maximum duration to wait for incoming data (e.g. ``K_FOREVER``
 *                or ``K_NO_WAIT``).
 * @return 0 on success, or negative errno on timeout or failure.
 */
typedef int (*midi_process_t)(const struct device *dev, k_timeout_t timeout);

/**
 * @brief Driver callback type for reading overrun diagnostic counters.
 *
 * @param dev   MIDI device instance.
 * @param stats Output structure receiving current counter values.
 * @return 0 on success, or negative errno on failure.
 */
typedef int (*midi_get_stats_t)(const struct device *dev, struct midi_stats *stats);

/**
 * @brief Driver callback type for clearing overrun diagnostic counters.
 *
 * @param dev MIDI device instance.
 * @return 0 on success, or negative errno on failure.
 */
typedef int (*midi_reset_stats_t)(const struct device *dev);

/**
 * @brief MIDI device driver API vtable.
 */
__subsystem struct midi_driver_api {
	/** @brief Register application receive callbacks. */
	midi_set_ops_t set_ops;
	/** @brief Transmit a Universal MIDI Packet. */
	midi_send_t send;
	/** @brief Process pending incoming MIDI data. */
	midi_process_t process;
	/** @brief Read buffer overrun statistics. */
	midi_get_stats_t get_stats;
	/** @brief Reset buffer overrun statistics to zero. */
	midi_reset_stats_t reset_stats;
};

/**
 * @brief Register application callbacks and user context for a MIDI device.
 *
 * @param dev       MIDI device instance.
 * @param ops       Pointer to callback structure (may reside in ROM), or NULL
 *                  to unregister callbacks.
 * @param user_data Opaque pointer passed to each callback invocation.
 * @return 0 on success, ``-EINVAL`` if ``dev`` is NULL, or ``-ENOSYS`` if not
 *         implemented by the driver.
 */
static inline int midi_set_ops(const struct device *dev, const struct midi_ops *ops,
			       void *user_data)
{
	const struct midi_driver_api *api;

	if (dev == NULL) {
		return -EINVAL;
	}

	api = DEVICE_API_GET(midi, dev);
	if (api->set_ops == NULL) {
		return -ENOSYS;
	}

	return api->set_ops(dev, ops, user_data);
}

/**
 * @brief Transmit a Universal MIDI Packet on a MIDI device.
 *
 * Enqueues the entire packet atomically or fails immediately with ``-ENOBUFS``
 * without transmitting partial wire bytes.
 *
 * @param dev MIDI device instance.
 * @param ump Universal MIDI Packet to transmit.
 * @return 0 on success, ``-ENOBUFS`` if the TX buffer lacks space,
 *         ``-ENOTSUP`` for unsupported UMP message types, ``-EINVAL`` for
 *         invalid arguments, or ``-ENOSYS`` if not implemented.
 */
static inline int midi_send(const struct device *dev, const struct midi_ump ump)
{
	const struct midi_driver_api *api;

	if (dev == NULL) {
		return -EINVAL;
	}

	api = DEVICE_API_GET(midi, dev);
	if (api->send == NULL) {
		return -ENOSYS;
	}

	return api->send(dev, ump);
}

/**
 * @brief Process incoming MIDI data from the driver receive queue.
 *
 * Intended to be called in a loop from a dedicated thread with ``K_FOREVER``
 * when the driver's optional internal RX thread is not enabled, or with
 * ``K_NO_WAIT`` for non-blocking draining.
 *
 * @param dev     MIDI device instance.
 * @param timeout Maximum time to wait for incoming data.
 * @return 0 if a byte was processed, ``-ENOMSG`` or ``-EAGAIN`` on timeout,
 *         ``-EINVAL`` if ``dev`` is NULL, or ``-ENOSYS`` if not implemented or
 *         if the driver delivers received data from its own thread.
 */
static inline int midi_process(const struct device *dev, k_timeout_t timeout)
{
	const struct midi_driver_api *api;

	if (dev == NULL) {
		return -EINVAL;
	}

	api = DEVICE_API_GET(midi, dev);
	if (api->process == NULL) {
		return -ENOSYS;
	}

	return api->process(dev, timeout);
}

/**
 * @brief Read diagnostic buffer overrun counters from a MIDI device.
 *
 * @param dev   MIDI device instance.
 * @param stats Destination structure for counters.
 * @return 0 on success, ``-EINVAL`` on NULL arguments, or ``-ENOSYS`` if not
 *         implemented.
 */
static inline int midi_get_stats(const struct device *dev, struct midi_stats *stats)
{
	const struct midi_driver_api *api;

	if (dev == NULL || stats == NULL) {
		return -EINVAL;
	}

	api = DEVICE_API_GET(midi, dev);
	if (api->get_stats == NULL) {
		return -ENOSYS;
	}

	return api->get_stats(dev, stats);
}

/**
 * @brief Reset diagnostic buffer overrun counters on a MIDI device.
 *
 * @param dev MIDI device instance.
 * @return 0 on success, ``-EINVAL`` if ``dev`` is NULL, or ``-ENOSYS`` if not
 *         implemented.
 */
static inline int midi_reset_stats(const struct device *dev)
{
	const struct midi_driver_api *api;

	if (dev == NULL) {
		return -EINVAL;
	}

	api = DEVICE_API_GET(midi, dev);
	if (api->reset_stats == NULL) {
		return -ENOSYS;
	}

	return api->reset_stats(dev);
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MIDI_H_ */
