/*
 * Copyright (c) 2023 Bjarki Arge Andreasen
 * Copyright (c) 2023 Lucas Denefle
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup cellular_interface
 * @brief Main header file for cellular modem driver API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_CELLULAR_H_
#define ZEPHYR_INCLUDE_DRIVERS_CELLULAR_H_

/**
 * @brief Interfaces for cellular modems.
 * @defgroup cellular_interface Cellular
 * @since 3.6
 * @version 0.8.0
 * @ingroup io_interfaces
 * @{
 *
 * @defgroup cellular_interface_ext Device-specific Cellular API extensions
 * @{
 * @}
 */

#include <zephyr/types.h>
#include <zephyr/device.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Cellular access technologies (3GPP TS 27.007 AcT) */
enum cellular_access_technology {
	/** Global System for Mobile communications (2G, 3GPP Rel 99) */
	CELLULAR_ACCESS_TECHNOLOGY_GSM = 0,
	/** Bandwidth & Spectrum limited variant of GSM (2G, 3GPP Rel 99) */
	CELLULAR_ACCESS_TECHNOLOGY_GSM_COMPACT = 1,
	/** UMTS Terrestrial Radio Access Network (3G, 3GPP Rel 99) */
	CELLULAR_ACCESS_TECHNOLOGY_UTRAN = 2,
	/** GSM Enhanced General Packet Radio Service (2.5G, 3GPP Rel 99) */
	CELLULAR_ACCESS_TECHNOLOGY_GSM_EGPRS = 3,
	/** UTRAN with High Speed Downlink Packet Access (3.5G, 3GPP Rel 5) */
	CELLULAR_ACCESS_TECHNOLOGY_UTRAN_HSDPA = 4,
	/** UTRAN with High Speed Uplink Packet Access (3.75G, 3GPP Rel 6) */
	CELLULAR_ACCESS_TECHNOLOGY_UTRAN_HSUPA = 5,
	/** UTRAN with HSDPA and HSUDP (HSPA) (3.75G, 3GPP Rel 6) */
	CELLULAR_ACCESS_TECHNOLOGY_UTRAN_HSDPA_HSUPA = 6,
	/** Evolved UTRAN (4G, 3GPP Rel 8) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRAN = 7,
	/** Extended Coverage GSM for IoT (2G, 3GPP Rel 13) */
	CELLULAR_ACCESS_TECHNOLOGY_EC_GSM_IOT = 8,
	/** EUTRAN Narrowband-IoT (4G, 3GPP Rel 13) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRAN_NB_S1 = 9,
	/** LTE/E-UTRA connected to 5G Core Network (5G, 3GPP Rel 15) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRA_5G_CN = 10,
	/** New Radio with 5G Core Network (5G, 3GPP Rel 15) */
	CELLULAR_ACCESS_TECHNOLOGY_NR_5G_CN = 11,
	/** Next Generation RAN (5G, 3GPP Rel 15) */
	CELLULAR_ACCESS_TECHNOLOGY_NG_RAN = 12,
	/** LTE/E-UTRA & NR dual connectivity (5G, 3GPP Rel 15) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRA_NR_DUAL = 13,
	/** Narrowband-IoT over Satellite (4G, 3GPP Rel 17) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRAN_NB_S1_SAT = 14,
	/** LTE (wideband) over Satellite (4G, 3GPP Rel 17) */
	CELLULAR_ACCESS_TECHNOLOGY_E_UTRAN_WB_S1_SAT = 15,
	/** Next Generation RAN over Satellite (5G, 3GPP Rel 17) */
	CELLULAR_ACCESS_TECHNOLOGY_NG_RAN_SAT = 16,
	/** Unknown access technology */
	CELLULAR_ACCESS_TECHNOLOGY_UNKNOWN = 255,
};

/** Cellular network structure */
struct cellular_network {
	/** Cellular access technology */
	enum cellular_access_technology technology;
	/**
	 * List of bands, as defined by the specified cellular access technology,
	 * to enables. All supported bands are enabled if none are provided.
	 */
	uint16_t *bands;
	/** Size of bands */
	uint16_t size;
};

/** Cellular signal type */
enum cellular_signal_type {
	CELLULAR_SIGNAL_RSSI,
	CELLULAR_SIGNAL_RSRP,
	CELLULAR_SIGNAL_RSRQ,
};

