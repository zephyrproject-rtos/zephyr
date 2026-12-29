/**
 * @file
 * @brief Bluetooth Published Audio Capabilities Service (PACS) APIs
 */

/* Copyright (c) 2021 Intel Corporation
 * Copyright (c) 2021-2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_BLUETOOTH_AUDIO_PACS_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_AUDIO_PACS_H_

/**
 * @brief Published Audio Capabilities Service (PACS)
 *
 * @defgroup bt_pacs Published Audio Capabilities Service (PACS)
 *
 * @since 3.0
 * @version 0.9.0
 *
 * @ingroup bluetooth
 * @{
 *
 * The Published Audio Capabilities Service (PACS) is used to expose capabilities to remote devices.
 */

#include <stdbool.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/sys/slist.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Published Audio Capability structure. */
struct bt_pacs_cap {
	/** Codec capability reference */
	const struct bt_audio_codec_cap *codec_cap;

	/** @cond INTERNAL_HIDDEN */
	/** Internally used field for list handling */
	sys_snode_t _node;
	/** @endcond */
};

/** Structure for registering PACS */
struct bt_pacs_register_param {
#if defined(CONFIG_BT_PAC_SNK) || defined(__DOXYGEN__)
	/**
	 * @brief Enables or disables registration of Sink PAC Characteristic.
	 */
	bool snk_pac;
#endif /* CONFIG_BT_PAC_SNK */

#if defined(CONFIG_BT_PAC_SNK_LOC) || defined(__DOXYGEN__)
	/**
	 * @brief Enables or disables registration of Sink Location Characteristic.
	 *
	 * Registration of Sink Location is dependent on @ref bt_pacs_register_param.snk_pac
	 * also being set.
	 */
	bool snk_loc;
#endif /* CONFIG_BT_PAC_SNK_LOC */

#if defined(CONFIG_BT_PAC_SRC) || defined(__DOXYGEN__)
	/**
	 * @brief Enables or disables registration of Source PAC Characteristic.
	 */
	bool src_pac;
#endif /* CONFIG_BT_PAC_SRC */

#if defined(CONFIG_BT_PAC_SRC_LOC) || defined(__DOXYGEN__)
	/**
	 * @brief Enables or disables registration of Source Location Characteristic.
	 *
	 * Registration of Source Location is dependent on @ref bt_pacs_register_param.src_pac
	 * also being set.
	 */
	bool src_loc;
#endif /* CONFIG_BT_PAC_SRC_LOC */
};

/**
 * @typedef bt_pacs_cap_foreach_func_t
 * @brief Published Audio Capability iterator callback.
 *
 * @param cap Capability found.
 * @param user_data Data given.
 *
 * @return true to continue to the next capability
 * @return false to stop the iteration
 */
typedef bool (*bt_pacs_cap_foreach_func_t)(const struct bt_pacs_cap *cap,
					   void *user_data);

/**
 * @brief Published Audio Capability iterator.
 *
 * No callbacks are invoked unless PACS and the PAC characteristic for @p dir are registered.
 *
 * @param dir Direction of the endpoint to look capability for.
 * @param func Callback function.
 * @param user_data Data to pass to the callback.
 */
void bt_pacs_cap_foreach(enum bt_audio_dir dir,
			 bt_pacs_cap_foreach_func_t func,
			 void *user_data);

/**
 * @brief Register the Published Audio Capability Service instance.
 *
 * @param param PACS register parameters.
 *
 * @retval 0 Success
 * @retval -EINVAL @p param is NULL or bad combination of values in @p param
 * @retval -EALREADY Already registered
 * @retval -ENOEXEC Request was rejected by GATT
 */
int bt_pacs_register(const struct bt_pacs_register_param *param);

/**
 * @brief Unregister the Published Audio Capability Service instance.
 *
 * Unregistering the service preserves registered capabilities, locations, supported and
 * available contexts, and callbacks. Register the corresponding characteristics again
 * to access their values. Capabilities and their codec data must remain valid until
 * removed with bt_pacs_cap_unregister().
 *
 * @return 0 in case of success or negative value in case of error.
 */
