/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 API
 * @ingroup sdi12_interface
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#ifndef ZEPHYR_INCLUDE_SDI12_SDI12_H_
#define ZEPHYR_INCLUDE_SDI12_SDI12_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/sdi12.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Serial Digital Interface at 1200 baud for environmental sensors
 * @defgroup sdi12_interface SDI-12
 * @since 4.6
 * @version 0.1.0
 * @ingroup connectivity
 *
 * Implements both roles of SDI-12 specification version 1.4: the data recorder
 * that issues commands, and the sensor that answers them. This group holds
 * what both roles share.
 *
 * @{
 */

/** Address wildcard used by the address query command (section 4.4.3). */
#define SDI12_ADDR_QUERY '?'

/** Number of addresses the specification defines (section 4.3). */
#define SDI12_ADDR_COUNT 62U

/** Largest number of values a single Send Data command returns. */
#define SDI12_VALUES_MAX 20U

/** @cond INTERNAL_HIDDEN */

/**
 * @brief SDI-12 bus instance
 *
 * One instance exists for each SDI-12 transport in the devicetree. The
 * subsystem defines them all and owns every field.
 */
struct sdi12_bus {
	/** Transport device carrying this bus. */
	const struct device *transport;
	/** Serializes transactions issued by different threads. */
	struct k_mutex lock;
	/** Uptime in milliseconds at the end of the last bus activity. */
	int64_t last_activity;
	/** Address of the sensor addressed last, or '\0' if none. */
	char last_addr;
};

#define Z_SDI12_BUS_NAME(node_id) _CONCAT(sdi12_bus_, DT_DEP_ORD(node_id))

#define Z_SDI12_BUS_DEFINE(node_id)                                                                \
	struct sdi12_bus Z_SDI12_BUS_NAME(node_id) = {                                             \
		.transport = DEVICE_DT_GET(node_id),                                               \
		.lock = Z_MUTEX_INITIALIZER(Z_SDI12_BUS_NAME(node_id).lock),                       \
	};

#define Z_SDI12_BUS_DECLARE(node_id) extern struct sdi12_bus Z_SDI12_BUS_NAME(node_id);

DT_FOREACH_CLASS_STATUS_OKAY(sdi12, Z_SDI12_BUS_DECLARE)

/** @endcond */

/**
 * @brief Get the SDI-12 bus defined by a devicetree node
 *
 * @param node_id Devicetree node identifier of an SDI-12 transport
 */
#define SDI12_DT_GET(node_id) (&Z_SDI12_BUS_NAME(node_id))

/** Response to the Send Identification command (section 4.4.2). */
struct sdi12_id {
	/** SDI-12 version the sensor complies with, major digit. */
	uint8_t version_major;
	/** SDI-12 version the sensor complies with, minor digit. */
	uint8_t version_minor;
	/** Vendor identification, eight characters. */
	char vendor[9];
	/** Sensor model number, six characters. */
	char model[7];
	/** Sensor version, three characters. */
	char sensor_version[4];
	/** Optional field, up to thirteen characters. */
	char optional[14];
};

/** Response to a Start Measurement command (section 4.4.5). */
struct sdi12_measurement {
	/** Seconds until the measurement is ready. */
	uint16_t ready_sec;
	/** Number of values the sensor will return. */
	uint8_t n_values;
};

/** @} */

/**
 * @brief Commands a data recorder issues to the sensors on a bus
 * @defgroup sdi12_recorder SDI-12 data recorder role
 * @ingroup sdi12_interface
 * @kconfig_dep{CONFIG_SDI12_RECORDER}
 *
 * A data recorder drives the bus. Every function below takes the bus the
 * command goes out on and blocks until the exchange of sections 7.1 and 7.2
 * has run its course.
 *
 * @{
 */

/**
 * @brief Send one command and collect its response
 *
 * Prefixes @p addr, appends the terminating @c '!', applies the break rules of
 * section 7.1 and the retry rules of section 7.2, checks the address the
 * sensor echoes and strips the trailing @c \<CR\>\<LF\>.
 *
 * Use this for the extended commands of section 4.4.13, which are specific to
 * a vendor. Their responses carry no CRC the subsystem could check, so a
 * caller that expects one verifies it. The basic command set has typed
 * wrappers below.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address, or @ref SDI12_ADDR_QUERY
 * @param cmd Command body, without the address and without the @c '!'
 * @param rsp Buffer for the response body, without the address
 * @param rsp_size Size of @p rsp in bytes, including room for the terminator
 * @param timeout Time to wait for the response
 *
 * @retval 0 Success
 * @retval -EINVAL
 *     - @p bus, @p cmd or @p rsp is NULL, or @p rsp_size is zero.
 *     - @p addr is not a valid address.
 *     - @p cmd is longer than section 4.4 allows.
 * @retval -ENOMSG No response after the retries of section 7.2
 * @retval -EBADMSG The response carries another address
 * @retval -ENOSPC The response did not fit in @p rsp
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_transact(struct sdi12_bus *bus, char addr, const char *cmd, char *rsp, size_t rsp_size,
		   k_timeout_t timeout);

/**
 * @brief Check whether a sensor is present and responding
 *
 * Issues the Acknowledge Active command @c a! of section 4.4.1.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 *
 * @retval 0 The sensor acknowledged
 * @retval -EINVAL @p bus is NULL, or @p addr is not a valid address
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG The response carries another address
 * @retval -ENOSPC The response carries more than the address
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_ack_active(struct sdi12_bus *bus, char addr);

/**
 * @brief Read the identification of a sensor
 *
 * Issues the Send Identification command @c aI! of section 4.4.2.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 * @param id Destination for the parsed identification
 *
 * @retval 0 Success
 * @retval -EINVAL
 *     - @p bus or @p id is NULL.
 *     - @p addr is not a valid address.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG
 *     - The response carries another address.
 *     - The response is shorter than section 4.4.2 requires.
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_read_id(struct sdi12_bus *bus, char addr, struct sdi12_id *id);

/**
 * @brief Ask the only sensor on the bus for its address
 *
 * Issues the Address Query command @c ?! of section 4.4.3. The specification
 * only defines this command for a bus carrying a single sensor. Use
 * sdi12_scan() when more than one sensor may be present.
 *
 * @param bus SDI-12 bus
 * @param addr Destination for the address
 *
 * @retval 0 Success
 * @retval -EINVAL @p bus or @p addr is NULL
 * @retval -ENOMSG No sensor responded
 * @retval -ENOSPC The response carries more than the address
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_query_address(struct sdi12_bus *bus, char *addr);

/**
 * @brief Change the address of a sensor
 *
 * Issues the Change Address command @c aAb! of section 4.4.4. Support for this
 * command is optional in a sensor.
 *
 * @param bus SDI-12 bus
 * @param addr Current sensor address
 * @param new_addr Address to assign
 *
 * @retval 0 Success
 * @retval -EINVAL
 *     - @p bus is NULL.
 *     - @p addr or @p new_addr is not a valid address.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG The sensor did not report the new address
 * @retval -ENOSPC The response carries more than the address
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_change_address(struct sdi12_bus *bus, char addr, char new_addr);

/**
 * @brief Find the sensors present on a bus
 *
 * Issues the Acknowledge Active command to every address of section 4.3 in
 * turn and records those that respond.
 *
 * @param bus SDI-12 bus
 * @param addrs Destination for the addresses found
 * @param max_addrs Size of @p addrs in characters
 *
 * @retval -EINVAL @p bus or @p addrs is NULL, or @p max_addrs is zero
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 * @return Number of sensors found, zero or more
 */
int sdi12_scan(struct sdi12_bus *bus, char *addrs, size_t max_addrs);

/**
 * @brief Start a measurement
 *
 * Issues @c aM! or @c aMC! of section 4.4.5, or the additional measurement
 * commands @c aM1! to @c aM9! of section 4.4.9 when @p index is non-zero.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 * @param index Measurement index, 0 to 9
 * @param crc True to request a CRC with the values
 * @param meas Destination for the parsed response
 *
 * @retval 0 Success
 * @retval -EINVAL
 *     - @p bus or @p meas is NULL.
 *     - @p addr is not a valid address.
 *     - @p index is above 9.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG
 *     - The response carries another address.
 *     - The response does not match the @c atttn form.
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_start_measurement(struct sdi12_bus *bus, char addr, uint8_t index, bool crc,
			    struct sdi12_measurement *meas);

/**
 * @brief Collect the values a measurement produced
 *
 * Issues the Send Data commands @c aD0! onwards of section 4.4.8 until
 * @p max_values values have been collected or the sensor stops returning
 * values.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 * @param crc True if the measurement was started with a CRC request
 * @param values Destination for the values
 * @param max_values Size of @p values in elements
 *
 * @retval -EINVAL
 *     - @p bus or @p values is NULL, or @p max_values is zero.
 *     - @p addr is not a valid address.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG
 *     - A response carries another address.
 *     - A response carries a malformed value, or its CRC failed.
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 * @return Number of values collected
 */
int sdi12_send_data(struct sdi12_bus *bus, char addr, bool crc, float *values, size_t max_values);

/**
 * @brief Run a measurement and return its values
 *
 * Starts the measurement, waits for the service request of section 4.4.6 or
 * for the time the sensor reported, then collects the values.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 * @param index Measurement index, 0 to 9
 * @param crc True to request a CRC with the values
 * @param values Destination for the values
 * @param max_values Size of @p values in elements
 *
 * @retval -EINVAL
 *     - @p bus or @p values is NULL, or @p max_values is zero.
 *     - @p addr is not a valid address.
 *     - @p index is above 9.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG
 *     - A response carries another address.
 *     - A response is malformed, or its CRC failed.
 * @retval -ENOSPC The sensor reports more values than @p max_values holds
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 * @return Number of values collected
 */
int sdi12_measure(struct sdi12_bus *bus, char addr, uint8_t index, bool crc, float *values,
		  size_t max_values);

/**
 * @brief Read a continuous measurement
 *
 * Issues @c aR0! to @c aR9!, or @c aRC0! to @c aRC9! when @p crc is true, of
 * section 4.4.8.1. A continuous measurement needs no Start Measurement
 * command and returns its values straight away.
 *
 * @param bus SDI-12 bus
 * @param addr Sensor address
 * @param index Measurement index, 0 to 9
 * @param crc True to request a CRC with the values
 * @param values Destination for the values
 * @param max_values Size of @p values in elements
 *
 * @retval -EINVAL
 *     - @p bus or @p values is NULL, or @p max_values is zero.
 *     - @p addr is not a valid address.
 *     - @p index is above 9.
 * @retval -ENOMSG The sensor did not respond
 * @retval -EBADMSG
 *     - The response carries another address.
 *     - The response carries a malformed value, or its CRC failed.
 * @retval -ENOTSUP The transport cannot hold the line spacing for a break
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 * @return Number of values collected
 */
int sdi12_read_continuous(struct sdi12_bus *bus, char addr, uint8_t index, bool crc, float *values,
			  size_t max_values);

/** @} */

/**
 * @brief Answers a data recorder gives on behalf of an application
 * @defgroup sdi12_sensor SDI-12 sensor role
 * @ingroup sdi12_interface
 * @kconfig_dep{CONFIG_SDI12_SENSOR}
 *
 * A sensor answers the commands a data recorder issues. An application
 * supplies its identification and the measurements it can make, and the
 * subsystem answers the basic command set of section 4.4 on its behalf.
 *
 * @{
 */

/** Measurement a data recorder asked a sensor to make. */
enum sdi12_sensor_request {
	/** Start Measurement, @c aM! through @c aMC9! (sections 4.4.5 and 4.4.9). */
	SDI12_SENSOR_REQUEST_MEASURE,
	/** Start Concurrent Measurement, @c aC! through @c aCC9! (sections 4.4.7 and 4.4.10). */
	SDI12_SENSOR_REQUEST_CONCURRENT,
	/** Start Verification, @c aV! (section 4.4.11). */
	SDI12_SENSOR_REQUEST_VERIFY,
	/** Continuous Measurement, @c aR0! through @c aRC9! (section 4.4.8.1). */
	SDI12_SENSOR_REQUEST_CONTINUOUS,
};

struct sdi12_sensor;

/** Operations an SDI-12 sensor application implements. */
struct sdi12_sensor_api {
	/**
	 * @brief Begin a measurement and report what it will produce
	 *
	 * Called from the sensor thread. It must return promptly: the response
	 * it fills in has to reach the data recorder within 15 ms of the
	 * command. Report the time the measurement needs in
	 * @ref sdi12_measurement::ready_sec rather than waiting here.
	 *
	 * @param sensor Sensor the command was addressed to
	 * @param request Measurement the data recorder asked for
	 * @param index Index of the additional measurement, zero for the first
	 * @param meas Destination of the time needed and the number of values
	 *
	 * @retval 0 The measurement was started
	 * @retval -ENOTSUP The sensor does not offer @p request at @p index
	 */
	int (*start)(struct sdi12_sensor *sensor, enum sdi12_sensor_request request, uint8_t index,
		     struct sdi12_measurement *meas);
	/**
	 * @brief Collect the values of the measurement started last
	 *
	 * Called once per measurement, when the data recorder asks for the
	 * first batch of values.
	 *
	 * @param sensor Sensor the command was addressed to
	 * @param values Destination of the values
	 * @param max_values Number of values @p values holds
	 *
	 * @retval -EIO The measurement failed
	 * @return Number of values written to @p values
	 */
	int (*collect)(struct sdi12_sensor *sensor, float *values, size_t max_values);
	/**
	 * @brief Write a new address to non-volatile memory
	 *
	 * Optional. Without it the sensor stays silent on the Change Address
	 * command, which section 4.4.4 allows.
	 *
	 * Called from the sensor thread once the response is out, because
	 * section 4.4.4 gives the sensor a second there and excuses it from
	 * answering meanwhile. A slow write belongs here rather than in
	 * @ref sdi12_sensor_api::start. The subsystem owns
	 * @ref sdi12_sensor::addr and has already moved it.
	 *
	 * @param sensor Sensor the command was addressed to
	 * @param addr Address the data recorder assigned
	 *
	 * @retval 0 The address was stored
	 * @retval -EIO The address could not be stored, so the subsystem puts
	 *              the previous one back
	 */
	int (*store_address)(struct sdi12_sensor *sensor, char addr);
	/**
	 * @brief Answer an extended command of section 4.4.13
	 *
	 * Optional. Without it the sensor stays silent on extended commands.
	 *
	 * @param sensor Sensor the command was addressed to
	 * @param cmd Command body, without the address, the @c 'X' and the @c '!'
	 * @param rsp Destination of the response body, without the address
	 * @param rsp_size Size of @p rsp in bytes
	 *
	 * @retval 0 @p rsp holds the response
	 * @retval -ENOTSUP The sensor does not offer @p cmd
	 */
	int (*extended)(struct sdi12_sensor *sensor, const char *cmd, char *rsp, size_t rsp_size);
};

/** An SDI-12 sensor. */
struct sdi12_sensor {
	/** Bus the sensor answers on. */
	struct sdi12_bus *bus;
	/** Operations the application implements. */
	const struct sdi12_sensor_api *api;
	/** Identification the Send Identification command returns. */
	const struct sdi12_id *id;
	/** Context passed back to the application. */
	void *user_data;
	/** Address the sensor answers at. */
	char addr;
	/** Decimal places every value is reported with, at most seven. */
	uint8_t decimals;

	/** @cond INTERNAL_HIDDEN */
	enum sdi12_sensor_request request;
	float values[SDI12_VALUES_MAX];
	uint8_t n_values;
	uint8_t n_sent;
	uint8_t budget;
	bool crc;
	bool pending;
	bool running;
	/** @endcond */
};

/**
 * @brief Start answering commands as a sensor
 *
 * Claims the bus for the sensor role and starts the thread that answers the
 * data recorder. Only one sensor can run at a time.
 *
 * @param sensor Sensor to start, with its bus, API, identification, address
 *               and decimal places filled in
 *
 * @retval 0 Success
 * @retval -EINVAL @p sensor is NULL, or a required field of it is unset or
 *                 out of range
 * @retval -EBUSY A sensor is already running
 * @retval -ENOSYS The transport cannot detect a break
 */
int sdi12_sensor_start(struct sdi12_sensor *sensor);

/**
 * @brief Stop answering commands as a sensor
 *
 * @param sensor Sensor to stop
 *
 * @retval 0 Success
 * @retval -EINVAL @p sensor is NULL or is not the running sensor
 */
int sdi12_sensor_stop(struct sdi12_sensor *sensor);

/**
 * @brief Send a service request for a measurement that finished early
 *
 * The service request of section 4.4.6 tells the data recorder it need not
 * wait out the rest of the time the measurement was started with. Section
 * 4.4.7 forbids it after a concurrent measurement and section 4.4.8.1 leaves
 * a continuous measurement nothing to announce, so it is ignored for both and
 * reports success.
 *
 * @param sensor Sensor whose measurement finished
 *
 * @retval 0 Success, or nothing to announce for this measurement
 * @retval -EINVAL @p sensor is NULL or is not the running sensor
 * @retval -EALREADY No measurement is waiting to be collected
 * @retval -EIO A parity or framing error occurred on the line
 * @retval -errno The error the transport reported
 */
int sdi12_sensor_notify_ready(struct sdi12_sensor *sensor);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SDI12_SDI12_H_ */