/** Cellular modem info type */
enum cellular_modem_info_type {
	/** International Mobile Equipment Identity */
	CELLULAR_MODEM_INFO_IMEI,
	/** Modem model ID */
	CELLULAR_MODEM_INFO_MODEL_ID,
	/** Modem manufacturer */
	CELLULAR_MODEM_INFO_MANUFACTURER,
	/** Modem fw version */
	CELLULAR_MODEM_INFO_FW_VERSION,
	/** International Mobile Subscriber Identity */
	CELLULAR_MODEM_INFO_SIM_IMSI,
	/** Integrated Circuit Card Identification Number (SIM) */
	CELLULAR_MODEM_INFO_SIM_ICCID,
	/** Modem Serial Number */
	CELLULAR_MODEM_INFO_SERIAL_NUMBER,
};

/** Cellular registration status (3GPP TS 27.007) */
enum cellular_registration_status {
	/** Not registered, not searching */
	CELLULAR_REGISTRATION_NOT_REGISTERED = 0,
	/** Registered, home network */
	CELLULAR_REGISTRATION_REGISTERED_HOME = 1,
	/** Not registered, searching for an operator */
	CELLULAR_REGISTRATION_SEARCHING = 2,
	/** Registration denied */
	CELLULAR_REGISTRATION_DENIED = 3,
	/** Unknown (e.g. out of coverage) */
	CELLULAR_REGISTRATION_UNKNOWN = 4,
	/** Registered, roaming */
	CELLULAR_REGISTRATION_REGISTERED_ROAMING = 5,
	/** Registered for "SMS only", home network */
	CELLULAR_REGISTRATION_SMS_ONLY_HOME = 6,
	/** Registered for "SMS only", roaming network */
	CELLULAR_REGISTRATION_SMS_ONLY_ROAMING = 7,
	/** Attached for emergency bearer services only */
	CELLULAR_REGISTRATION_EMERGENCY_ONLY = 8,
	/** Registered for "CSFB not preferred", home network */
	CELLULAR_REGISTRATION_CSFB_NOT_PREFERRED_HOME = 9,
	/** Registered for "CSFB not preferred", roaming network */
	CELLULAR_REGISTRATION_CSFB_NOT_PREFERRED_ROAMING = 10,
	/** Attached for access to "Restricted Local Operator Services" */
	CELLULAR_REGISTRATION_RLOS = 11,
};

/** Events emitted asynchronously by a cellular driver */
enum cellular_event {
	/** One or more modem-info field changed (e.g. IMSI became available). */
	CELLULAR_EVENT_MODEM_INFO_CHANGED = BIT(0),
	/** Cellular network registration status changed */
	CELLULAR_EVENT_REGISTRATION_STATUS_CHANGED = BIT(1),
	/** Result of a communications link check to the modem */
	CELLULAR_EVENT_MODEM_COMMS_CHECK_RESULT = BIT(2),
	/** Cellular network status changed */
	CELLULAR_EVENT_NETWORK_STATUS_CHANGED = BIT(3),
	/** Cellular modem suspension callback */
	CELLULAR_EVENT_MODEM_SUSPENDED = BIT(4),
};

/* Opaque bit-mask large enough for all current & future events */
typedef uint32_t cellular_event_mask_t;

/** Payload for @ref CELLULAR_EVENT_MODEM_INFO_CHANGED. */
struct cellular_evt_modem_info {
	enum cellular_modem_info_type field; /**< Which field changed */
};

/** Payload for @ref CELLULAR_EVENT_REGISTRATION_STATUS_CHANGED. */
struct cellular_evt_registration_status {
	enum cellular_registration_status status; /**< New registration status */
};

/** Payload for @ref CELLULAR_EVENT_MODEM_COMMS_CHECK_RESULT */
struct cellular_evt_modem_comms_check_result {
	bool success; /**< Communications to modem checked successfully */
};

/** E-UTRAN Global Cell Identifier (GCI) is a 28bit value */
#define CELLULAR_EUTRAN_CELL_ID_MAX     0xFFFFFFFU
/** Unknown E-UTRAN Global Cell Identifier (GCI) */
#define CELLULAR_EUTRAN_CELL_ID_INVALID UINT32_MAX

/** Payload for @ref CELLULAR_EVENT_NETWORK_STATUS_CHANGED */
struct cellular_evt_network_status {
	enum cellular_registration_status status; /**< Registration status */
	enum cellular_access_technology access_tech; /**< Access technology */
	union {
		struct {
			uint16_t mcc; /**< Mobile Country Code */
			uint16_t mnc; /**< Mobile Network Code */
			uint32_t tac; /**< Tracking Area Code */
			uint32_t earfcn; /**< E-UTRAN assigned radio channel */
			uint32_t gci; /**< E-UTRAN cell ID (0 - CELLULAR_EUTRAN_CELL_ID_MAX) */
			uint16_t phys_cell_id; /**< Physical cell ID */
			uint16_t band; /**< Band number (from 3GPP TS 36.101) */
			int16_t rsrp; /**< Received signal power (dBm) */
			int8_t rsrq; /**< Received signal quality (dB) */
		} lte; /**< LTE Cell information */
	} cell; /**< Generic Cell information */
};

