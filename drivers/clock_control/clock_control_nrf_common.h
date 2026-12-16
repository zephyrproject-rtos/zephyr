/*
 * Copyright (c) 2025 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CLOCK_CONTROL_NRF_COMMON_H__
#define CLOCK_CONTROL_NRF_COMMON_H__

#ifndef CONFIG_CLOCK_CONTROL_NRF

#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/onoff.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#define FLAGS_COMMON_BITS 10

#ifdef CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS
struct clock_onoff {
	struct onoff_manager mgr;
	onoff_notify_fn notify;
	uint8_t idx;
};

/**
 * @brief Defines a type for specific clock configuration structure.
 *
 * @param type suffix added clock_config_ to form the type name.
 * @param _onoff_cnt number of clock configuration options to be handled;
 *                   for each one a separate onoff manager instance is used.
 */
#define STRUCT_CLOCK_CONFIG(type, _onoff_cnt)                                                      \
	struct clock_config_##type {                                                               \
		atomic_t flags;                                                                    \
		uint32_t flags_snapshot;                                                           \
		struct k_work work;                                                                \
		uint8_t onoff_cnt;                                                                 \
		struct clock_onoff onoff[_onoff_cnt];                                              \
	}

#endif /* CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS */

typedef void (*clk_ctrl_func_t)(void);

typedef struct {
	const struct device *dev;
#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
	struct onoff_manager mgr;
#endif
	clock_control_cb_t cb;
	void *user_data;
	atomic_t state;
	bool api_call;
} common_clock_data_t;

typedef struct {
	clk_ctrl_func_t start; /* Clock start function */
	clk_ctrl_func_t stop;  /* Clock stop function */
} common_clock_config_t;

struct clock_control_nrf_irq_handler {
	void (*handler)(void); /* Clock interrupt handler */
};

#define CLOCK_CONTROL_NRF_IRQ_HANDLERS_ITERABLE(name, _handler)                                    \
	STRUCT_SECTION_ITERABLE(clock_control_nrf_irq_handler, name) = {                           \
		.handler = _handler,                                                               \
	}

#ifdef CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS
/**
 * @brief Initializes a clock configuration structure.
 *
 * @param clk_cfg pointer to the structure to be initialized.
 * @param onoff_cnt number of clock configuration options handled
 *                  handled by the structure.
 * @param update_work_handler function that performs configuration update,
 *                            called from the system work queue.
 *
 * @return 0 on success, negative value when onoff initialization fails.
 */
int clock_config_init(void *clk_cfg, uint8_t onoff_cnt, k_work_handler_t update_work_handler);

/**
 * @brief Helper function for requesting a clock configuration handled by
 *        a given on-off manager.
 *
 * If needed, the function resets the on-off service prior to making the new
 * request.
 *
 * @param mgr pointer to the manager for which the request is to be done.
 * @param cli pointer to a client state structure to be used for the request.
 *
 * @return result returned by onoff_request().
 */
int clock_config_request(struct onoff_manager *mgr, struct onoff_client *cli);

/**
 * @brief Starts a clock configuration update.
 *
 * This function is supposed to be called by a specific clock control driver
 * from its update work handler.
 *
 * @param work pointer to the work item received by the update work handler.
 *
 * @return index of the clock configuration onoff option to be activated.
 */
uint8_t clock_config_update_begin(struct k_work *work);

/**
 * @brief Finalizes a clock configuration update.
 *
 * Notifies all relevant onoff managers about the update result.
 * Only the first call after each clock_config_update_begin() performs
 * the actual operation. Any further calls are simply no-ops.
 *
 * @param clk_cfg pointer to the clock configuration structure.
 * @param status result to be passed to onoff managers.
 */
void clock_config_update_end(void *clk_cfg, int status);

int api_nosys_on_off(const struct device *dev, clock_control_subsys_t sys);

#endif /* CONFIG_HAS_NORDIC_MULTI_OPTION_CLOCKS */

void common_connect_irq(void);

/**
 * @brief Sets the device state to off.
 *
 * The state machine may be used in ZLI that's why atomic is used.
 *
 * @param dev pointer to the device.
 */
static inline void common_set_off_state(const struct device *dev)
{
	atomic_set(&((common_clock_data_t *)dev->data)->state, CLOCK_CONTROL_STATUS_OFF);
}

/**
 * @brief Sets the device state to starting.
 *
 * The state machine may be used in ZLI that's why atomic is used.
 *
 * @param dev pointer to the device.
 *
 * @return 0 on success, negative value on error.
 */
static inline int common_set_starting_state(const struct device *dev)
{
	int state;
	unsigned int key = irq_lock();

	if(((common_clock_data_t *)dev->data)->state != CLOCK_CONTROL_STATUS_OFF)
	{
		irq_unlock(key);
		return -EALREADY;
	}

	state = atomic_set(&((common_clock_data_t *)dev->data)->state, CLOCK_CONTROL_STATUS_STARTING);

	if(state != CLOCK_CONTROL_STATUS_OFF)
	{
		atomic_set(&((common_clock_data_t *)dev->data)->state, state);
		irq_unlock(key);
		return -EALREADY;
	}

	irq_unlock(key);
	return 0;
}

/**
 * @brief Sets the device state to on.
 *
 * The state machine may be used in ZLI that's why atomic is used.
 *
 * @param dev pointer to the device.
 */
static inline void common_set_on_state(const struct device *dev)
{
	atomic_set(&((common_clock_data_t *)dev->data)->state, CLOCK_CONTROL_STATUS_ON);
}

/**
 * @brief Gets the device state.
 *
 * The state machine may be used in ZLI that's why atomic is used.
 *
 * @param dev pointer to the device.
 *
 *
 * @return the device state.
 */
static inline uint32_t common_get_state(const struct device *dev)
{
	return (uint32_t)atomic_get(&((common_clock_data_t *)dev->data)->state);
}

int common_async_start(const struct device *dev, clock_control_cb_t cb, void *user_data,
		       bool api_call);

int common_stop(const struct device *dev, bool api_call);

void common_onoff_ready_callback(const struct device *dev, clock_control_subsys_t sys,
	void *user_data);

void common_clk_ready_handle(const struct device *dev);

void common_clear_pending_irq(void);

int common_api_start(const struct device *dev, clock_control_subsys_t subsys, clock_control_cb_t cb,
	void *user_data);

int common_api_blocking_start(const struct device *dev, clock_control_subsys_t subsys);

int common_api_stop(const struct device *dev, clock_control_subsys_t subsys);

enum clock_control_status common_api_get_status(const struct device *dev,
				   clock_control_subsys_t subsys);

#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
int common_api_request(const struct device *dev, const struct nrf_clock_spec *spec,
		       struct onoff_client *cli);

int common_api_release(const struct device *dev, const struct nrf_clock_spec *spec);

int common_api_cancel_or_release(const struct device *dev, const struct nrf_clock_spec *spec,
				 struct onoff_client *cli);
#endif

int common_clk_init(const struct device *dev);

#endif /* !CONFIG_CLOCK_CONTROL_NRF */

#endif /* CLOCK_CONTROL_NRF_COMMON_H__ */
