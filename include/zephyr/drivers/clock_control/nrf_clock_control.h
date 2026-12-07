/*
 * Copyright (c) 2016 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Clock control definitions for Nordic nRF devices.
 * @ingroup clock_control_nrf
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_NRF_CLOCK_CONTROL_H_
#define ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_NRF_CLOCK_CONTROL_H_

#include <zephyr/device.h>
#include <zephyr/sys/onoff.h>
#include <zephyr/drivers/clock_control.h>

/**
 * @defgroup clock_control_nrf Nordic nRF
 * @ingroup clock_control_interface_ext
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS

#include <hal/nrf_clock.h>

#if defined(CONFIG_CLOCK_CONTROL_NRF)
/** @brief Clocks handled by the CLOCK peripheral.
 *
 * Used as the @c sys argument to the clock_control API.
 */
enum __deprecated clock_control_nrf_type {
	CLOCK_CONTROL_NRF_TYPE_HFCLK, /**< High-frequency clock. */
	CLOCK_CONTROL_NRF_TYPE_LFCLK, /**< Low-frequency clock. */
#if NRF_CLOCK_HAS_HFCLK24M
	CLOCK_CONTROL_NRF_TYPE_HFCLK24M, /**< 24 MHz high-frequency clock. */
#endif
#if NRF_CLOCK_HAS_HFCLK192M
	CLOCK_CONTROL_NRF_TYPE_HFCLK192M, /**< 192 MHz high-frequency clock. */
#endif
#if NRF_CLOCK_HAS_HFCLKAUDIO
	CLOCK_CONTROL_NRF_TYPE_HFCLKAUDIO, /**< High-frequency audio clock. */
#endif
	CLOCK_CONTROL_NRF_TYPE_COUNT /**< Number of clock types. */
};

/** @name Clock control subsystem identifiers
 *
 * These can be used with the clock control API instead of casting the
 * @ref clock_control_nrf_type enumerators directly, to improve readability.
 * @{
 */
/** @brief High-frequency clock subsystem. */
#define CLOCK_CONTROL_NRF_SUBSYS_HF \
	((clock_control_subsys_t)CLOCK_CONTROL_NRF_TYPE_HFCLK) __DEPRECATED_MACRO
/** @brief Low-frequency clock subsystem. */
#define CLOCK_CONTROL_NRF_SUBSYS_LF \
	((clock_control_subsys_t)CLOCK_CONTROL_NRF_TYPE_LFCLK) __DEPRECATED_MACRO
/** @brief 24 MHz high-frequency clock subsystem. */
#define CLOCK_CONTROL_NRF_SUBSYS_HF24M \
	((clock_control_subsys_t)CLOCK_CONTROL_NRF_TYPE_HFCLK24M) __DEPRECATED_MACRO
/** @brief 192 MHz high-frequency clock subsystem. */
#define CLOCK_CONTROL_NRF_SUBSYS_HF192M \
	((clock_control_subsys_t)CLOCK_CONTROL_NRF_TYPE_HFCLK192M) __DEPRECATED_MACRO
/** @brief High-frequency audio clock subsystem. */
#define CLOCK_CONTROL_NRF_SUBSYS_HFAUDIO \
	((clock_control_subsys_t)CLOCK_CONTROL_NRF_TYPE_HFCLKAUDIO) __DEPRECATED_MACRO

/** @cond INTERNAL_HIDDEN */

/* Define 32KHz clock source */
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_RC
#define CLOCK_CONTROL_NRF_K32SRC NRF_CLOCK_LFCLK_RC __DEPRECATED_MACRO
#endif
#if defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_XTAL) || (\
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_RC) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_SYNTH) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_EXT_LOW_SWING) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_EXT_FULL_SWING))
#define CLOCK_CONTROL_NRF_K32SRC NRF_CLOCK_LFCLK_XTAL __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_SYNTH
#define CLOCK_CONTROL_NRF_K32SRC NRF_CLOCK_LFCLK_SYNTH __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_EXT_LOW_SWING
#define CLOCK_CONTROL_NRF_K32SRC NRF_CLOCK_LFCLK_XTAL_LOW_SWING __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_EXT_FULL_SWING
#define CLOCK_CONTROL_NRF_K32SRC NRF_CLOCK_LFCLK_XTAL_FULL_SWING __DEPRECATED_MACRO
#endif