/**
 * @brief Cellular link operational statistics.
 *
 * Counters are cumulative since boot. Counters a driver does not maintain stay
 * zero.
 */
struct cellular_stats {
	/** Cumulative time the modem was not registered, in milliseconds. */
	uint32_t outage_ms;
	/** Registered to not-registered transitions. */
	uint32_t deregistrations;
	/** Data-link carrier losses. */
	uint32_t link_drops;
	/** Control-channel command failures. */
	uint32_t command_failures;
	/** `+CME ERROR` responses. */
	uint32_t command_errors_cme;
	/** Recovery transitions entered. */
	uint32_t recoveries;
	/** CMUX desync/disconnect events. */
	uint32_t cmux_disconnects;
	/** Received bytes the UART backend dropped because its buffer was full. */
	uint32_t uart_rx_dropped_bytes;
	/** Received CMUX frames dropped as malformed. */
	uint32_t cmux_frames_dropped;
	/** Received bytes dropped because a CMUX channel buffer was full. */
	uint32_t cmux_rx_dropped_bytes;
};

/**
 * @brief Prototype for cellular event callbacks.
 *
 * @param dev       Cellular device that generated the event
 * @param event     Which @ref cellular_event occurred
 * @param payload   Pointer to the kind-specific payload
 *                  (`NULL` if the kind defines no payload).
 * @param user_data Pointer supplied when the callback was registered
 *
 * @note  The driver calls the callback directly from its own context.
 *        Off-load heavy processing to a work-queue if required.
 */
typedef void (*cellular_event_cb_t)(const struct device *dev, enum cellular_event event,
				    const void *payload, void *user_data);

/**
 * @def_driverbackendgroup{Cellular,cellular_interface}
 * @ingroup cellular_interface
 * @{
 */

/** API for configuring networks */
typedef int (*cellular_api_configure_networks)(const struct device *dev,
					       const struct cellular_network *networks,
					       uint8_t size);

/** API for getting supported networks */
typedef int (*cellular_api_get_supported_networks)(const struct device *dev,
						   const struct cellular_network **networks,
						   uint8_t *size);

/** API for getting network signal strength */
typedef int (*cellular_api_get_signal)(const struct device *dev,
				       const enum cellular_signal_type type, int16_t *value);

/** API for getting modem information */
typedef int (*cellular_api_get_modem_info)(const struct device *dev,
					   const enum cellular_modem_info_type type, char *info,
					   size_t size);

/** API for getting registration status */
typedef int (*cellular_api_get_registration_status)(const struct device *dev,
						    enum cellular_access_technology tech,
						    enum cellular_registration_status *status);

/** API for getting the last reported network (serving cell) status */
typedef int (*cellular_api_get_network_status)(const struct device *dev,
					       struct cellular_evt_network_status *status);

/** API for programming APN */
typedef int (*cellular_api_set_apn)(const struct device *dev, const char *apn);

/** API for registering an asynchronous callback */
typedef int (*cellular_api_set_callback)(const struct device *dev, cellular_event_mask_t mask,
					 cellular_event_cb_t cb, void *user_data);

/** API for reading operational statistics */
typedef const struct cellular_stats *(*cellular_api_get_stats)(const struct device *dev);

/** API for getting the number of SIM slots and the active slot */
typedef int (*cellular_api_get_sim_slots)(const struct device *dev, uint8_t *count,
					  uint8_t *active);

/** API for selecting the active SIM slot */
typedef int (*cellular_api_select_sim)(const struct device *dev, uint8_t slot);

/**
 * @driver_ops{Cellular}
 */