int bt_pacs_unregister(void);

/**
 * @brief Register Published Audio Capability.
 *
 * @param dir Direction of the endpoint to register capability for.
 * @param cap Capability structure.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p cap or its codec capability is NULL.
 *     - PACS or the PAC characteristic for @p dir is not registered.
 */
int bt_pacs_cap_register(enum bt_audio_dir dir, struct bt_pacs_cap *cap);

/**
 * @brief Unregister Published Audio Capability.
 *
 * @param dir Direction of the endpoint to unregister capability for.
 * @param cap Capability structure.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p cap is NULL.
 *     - PACS or the PAC characteristic for @p dir is not registered.
 * @retval -ENOENT @p cap is not registered for @p dir.
 */
int bt_pacs_cap_unregister(enum bt_audio_dir dir, struct bt_pacs_cap *cap);

/**
 * @brief Set the location for an endpoint type
 *
 * @param dir      Direction of the endpoints to change location for.
 * @param location The location to be set.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p dir is invalid.
 *     - Location support for @p dir is disabled (see @kconfig{CONFIG_BT_PAC_SNK_LOC} and
 *       @kconfig{CONFIG_BT_PAC_SRC_LOC}).
 * @retval -ENOENT PACS or the location characteristic for @p dir is not registered.
 */
int bt_pacs_set_location(enum bt_audio_dir dir,
			 enum bt_audio_location location);

/**
 * @brief Get the location for an endpoint type
 *
 * @param[in]  dir      Direction of the endpoints to get the location for.
 * @param[out] location Pointer to store the location.
 *
 * @retval 0 on success
 * @retval -EINVAL if @p location is NULL, @p dir is invalid or the location for @p dir is not
 *         supported (see @kconfig{CONFIG_BT_PAC_SNK_LOC} and @kconfig{CONFIG_BT_PAC_SRC_LOC})
 * @retval -ENOENT if the location for @p dir is not registered (see @ref bt_pacs_register_param)
 *         or PACS is not registered (see bt_pacs_register())
 */
int bt_pacs_get_location(enum bt_audio_dir dir, enum bt_audio_location *location);

/**
 * @brief Struct to hold the PACS callbacks
 *
 * These can be registered for usage with bt_pacs_register_cb().
 */
struct bt_pacs_cb {
	/**
	 * @brief A client changed the location
	 *
	 * Called when a client wrote a location different from the current one. Not called for
	 * locations set with bt_pacs_set_location().
	 *
	 * bt_pacs_register_cb() and bt_pacs_unregister_cb() return -EDEADLK when called from this
	 * callback.
	 *
	 * Requires @kconfig{CONFIG_BT_PAC_SNK_LOC_WRITEABLE} or
	 * @kconfig{CONFIG_BT_PAC_SRC_LOC_WRITEABLE}.
	 *
	 * @param conn     The connection of the client that wrote the location.
	 * @param dir      Direction of the location that changed.
	 * @param location The new location.
	 */
	void (*location)(struct bt_conn *conn, enum bt_audio_dir dir,
			 enum bt_audio_location location);

	/** @cond INTERNAL_HIDDEN */
	/** Internally used field for list handling */
	sys_snode_t _node;
	/** @endcond */
};

/**
 * @brief Registers callbacks for PACS
 *
 * @note Waits for a callback that is running on another thread. Do not call this while holding
 *       a lock that a registered callback takes.
 *
 * @param cb Pointer to the callback structure.
 *
 * @retval 0 on success
 * @retval -EINVAL if @p cb is NULL
 * @retval -EDEADLK if called from a callback in @ref bt_pacs_cb
 * @retval -EEXIST if @p cb is already registered
 */
int bt_pacs_register_cb(struct bt_pacs_cb *cb);