#if !defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_500PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_250PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_150PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_100PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_75PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_50PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_30PPM) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_20PPM)
#define NO_DEFAULT_CLOCK
#endif

/* Define 32KHz clock accuracy */
#if defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_500PPM) || \
	(defined(NO_DEFAULT_CLOCK) && defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_RC) && \
	defined(CONFIG_SOC_COMPATIBLE_NRF52X))
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 0 __DEPRECATED_MACRO
#endif
#if defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_250PPM) || (defined(NO_DEFAULT_CLOCK) && \
	defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_RC) && !defined(CONFIG_SOC_COMPATIBLE_NRF52X))
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 1 __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_150PPM
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 2 __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_100PPM
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 3 __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_75PPM
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 4 __DEPRECATED_MACRO
#endif
#if defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_50PPM) || (defined(NO_DEFAULT_CLOCK) && \
	!defined(CONFIG_CLOCK_CONTROL_NRF_K32SRC_RC))
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 5 __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_30PPM
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 6 __DEPRECATED_MACRO
#endif
#ifdef CONFIG_CLOCK_CONTROL_NRF_K32SRC_20PPM
#define CLOCK_CONTROL_NRF_K32SRC_ACCURACY 7 __DEPRECATED_MACRO
#endif

#ifdef NO_DEFAULT_CLOCK
#undef NO_DEFAULT_CLOCK
#endif

/** @endcond */

#endif /* defined(CONFIG_CLOCK_CONTROL_NRF) */

/** @brief LF clock start modes. */
enum nrf_lfclk_start_mode {
	CLOCK_CONTROL_NRF_LF_START_NOWAIT,    /**< Return without waiting for the clock. */
	CLOCK_CONTROL_NRF_LF_START_AVAILABLE, /**< Wait until the clock is available. */
	CLOCK_CONTROL_NRF_LF_START_STABLE,    /**< Wait until the clock is stable. */
};

/** @cond INTERNAL_HIDDEN */

/** @brief Force LF clock calibration. */
void z_nrf_clock_calibration_force_start(void);

/** @brief Return number of calibrations performed.
 *
 * Valid when @kconfig{CONFIG_CLOCK_CONTROL_NRF_CALIBRATION_DEBUG} is set.
 *
 * @return Number of calibrations or -1 if feature is disabled.
 */
int z_nrf_clock_calibration_count(void);

/** @brief Return number of attempts when calibration was skipped.
 *
 * Valid when @kconfig{CONFIG_CLOCK_CONTROL_NRF_CALIBRATION_DEBUG} is set.
 *
 * @return Number of calibrations or -1 if feature is disabled.
 */
int z_nrf_clock_calibration_skips_count(void);


/** @brief Returns information if LF clock calibration is in progress.
 *
 * @return True if calibration is in progress, false otherwise.
 */
bool z_nrf_clock_calibration_is_in_progress(void);

#if defined(CONFIG_CLOCK_CONTROL_NRF)
/** @brief Get onoff service for given clock subsystem.
 *
 * @param sys Subsystem.
 *
 * @return Service handler or NULL.
 */
struct onoff_manager __deprecated *z_nrf_clock_control_get_onoff(clock_control_subsys_t sys);
#endif

/** @brief Callback to be called when clock is stable. */
typedef void (*z_nrf_clock_control_lf_on_cb_t)(void);

/** @brief Permanently enable low frequency clock.
 *
 * Low frequency clock is usually enabled during application lifetime because
 * of long startup time and low power consumption. Multiple modules can request
 * it but never release.
 *
 * @param start_mode Specify if function should block until clock is available.
 * @param cb Optional callback to be called when clock is stable. Used if @p start_mode is
 * not @p CLOCK_CONTROL_NRF_LF_START_STABLE. Only first user of the clock will get the callback.
 */