__subsystem struct cellular_driver_api {
	/** @driver_ops_optional @copybrief cellular_configure_networks */
	cellular_api_configure_networks configure_networks;
	/** @driver_ops_optional @copybrief cellular_get_supported_networks */
	cellular_api_get_supported_networks get_supported_networks;
	/** @driver_ops_optional @copybrief cellular_get_signal */
	cellular_api_get_signal get_signal;
	/** @driver_ops_optional @copybrief cellular_get_modem_info */
	cellular_api_get_modem_info get_modem_info;
	/** @driver_ops_optional @copybrief cellular_get_registration_status */
	cellular_api_get_registration_status get_registration_status;
	/** @driver_ops_optional @copybrief cellular_get_network_status */
	cellular_api_get_network_status get_network_status;
	/** @driver_ops_optional @copybrief cellular_set_apn */
	cellular_api_set_apn set_apn;
	/** @driver_ops_optional @copybrief cellular_set_callback */
	cellular_api_set_callback set_callback;
	/** @driver_ops_optional @copybrief cellular_get_stats */
	cellular_api_get_stats get_stats;
	/** @driver_ops_optional @copybrief cellular_get_sim_slots */
	cellular_api_get_sim_slots get_sim_slots;
	/** @driver_ops_optional @copybrief cellular_select_sim */
	cellular_api_select_sim select_sim;
};

/** @} */

/**
 * @brief Configure cellular networks for the device
 *
 * @details Cellular network devices support at least one cellular access technology.
 * Each cellular access technology defines a set of bands, of which the cellular device
 * will support all or a subset of.
 *
 * The cellular device can only use one cellular network technology at a time. It must
 * exclusively use the cellular network configurations provided, and will prioritize
 * the cellular network configurations in the order they are provided in case there are
 * multiple (the first cellular network configuration has the highest priority).
 *
 * @param dev Cellular network device instance.
 * @param networks List of cellular network configurations to apply.
 * @param size Size of list of cellular network configurations.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -EINVAL Any provided cellular network configuration is invalid or unsupported.
 * @retval -ENOTSUP API is not supported by cellular network device.
 */
static inline int cellular_configure_networks(const struct device *dev,
					      const struct cellular_network *networks, uint8_t size)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->configure_networks == NULL) {
		return -ENOSYS;
	}

	return api->configure_networks(dev, networks, size);
}

/**
 * @brief Get supported cellular networks for the device
 *
 * @param dev Cellular network device instance
 * @param networks Pointer to list of supported cellular network configurations.
 * @param size Size of list of cellular network configurations.
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP API is not supported by cellular network device.
 */
static inline int cellular_get_supported_networks(const struct device *dev,
						  const struct cellular_network **networks,
						  uint8_t *size)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_supported_networks == NULL) {
		return -ENOSYS;
	}

	return api->get_supported_networks(dev, networks, size);
}

/**
 * @brief Get signal for the device
 *
 * @param dev Cellular network device instance
 * @param type Type of the signal information requested
 * @param value Signal strength destination (one of RSSI, RSRP, RSRQ)
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP API is not supported by cellular network device.
 * @retval -ENODATA Device is not in a state where signal can be polled.
 */
static inline int cellular_get_signal(const struct device *dev,
				      const enum cellular_signal_type type, int16_t *value)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_signal == NULL) {
		return -ENOSYS;
	}

	return api->get_signal(dev, type, value);
}

/**
 * @brief Get modem info for the device
 *
 * @param dev Cellular network device instance
 * @param type Type of the modem info requested
 * @param info Info string destination
 * @param size Info string size
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOTSUP API is not supported by cellular network device.
 * @retval -ENODATA Modem does not provide the requested info.
 */
static inline int cellular_get_modem_info(const struct device *dev,
					  const enum cellular_modem_info_type type, char *info,
					  size_t size)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_modem_info == NULL) {
		return -ENOSYS;
	}

	return api->get_modem_info(dev, type, info, size);
}

/**
 * @brief Get network registration status for the device
 *
 * @param dev Cellular network device instance
 * @param tech Which access technology to get status for
 * @param status Registration status for given access technology
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS API is not supported by cellular network device.
 * @retval -ENODATA Modem does not provide the requested info.
 */
static inline int cellular_get_registration_status(const struct device *dev,
						   enum cellular_access_technology tech,
						   enum cellular_registration_status *status)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_registration_status == NULL) {
		return -ENOSYS;
	}

	return api->get_registration_status(dev, tech, status);
}

/**
 * @brief Get the last reported network (serving cell) status
 *
 * @details Returns the most recent network status the driver has observed,
 * as delivered by @ref CELLULAR_EVENT_NETWORK_STATUS_CHANGED. It does not
 * trigger a fresh query.
 *
 * @param dev Cellular network device instance
 * @param status Destination for the network status snapshot
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS API is not supported by cellular network device.
 * @retval -ENODATA No current network status (before the first report, or after
 * a registration change until the next poll refreshes it).
 */
static inline int cellular_get_network_status(const struct device *dev,
					      struct cellular_evt_network_status *status)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_network_status == NULL) {
		return -ENOSYS;
	}

	return api->get_network_status(dev, status);
}