/**
 * @brief Unregisters callbacks for PACS
 *
 * @note Waits for a callback that is running on another thread. When this returns 0, @p cb is
 *       not being called and will not be called, so it can be freed. Do not call this while
 *       holding a lock that a registered callback takes.
 *
 * @param cb Pointer to the callback structure.
 *
 * @retval 0 on success
 * @retval -EINVAL if @p cb is NULL
 * @retval -EDEADLK if called from a callback in @ref bt_pacs_cb
 * @retval -ENOENT if @p cb is not registered
 */
int bt_pacs_unregister_cb(struct bt_pacs_cb *cb);

/**
 * @brief Set the available contexts for an endpoint type
 *
 * @param dir      Direction of the endpoints to change available contexts for.
 * @param contexts The contexts to be set.
 *
 * @retval 0 Success.
 * @retval -EINVAL PACS or the PAC characteristic for @p dir is not registered.
 * @retval -ENOTSUP The requested contexts include an unsupported context.
 */
int bt_pacs_set_available_contexts(enum bt_audio_dir dir,
				   enum bt_audio_context contexts);

/**
 * @brief Get the available contexts for an endpoint type
 *
 * @param dir      Direction of the endpoints to get contexts for.
 *
 * @return Bitmask of available contexts.
 * @retval BT_AUDIO_CONTEXT_TYPE_NONE PACS or the PAC characteristic for @p dir is not registered.
 */
enum bt_audio_context bt_pacs_get_available_contexts(enum bt_audio_dir dir);

/**
 * @brief Set the available contexts for a given connection
 *
 * This function sets the available contexts value for a given @p conn connection object.
 * If the @p contexts parameter is NULL the available contexts value is reset to default.
 * The default value of the available contexts is set using @ref bt_pacs_set_available_contexts
 * function.
 * The Available Context Value is reset to default on ACL disconnection.
 * PACS and the PAC characteristic for @p dir must be registered.
 *
 * @param conn     Connection object.
 * @param dir      Direction of the endpoints to change available contexts for.
 * @param contexts The contexts to be set or NULL to reset to default.
 *
 * @return 0 in case of success or negative value in case of error.
 * @retval -ENOENT No PACS client was found for @p conn.
 * @retval -EINVAL PACS or the PAC characteristic for @p dir is not registered.
 */
int bt_pacs_conn_set_available_contexts_for_conn(struct bt_conn *conn, enum bt_audio_dir dir,
						 enum bt_audio_context *contexts);

/**
 * @brief Get the available contexts for a given connection
 *
 * This server function returns the available contexts value for a given @p conn connection object.
 * The value returned is the one set with @ref bt_pacs_conn_set_available_contexts_for_conn function
 * or the default value set with @ref bt_pacs_set_available_contexts function.
 *
 * @param conn     Connection object.
 * @param dir      Direction of the endpoints to get contexts for.
 *
 * @return Bitmask of available contexts.
 * @retval BT_AUDIO_CONTEXT_TYPE_NONE
 *     - @p conn or @p dir is invalid.
 *     - PACS or the PAC characteristic for @p dir is not registered.
 */
enum bt_audio_context bt_pacs_get_available_contexts_for_conn(struct bt_conn *conn,
							      enum bt_audio_dir dir);

/**
 * @brief Set the supported contexts for an endpoint type
 *
 * @param dir      Direction of the endpoints to change available contexts for.
 * @param contexts The contexts to be set.
 *
 * @retval 0 Success.
 * @retval -EINVAL
 *     - @p dir is invalid.
 *     - PACS or the PAC characteristic for @p dir is not registered.
 * @retval -ENOTSUP PAC support for @p dir is disabled.
 * @retval -EALREADY Supported contexts have already been set and notifications are disabled.
 */
int bt_pacs_set_supported_contexts(enum bt_audio_dir dir,
				   enum bt_audio_context contexts);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_AUDIO_PACS_H_ */