void z_nrf_clock_control_lf_on(enum nrf_lfclk_start_mode start_mode,
			       z_nrf_clock_control_lf_on_cb_t cb);

/** @brief Request high frequency clock from Bluetooth Controller.
 *
 * Function is optimized for Bluetooth Controller which turns HF clock before
 * each radio activity and has hard timing requirements but does not require
 * any confirmation when clock is ready because it assumes that request is
 * performed long enough before radio activity. Clock is released immediately
 * after radio activity.
 *
 * Function does not perform any validation. It is the caller responsibility to
 * ensure that every z_nrf_clock_bt_ctlr_hf_request matches
 * z_nrf_clock_bt_ctlr_hf_release call.
 */
void z_nrf_clock_bt_ctlr_hf_request(void);

/** @brief Release high frequency clock from Bluetooth Controller.
 *
 * See z_nrf_clock_bt_ctlr_hf_request for details.
 */
void z_nrf_clock_bt_ctlr_hf_release(void);

/**
 * @brief Get clock startup time
 *
 * @retval HFCLK startup time in microseconds
 */
uint32_t z_nrf_clock_bt_ctlr_hf_get_startup_time_us(void);

/** @endcond */

#endif /* CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS */

/** @brief Specifies to use the maximum available frequency for a given clock. */
#define NRF_CLOCK_CONTROL_FREQUENCY_MAX UINT32_MAX

/** @brief Specifies to use the maximum available accuracy for a given clock. */
#define NRF_CLOCK_CONTROL_ACCURACY_MAX      1
/** @brief Specifies the required clock accuracy in parts-per-million. */
#define NRF_CLOCK_CONTROL_ACCURACY_PPM(ppm) (ppm)

/** @brief Specifies that high precision of the clock is required. */
#define NRF_CLOCK_CONTROL_PRECISION_HIGH    1
/** @brief Specifies that default precision of the clock is sufficient. */
#define NRF_CLOCK_CONTROL_PRECISION_DEFAULT 0

/** @name AUXPLL output frequencies
 *
 * The AUXPLL Devicetree takes in raw register values; these are the actual output frequencies.
 * @{
 */
/** @brief Minimum AUXPLL output frequency, in Hz. */
#define CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_MIN_HZ        80000000
/** @brief AUXPLL output frequency for 44.1 kHz audio, in Hz. */
#define CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_AUDIO_44K1_HZ 11289591
/** @brief AUXPLL output frequency for 24 MHz USB, in Hz. */
#define CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_USB24M_HZ     24000000
/** @brief AUXPLL output frequency for 48 kHz audio, in Hz. */
#define CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_AUDIO_48K_HZ  12287963
/** @} */

/** @cond INTERNAL_HIDDEN */

/* Internal helper macro to map DT property value to output frequency */
#define _CLOCK_CONTROL_NRF_AUXPLL_MAP_FREQ(freq_val)			  \
	((freq_val) == NRF_AUXPLL_FREQ_DIV_MIN ?			  \
		       CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_MIN_HZ :	  \
	 (freq_val) == NRF_AUXPLL_FREQ_DIV_AUDIO_44K1 ?			  \
		       CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_AUDIO_44K1_HZ :  \
	 (freq_val) == NRF_AUXPLL_FREQ_DIV_USB24M ?			  \
		       CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_USB24M_HZ :	  \
	 (freq_val) == NRF_AUXPLL_FREQ_DIV_AUDIO_48K ?			  \
		       CLOCK_CONTROL_NRF_AUXPLL_FREQ_OUT_AUDIO_48K_HZ : 0)

/** @endcond */

/**
 * @brief Get the output frequency of an AUXPLL Devicetree node.
 *
 * @param node Devicetree node identifier of the AUXPLL.
 * @return Output frequency in Hz, or 0 if the node has no @c nordic,frequency property.
 */