/**
 * @brief Set the APN used for PDP context
 *
 * @details Drivers are expected to copy the string immediately and return
 * once the request has been queued internally.
 *
 * @param dev Cellular device
 * @param apn Zero-terminated APN string (max length is driver-specific)
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS API is not supported by cellular network device.
 * @retval -EINVAL APN string invalid or too long.
 * @retval -EALREADY APN identical to current one, nothing to do.
 * @retval -EBUSY Modem is already dialled, APN cannot be changed.
 */
static inline int cellular_set_apn(const struct device *dev, const char *apn)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->set_apn == NULL) {
		return -ENOSYS;
	}

	return api->set_apn(dev, apn);
}

/**
 * @brief Subscribe to asynchronous cellular events.
 *
 * @param dev Cellular device
 * @param mask Event mask to subscribe to
 * @param cb Callback to call when the event occurs, or NULL to unsubscribe
 * @param user_data Pointer to user data that will be passed to the callback
 *
 * @return 0 on success, negative errno value on failure.
 * @retval -ENOSYS Driver does not support event callbacks.
 * @retval -EINVAL Bad parameters.
 * @retval -ENOMEM No space left for another subscriber.
 */
static inline int cellular_set_callback(const struct device *dev, cellular_event_mask_t mask,
					cellular_event_cb_t cb, void *user_data)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->set_callback == NULL) {
		return -ENOSYS;
	}

	return api->set_callback(dev, mask, cb, user_data);
}

/**
 * @brief Read operational statistics from the cellular device
 *
 * @details The returned structure stays valid for the lifetime of the device.
 * The driver may refresh some counters only when this function is called, so
 * call it again to read current values.
 *
 * @param dev Cellular network device instance.
 *
 * @return Pointer to the device's statistics, or `NULL` if the device does
 *         not implement the API.
 */
static inline const struct cellular_stats *cellular_get_stats(const struct device *dev)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_stats == NULL) {
		return NULL;
	}

	return api->get_stats(dev);
}

/**
 * @brief Get the number of SIM slots and the active slot
 *
 * @details A slot is a SIM holder, or a SIM interface of the modem, that the device can
 * route to the modem. Slots are identified by an index. A device with a single SIM
 * reports one slot, with index 0.
 *
 * @param dev Cellular network device instance.
 * @param count Number of SIM slots of the device.
 * @param active Index of the active SIM slot.
 *
 * @retval 0 Success.
 * @retval -ENOSYS API is not supported by cellular network device.
 */
static inline int cellular_get_sim_slots(const struct device *dev, uint8_t *count, uint8_t *active)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->get_sim_slots == NULL) {
		return -ENOSYS;
	}

	return api->get_sim_slots(dev, count, active);
}

/**
 * @brief Select the active SIM slot
 *
 * @details The device switches the SIM only while the SIM interface of the modem is
 * inactive. A device may accept the request only in some states, for example while it is
 * suspended, and returns -EBUSY otherwise. A data connection on the previous SIM does not
 * survive the switch. The switch may complete after the function returns, and
 * cellular_get_sim_slots() reports the new slot once the switch has started.
 *
 * The SIM identity read from the previous slot (@ref CELLULAR_MODEM_INFO_SIM_ICCID and
 * @ref CELLULAR_MODEM_INFO_SIM_IMSI) is cleared. The device emits
 * @ref CELLULAR_EVENT_MODEM_INFO_CHANGED when it reads them from the new slot.
 *
 * The APN usually depends on the SIM operator, and can be changed with cellular_set_apn()
 * along with the SIM slot.
 *
 * @param dev Cellular network device instance.
 * @param slot Index of the SIM slot to select.
 *
 * @retval 0 Success.
 * @retval -ENOSYS API is not supported by cellular network device.
 * @retval -ENOTSUP Device has a single SIM slot.
 * @retval -EINVAL No SIM slot has this index.
 * @retval -EALREADY Slot is already the active one, nothing to do.
 * @retval -EBUSY SIM slot cannot be changed in the current device state.
 * @retval -EAGAIN Device cannot take the request now, try again.
 * @retval -errno Other negative errno on failure to switch the SIM slot.
 */
static inline int cellular_select_sim(const struct device *dev, uint8_t slot)
{
	const struct cellular_driver_api *api = DEVICE_API_GET(cellular, dev);

	if (api->select_sim == NULL) {
		return -ENOSYS;
	}

	return api->select_sim(dev, slot);
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_CELLULAR_H_ */