#define CLOCK_CONTROL_NRF_AUXPLL_GET_FREQ(node) \
	COND_CODE_1(DT_NODE_HAS_PROP(node, nordic_frequency), \
		(_CLOCK_CONTROL_NRF_AUXPLL_MAP_FREQ(DT_PROP(node, nordic_frequency))), \
		(0))

/**
 * @cond INTERNAL_HIDDEN
 */

struct nrf_clock_spec {
	uint32_t frequency;
	uint16_t accuracy : 15;
	uint16_t precision : 1;
};

__subsystem struct nrf_clock_control_driver_api {
	struct clock_control_driver_api std_api;

	int (*request)(const struct device *dev,
		       const struct nrf_clock_spec *spec,
		       struct onoff_client *cli);
	int (*release)(const struct device *dev,
		       const struct nrf_clock_spec *spec);
	int (*cancel_or_release)(const struct device *dev,
				 const struct nrf_clock_spec *spec,
				 struct onoff_client *cli);
	int (*resolve)(const struct device *dev,
		       const struct nrf_clock_spec *req_spec,
		       struct nrf_clock_spec *res_spec);
	int (*get_startup_time)(const struct device *dev,
				const struct nrf_clock_spec *spec,
				uint32_t *startup_time_us);
};

DEVICE_API_EXTENDS(nrf_clock_control, clock_control, std_api);

/**
 * @endcond
 */

/**
 * @brief Request a reservation to use a given clock with specified attributes.
 *
 * The return value indicates the success or failure of an attempt to initiate
 * an operation to request the clock be made available. If initiation of the
 * operation succeeds, the result of the request operation is provided through
 * the configured client notification method, possibly before this call returns.
 *
 * Note that the call to this function may succeed in a case where the actual
 * request fails. Always check the operation completion result.
 *
 * @param dev pointer to the clock device structure.
 * @param spec specification of minimal acceptable attributes, like frequency,
 *             accuracy, and precision, required for the clock.
 *             Value of 0 has the meaning of "default" and can be passed
 *             instead of a given attribute if there is no strict requirement
 *             in this regard. If there is no specific requirement for any of
 *             the attributes, this parameter can be NULL.
 * @param cli pointer to client state providing instructions on synchronous
 *            expectations and how to notify the client when the request
 *            completes. Behavior is undefined if client passes a pointer
 *            object associated with an incomplete service operation.
 *
 * @retval non-negative the observed state of the on-off service associated
 *                      with the clock machine at the time the request was
 *                      processed (see onoff_request()), if successful.
 * @retval -EIO if service has recorded an error.
 * @retval -EINVAL if the function parameters are invalid or the clock
 *                 attributes cannot be provided (e.g. the requested accuracy
 *                 is unavailable).
 * @retval -EAGAIN if the reference count would overflow.
 */
static inline
int nrf_clock_control_request(const struct device *dev,
			      const struct nrf_clock_spec *spec,
			      struct onoff_client *cli)
{
	return DEVICE_API_GET(nrf_clock_control, dev)->request(dev, spec, cli);
}

/**
 * @brief Synchronously request a reservation to use a given clock with specified attributes.
 *
 * Function can only be called from thread context as it blocks until request is completed.
 * @see nrf_clock_control_request().
 *
 * @param dev pointer to the clock device structure.
 * @param spec See nrf_clock_control_request().
 * @param timeout Request timeout.
 *
 * @retval 0 if request is fulfilled.
 * @retval -EWOULDBLOCK if request is called from the interrupt context.
 * @retval negative See error codes returned by nrf_clock_control_request().
 */
int nrf_clock_control_request_sync(const struct device *dev,
				   const struct nrf_clock_spec *spec,
				   k_timeout_t timeout);

/**
 * @brief Release a reserved use of a clock.
 *
 * @param dev pointer to the clock device structure.
 * @param spec the same specification of the clock attributes that was used
 *             in the reservation request (so that the clock control module
 *             can keep track of what attributes are still requested).
 *
 * @retval non-negative the observed state of the on-off service associated
 *                      with the clock machine at the time the request was
 *                      processed (see onoff_release()), if successful.
 * @retval -EIO if service has recorded an error.
 * @retval -ENOTSUP if the service is not in a state that permits release.
 */
static inline
int nrf_clock_control_release(const struct device *dev,
			      const struct nrf_clock_spec *spec)
{
	return DEVICE_API_GET(nrf_clock_control, dev)->release(dev, spec);
}

/**
 * @brief Safely cancel a reservation request.
 *
 * It may be that a client has issued a reservation request but needs to
 * shut down before the request has completed. This function attempts to
 * cancel the request and issues a release if cancellation fails because
 * the request was completed. This synchronously ensures that ownership
 * data reverts to the client so is available for a future request.
 *
 * @param dev pointer to the clock device structure.
 * @param spec the same specification of the clock attributes that was used
 *             in the reservation request.
 * @param cli a pointer to the same client state that was provided
 *            when the operation to be cancelled was issued.
 *
 * @retval ONOFF_STATE_TO_ON if the cancellation occurred before the transition
 *                           completed.
 * @retval ONOFF_STATE_ON if the cancellation occurred after the transition
 *                        completed.
 * @retval -EINVAL if the parameters are invalid.
 * @retval negative other errors produced by onoff_release().
 */
static inline
int nrf_clock_control_cancel_or_release(const struct device *dev,
					const struct nrf_clock_spec *spec,
					struct onoff_client *cli)
{
	return DEVICE_API_GET(nrf_clock_control, dev)->cancel_or_release(dev, spec, cli);
}

/**
 * @brief Resolve a requested clock spec to resulting spec.
 *
 * @param dev Device structure.
 * @param req_spec The requested clock specification.
 * @param res_spec Destination for the resulting clock specification.
 *
 * @retval Successful if successful.
 * @retval -errno code if failure
 */
static inline int nrf_clock_control_resolve(const struct device *dev,
					    const struct nrf_clock_spec *req_spec,
					    struct nrf_clock_spec *res_spec)
{
	const struct nrf_clock_control_driver_api *api = DEVICE_API_GET(nrf_clock_control, dev);

	if (api->resolve == NULL) {
		return -ENOSYS;
	}

	return api->resolve(dev, req_spec, res_spec);
}

/**
 * @brief Get the startup time of a clock.
 *
 * @param dev Device structure.
 * @param spec Clock specification to get startup time for.
 * @param startup_time_us Destination for startup time in microseconds.
 *
 * @retval Successful if successful.
 * @retval -errno code if failure.
 */
static inline int nrf_clock_control_get_startup_time(const struct device *dev,
						     const struct nrf_clock_spec *spec,
						     uint32_t *startup_time_us)
{
	const struct nrf_clock_control_driver_api *api = DEVICE_API_GET(nrf_clock_control, dev);

	if (api->get_startup_time == NULL) {
		return -ENOSYS;
	}

	return api->get_startup_time(dev, spec, startup_time_us);
}

/** @brief Request the HFXO from Zero Latency Interrupt context.
 *
 * Function is optimized for use in Zero Latency Interrupt context.
 * It does not give notification when the HFXO is ready, so each
 * user must put the request early enough to make sure the HFXO
 * ramp-up has finished on time.
 *
 * This function uses reference counting so the caller must ensure
 * that every nrf_clock_control_hfxo_request() call has a matching
 * nrf_clock_control_hfxo_release() call.
 */
void nrf_clock_control_hfxo_request(void);

/** @brief Release the HFXO from Zero Latency Interrupt context.
 *
 * Function is optimized for use in Zero Latency Interrupt context.
 *
 * Calls to this function must be coupled with prior calls
 * to nrf_clock_control_hfxo_request(), because it uses basic
 * reference counting to make sure the HFXO is released when
 * there are no more pending requests.
 */
void nrf_clock_control_hfxo_release(void);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_NRF_CLOCK_CONTROL_H_ */
