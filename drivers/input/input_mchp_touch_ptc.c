/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/uart.h>
#include <touch_api_ptc.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/input/input_mchp_touch_api.h>
#include <zephyr/input/input_mchp_touch_ptc_datastreamer.h>

#define DT_DRV_COMPAT microchip_ptc_controller

LOG_MODULE_REGISTER(input_mchp_touch_ptc, CONFIG_INPUT_LOG_LEVEL);

#define STD_THREAD_OPTION         0u
#define IRQ_FLAG_IDX              0
#define ISR_PRIORITY_IDX          1
#define SEM_TOUCH_SCAN_INIT_COUNT 0
#define SEM_TOUCH_SCAN_MAX_COUNT  1
#define TOUCH_DATA_LOCK_PERIOD_MS 100

/* Touch Error Codes */
#define ACQ_MODULE_ERROR           0u
#define FREQ_HOP_AUTO_MODULE_ERROR 1u
#define KEY_MODULE_ERROR           2u
#define SCROLLER_MODULE_ERROR      3u

#define DEF_NUM_CHANNELS  DT_INST_PROP(0, def_num_channels)
#define DEF_NUM_SENSORS   DT_INST_PROP(0, def_num_sensors)
#define DEF_NUM_SCROLLERS DT_INST_PROP(0, def_num_scrollers)
#define NUM_FREQ_STEPS    DT_INST_PROP(0, num_freq_steps)

/* Send touch reports for all non-scroller nodes.
 * Report only the position without sending the touch status.
 */
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER) && !defined(CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT)
#define TOUCH_DETECT_BITS(channel) (data->touch_button_mask & BIT64(channel))
#else
/* Send touch reports for all nodes, including scroller nodes. */
#define TOUCH_DETECT_BITS(channel) BIT64(channel)
#endif

BUILD_ASSERT(NUM_FREQ_STEPS == DT_INST_PROP_LEN(0, def_median_filter_frequencies),
	     "def-median-filter-frequencies does not match num-freq-steps length");

BUILD_ASSERT(DEF_NUM_SENSORS <= DEF_NUM_CHANNELS,
	     "Number Of Sensor should be lesser than or equal to Number Of Nodes");

struct mchp_touch_clock {
	const struct device *clock_dev;
	clock_control_subsys_t mclk_sys;
	clock_control_subsys_t gclk_sys;
};

struct mchp_touch_config {
	const struct mchp_touch_clock clock_config;
	const struct pinctrl_dev_config *pcfg;
	const uint16_t button_event_code[DEF_NUM_CHANNELS];
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	const uint16_t scroller_event_code[DEF_NUM_SCROLLERS];
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */
#if defined(CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER)
	const struct device *uart_dev;
#endif /* CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER */
};

struct mchp_touch_data {
	/* Note !!!
	 *  input_common_data should be the first member
	 *  of the driver's data structure
	 */
	struct input_common_data common;
	struct k_mutex mchp_touch_data_lock;
	struct k_sem mchp_touch_scan;
	volatile uint8_t time_to_measure_touch_var;
	volatile uint8_t touch_postprocess_request;
	uint8_t module_error_code;
	/* This variable is used to detect an out-of-touch event.
	 * The system maintains touch history to compare the current
	 * touch status with the previous state, making it easier
	 * to identify when the touch is released.
	 */
	uint64_t touch_detect_mask;
	uint64_t prev_buttons_data;
	/* Acquistion Module */
	touch_acq_signal_t touch_acq_signals_raw[DEF_NUM_CHANNELS];
	qtm_acq_node_group_config_t ptc_qtlib_acq_gen1;
	qtm_acq_node_data_t ptc_qtlib_node_stat1[DEF_NUM_CHANNELS];
	qtm_acq_node_config_t ptc_seq_node_cfg1[DEF_NUM_CHANNELS];
	qtm_acquisition_control_t qtlib_acq_set1;

	/* Frequency Hop Auto tune Module */
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE)
	/* Buffer used with various noise filtering functions */
	uint16_t noise_filter_buffer[DEF_NUM_CHANNELS * NUM_FREQ_STEPS];
	uint8_t freq_hop_delay_selection[NUM_FREQ_STEPS];
	uint8_t freq_hop_autotune_counters[NUM_FREQ_STEPS];
	qtm_freq_hop_autotune_config_t qtm_freq_hop_autotune_config1;
	qtm_freq_hop_autotune_data_t qtm_freq_hop_autotune_data1;
	qtm_freq_hop_autotune_control_t qtm_freq_hop_autotune_control1;
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE */

	/* Keys Module */
	qtm_touch_key_group_config_t qtlib_key_grp_config_set1;
	qtm_touch_key_group_data_t qtlib_key_grp_data_set1;
	qtm_touch_key_data_t qtlib_key_data_set1[DEF_NUM_SENSORS];
	qtm_touch_key_config_t qtlib_key_configs_set1[DEF_NUM_SENSORS];
	qtm_touch_key_control_t qtlib_key_set1;

	/* Scroller Module */
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
#if !defined(CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT)
	/* This variable holds the button mask for all nodes except
	 * the scroller nodes, ensuring that the scroller touch status
	 * is not sent to the application layer and only the position
	 * are reported.
	 */
	uint64_t touch_button_mask;
#endif /* CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT */
	uint16_t prev_scroller_position[DEF_NUM_SCROLLERS];
	qtm_scroller_data_t qtm_scroller_data1[DEF_NUM_SCROLLERS];
	qtm_scroller_group_data_t qtm_scroller_group_data1;
	qtm_scroller_group_config_t qtm_scroller_group_config1;
	qtm_scroller_config_t qtm_scroller_config1[DEF_NUM_SCROLLERS];
	qtm_scroller_control_t qtm_scroller_control1;
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */
};

static void touch_process(void *p1, void *p2, void *p3);
static void touch_timer_handler(struct k_timer *timer);
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER) && !defined(CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT)
static void compute_touch_button_mask(const struct device *dev);
#endif

K_TIMER_DEFINE(my_timer, touch_timer_handler, NULL);
K_THREAD_STACK_DEFINE(touch_process_th_stack, CONFIG_INPUT_MCHP_TOUCH_THREAD_STACK_SIZE);

static struct k_thread touch_process_th_struct;
static k_tid_t touch_process_th_id;

static int conf_touch_per_clk(const struct device *dev)
{
	int ret;
	const struct mchp_touch_config *config = dev->config;

	if (config->clock_config.gclk_sys != NULL) {
		ret = clock_control_on(config->clock_config.clock_dev,
				       config->clock_config.gclk_sys);
		if (ret < 0) {
			LOG_ERR("Touch::Failed to enable gclock: %d", ret);
			return ret;
		}
	}

	if (config->clock_config.mclk_sys != NULL) {
		ret = clock_control_on(config->clock_config.clock_dev,
				       config->clock_config.mclk_sys);
		if (ret < 0) {
			LOG_ERR("Touch::Failed to enable mclock: %d", ret);
			return ret;
		}
	}

	return 0;
}

static void touch_timer_config(void)
{
	k_timer_start(&my_timer, K_NO_WAIT,
		      K_MSEC(DT_INST_PROP(0, def_touch_measurement_period_ms)));
}

static touch_ret_t touch_sensors_config(const struct device *dev)
{
	uint16_t sensor_nodes;
	touch_ret_t ret;
	struct mchp_touch_data *data = dev->data;

	ret = qtm_ptc_init_acquisition_module(&data->qtlib_acq_set1);
	if (ret != TOUCH_SUCCESS) {
		LOG_ERR("Touch::Failed to init acquisition module: %u", (uint8_t)ret);
		return ret;
	}

	ret = qtm_ptc_qtlib_assign_signal_memory(&data->touch_acq_signals_raw[0]);
	if (ret != TOUCH_SUCCESS) {
		LOG_ERR("Touch::Failed to assign signal memory: %u", (uint8_t)ret);
		return ret;
	}

	for (sensor_nodes = 0u; sensor_nodes < (uint16_t)DEF_NUM_CHANNELS; sensor_nodes++) {
		ret = qtm_enable_sensor_node(&data->qtlib_acq_set1, sensor_nodes);
		if (ret != TOUCH_SUCCESS) {
			LOG_ERR("Touch::Failed to enable the %dth sensor node: %u", sensor_nodes,
				(uint8_t)ret);
			return ret;
		}

		ret = qtm_calibrate_sensor_node(&data->qtlib_acq_set1, sensor_nodes);
		if (ret != TOUCH_SUCCESS) {
			LOG_ERR("Touch::Failed to calibrate the %dth sensor node: %u", sensor_nodes,
				(uint8_t)ret);
			return ret;
		}
	}

	for (sensor_nodes = 0u; sensor_nodes < (uint16_t)DEF_NUM_SENSORS; sensor_nodes++) {
		ret = qtm_init_sensor_key(&data->qtlib_key_set1, (uint8_t)sensor_nodes,
					  &data->ptc_qtlib_node_stat1[sensor_nodes]);
		if (ret != TOUCH_SUCCESS) {
			LOG_ERR("Touch::Failed to init the %dth sensor key: %u", sensor_nodes,
				(uint8_t)ret);
			return ret;
		}
	}
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	ret = qtm_init_scroller_module(&data->qtm_scroller_control1);
	if (ret != TOUCH_SUCCESS) {
		LOG_ERR("Touch::Failed to init the scroller: %u", (uint8_t)ret);
		return ret;
	}
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */

	return TOUCH_SUCCESS;
}

/*
 * Callback function called after the completion of
 * measurement cycle. This function sets the post processing request
 * flag to trigger the post processing.
 */
static void qtm_measure_complete_callback(void)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct mchp_touch_data *data = dev->data;

	data->touch_postprocess_request = 1u;

	/* release semaphore to perform the post processing */
	k_sem_give(&data->mchp_touch_scan);
}

/*
 * Callback function called after the completion of
 * post processing. This function is called only when there is error
 * Notes  : Derived Module_error_codes:
 *             Acquisition module error = 1
 *             post processing module1 error = 2
 *             post processing module2 error = 3
 *             and so on
 */
static void qtm_error_callback(const struct device *dev, uint8_t error)
{
	struct mchp_touch_data *data = dev->data;

	data->module_error_code = error + 1u;

#if defined(CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER)
	datastreamer_output(dev);
#endif /* CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER */

	LOG_ERR("Touch::Error Callback: %d", error);
}

static int touch_init(const struct device *dev)
{
	touch_ret_t ret;

	ret = touch_sensors_config(dev);
	if (ret != TOUCH_SUCCESS) {
		LOG_ERR("Touch::Failed to configure touch sensor: %d", ret);
		return -EIO;
	}

	return 0;
}

static void check_key_status(const struct device *dev)
{
	struct mchp_touch_data *data = dev->data;
	const struct mchp_touch_config *config = dev->config;
	uint64_t bit_mask;
	int channel;
	int ret;

	if ((data->qtlib_key_set1.qtm_touch_key_group_data->qtm_keys_status & QTM_KEY_DETECT) ==
	    QTM_KEY_DETECT) {
		for (uint8_t ch_index = 0u; ch_index < DEF_NUM_SENSORS; ch_index++) {
			if ((data->qtlib_key_set1.qtm_touch_key_data[ch_index].sensor_state &
			     QTM_KEY_STATE_DETECT) == QTM_KEY_STATE_DETECT) {
				data->touch_detect_mask |= TOUCH_DETECT_BITS(ch_index);
			}
		}
	}

	bit_mask = data->touch_detect_mask;
	while (bit_mask != 0) {
		channel = u64_count_trailing_zeros(bit_mask);
		if ((data->qtlib_key_set1.qtm_touch_key_data[channel].sensor_state &
		     QTM_KEY_STATE_DETECT) == QTM_KEY_STATE_DETECT) {
			if (data->prev_buttons_data != data->touch_detect_mask) {
				ret = input_report_key(dev, config->button_event_code[channel], 1);
				if (ret < 0) {
					LOG_ERR("Failed to send input event");
				}

				ret = input_sync(dev);
				if (ret < 0) {
					LOG_ERR("Failed to sync touch input event");
				}
			}
		} else {
			ret = input_report_key(dev, config->button_event_code[channel], 0);
			if (ret < 0) {
				LOG_ERR("Failed to send input event");
			}

			ret = input_sync(dev);
			if (ret < 0) {
				LOG_ERR("Failed to sync out-of-touch input event");
			}
			WRITE_BIT(data->touch_detect_mask, channel, 0);
		}
		WRITE_BIT(bit_mask, channel, 0);
	}

	data->prev_buttons_data = data->touch_detect_mask;
}

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
static void check_scroller_status(const struct device *dev)
{
	struct mchp_touch_data *data = dev->data;
	const struct mchp_touch_config *config = dev->config;
	int ret;

	for (uint8_t channel = 0u; channel < DEF_NUM_SCROLLERS; channel++) {
		if (data->qtm_scroller_control1.qtm_scroller_data[channel].scroller_status != 0u) {
			if ((data->prev_scroller_position[channel] !=
			     data->qtm_scroller_control1.qtm_scroller_data[channel].position)) {
				ret = input_report_abs(
					dev, config->scroller_event_code[channel],
					data->qtm_scroller_control1.qtm_scroller_data[channel]
						.position);
				if (ret < 0) {
					LOG_ERR("Failed to send input abs event");
				}
				ret = input_sync(dev);
				if (ret < 0) {
					LOG_ERR("Failed to sync \"abs\" input event");
				}

				data->prev_scroller_position[channel] =
					data->qtm_scroller_control1.qtm_scroller_data[channel]
						.position;
			}
		} else {
			data->prev_scroller_position[channel] = (uint16_t)~0u;
		}
	}
}
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */

static void post_process(const struct device *dev)
{
	touch_ret_t ret;
	struct mchp_touch_data *data = dev->data;
	uint8_t qtm_key_status;

	ret = qtm_acquisition_process();
	if (ret != TOUCH_SUCCESS) {
		qtm_error_callback(dev, ACQ_MODULE_ERROR);
		return;
	}
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE)
	ret = qtm_freq_hop_autotune(&data->qtm_freq_hop_autotune_control1);
	if (ret != TOUCH_SUCCESS) {
		qtm_error_callback(dev, FREQ_HOP_AUTO_MODULE_ERROR);
		/* proceed to run further */
	}
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE */
	ret = qtm_key_sensors_process(&data->qtlib_key_set1);
	if (ret != TOUCH_SUCCESS) {
		qtm_error_callback(dev, KEY_MODULE_ERROR);
		/* proceed to run further */
	}

	qtm_key_status = data->qtlib_key_set1.qtm_touch_key_group_data->qtm_keys_status;

	if ((qtm_key_status & QTM_KEY_REBURST) == QTM_KEY_REBURST) {
		data->time_to_measure_touch_var = 1u;
		return;
	}

	check_key_status(dev);
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	ret = qtm_scroller_process(&data->qtm_scroller_control1);
	if (ret != TOUCH_SUCCESS) {
		qtm_error_callback(dev, SCROLLER_MODULE_ERROR);
		/* proceed to run further */
	}
	check_scroller_status(dev);
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */
}

/*
 * Main processing function of touch library. This function initiates the
 * acquisition, calls post processing after the acquistion complete and
 * sets the flag for next measurement based on the sensor status.
 */
static void touch_process(void *p1, void *p2, void *p3)
{
	touch_ret_t touch_ret;
	const struct device *dev = p1;
	struct mchp_touch_data *data = dev->data;

	/* wait here until the first measurement period */
	k_sem_take(&data->mchp_touch_scan, K_FOREVER);

	while (1) {
		/* check the time_to_measure_touch for Touch Acquisition */
		if (data->time_to_measure_touch_var == 1u) {
			k_mutex_lock(&data->mchp_touch_data_lock,
				     K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
			/* Do the acquisition */
			touch_ret = qtm_ptc_start_measurement_seq(&data->qtlib_acq_set1,
								  qtm_measure_complete_callback);
			/* release mutex before block the thread */
			k_mutex_unlock(&data->mchp_touch_data_lock);
			if (TOUCH_SUCCESS == touch_ret) {
				/* Clear the Measure request flag */
				data->time_to_measure_touch_var = 0u;

				/* wait until all scans are complete */
				k_sem_take(&data->mchp_touch_scan, K_FOREVER);
			}
		}

		/* check the flag for node level post processing */
		if (data->touch_postprocess_request == 1u) {
			data->touch_postprocess_request = 0u;

			k_mutex_lock(&data->mchp_touch_data_lock,
				     K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));

			post_process(dev);
#if defined(CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER)
			datastreamer_output(dev);
#endif /* CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER */

			k_mutex_unlock(&data->mchp_touch_data_lock);

			if ((data->qtlib_key_set1.qtm_touch_key_group_data->qtm_keys_status &
			     QTM_KEY_REBURST) != QTM_KEY_REBURST) {
				/* Do not block when a confirmation scan is required.
				 * Otherwise, keep the thread blocked until
				 * the next measurement period,
				 * regardless of whether a touch is detected.
				 * The next measurement will confirm the touch status.
				 */
				k_sem_take(&data->mchp_touch_scan, K_FOREVER);
			}
		}
	}
}

static void touch_timer_handler(struct k_timer *timer)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct mchp_touch_data *data = dev->data;

	data->time_to_measure_touch_var = 1u;
	qtm_update_qtlib_timer(DT_INST_PROP(0, def_touch_measurement_period_ms));

	/* release semaphore to start measurement */
	k_sem_give(&data->mchp_touch_scan);
}

static void ptc_handler(void)
{
	qtm_ptc_clear_int();
	qtm_ptc_handler_eoc();
}

static int touch_driver_init(const struct device *dev)
{
	int ret;

	const struct mchp_touch_config *config = dev->config;
	struct mchp_touch_data *data = dev->data;

	data->qtlib_acq_set1.qtm_acq_node_group_config = &data->ptc_qtlib_acq_gen1;
	data->qtlib_acq_set1.qtm_acq_node_config = &data->ptc_seq_node_cfg1[0];
	data->qtlib_acq_set1.qtm_acq_node_data = &data->ptc_qtlib_node_stat1[0];

	data->qtlib_key_set1.qtm_touch_key_group_data = &data->qtlib_key_grp_data_set1;
	data->qtlib_key_set1.qtm_touch_key_group_config = &data->qtlib_key_grp_config_set1;
	data->qtlib_key_set1.qtm_touch_key_data = &data->qtlib_key_data_set1[0];
	data->qtlib_key_set1.qtm_touch_key_config = &data->qtlib_key_configs_set1[0];

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE)
	data->qtm_freq_hop_autotune_config1.freq_option_select =
		&data->ptc_qtlib_acq_gen1.freq_option_select;
	data->qtm_freq_hop_autotune_config1.median_filter_freq = &data->freq_hop_delay_selection[0];
	data->qtm_freq_hop_autotune_data1.filter_buffer = &data->noise_filter_buffer[0];
	data->qtm_freq_hop_autotune_data1.qtm_acq_node_data = &data->ptc_qtlib_node_stat1[0];
	data->qtm_freq_hop_autotune_data1.freq_tune_count_ins =
		&data->freq_hop_autotune_counters[0];
	data->qtm_freq_hop_autotune_control1.qtm_freq_hop_autotune_data =
		&data->qtm_freq_hop_autotune_data1;
	data->qtm_freq_hop_autotune_control1.qtm_freq_hop_autotune_config =
		&data->qtm_freq_hop_autotune_config1;
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE */

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	data->qtm_scroller_group_config1.qtm_touch_key_data = &data->qtlib_key_data_set1[0];
	data->qtm_scroller_group_config1.num_scrollers = DEF_NUM_SCROLLERS;
	data->qtm_scroller_control1.qtm_scroller_group_data = &data->qtm_scroller_group_data1;
	data->qtm_scroller_control1.qtm_scroller_group_config = &data->qtm_scroller_group_config1;
	data->qtm_scroller_control1.qtm_scroller_data = &data->qtm_scroller_data1[0];
	data->qtm_scroller_control1.qtm_scroller_config = &data->qtm_scroller_config1[0];
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */

	ret = conf_touch_per_clk(dev);
	if (ret < 0) {
		return ret;
	}

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Touch::Failed to apply pinctrl state: %d", ret);
		return ret;
	}

	IRQ_CONNECT(DT_INST_PROP_BY_IDX(0, interrupts, IRQ_FLAG_IDX),     /* IRQ Line */
		    DT_INST_PROP_BY_IDX(0, interrupts, ISR_PRIORITY_IDX), /* interrupt priority */
		    ptc_handler,                                          /* Handler */
		    NULL,          /* Handler Parameter (optional) */
		    IRQ_FLAG_IDX); /* Flags */

	irq_enable(DT_INST_PROP_BY_IDX(0, interrupts, IRQ_FLAG_IDX)); /* IRQ Line */

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER) && !defined(CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT)
	compute_touch_button_mask(dev);
#endif

	/* semaphore must be initialized before touch timer starts */
	ret = k_sem_init(&data->mchp_touch_scan, SEM_TOUCH_SCAN_INIT_COUNT,
			 SEM_TOUCH_SCAN_MAX_COUNT);
	if (ret < 0) {
		LOG_ERR("Failed to initialize touch Semaphore");
		return ret;
	}

	ret = k_mutex_init(&data->mchp_touch_data_lock);
	if (ret < 0) {
		LOG_ERR("Failed to initialize touch mutex");
		return ret;
	}

	ret = touch_init(dev);
	if (ret != 0) {
		return ret;
	}

#if defined(CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER)
	ret = datastreamer_init(config->uart_dev);
	if (ret < 0) {
		LOG_ERR("Failed to initialize datastreamer port");
	}
#endif /* CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER */

	touch_process_th_id = k_thread_create(
		&touch_process_th_struct, touch_process_th_stack,
		K_THREAD_STACK_SIZEOF(touch_process_th_stack), touch_process, (void *)dev, NULL,
		NULL, CONFIG_INPUT_MCHP_TOUCH_THREAD_PRIORITY, STD_THREAD_OPTION, K_NO_WAIT);

#if defined(CONFIG_THREAD_NAME)
	k_thread_name_set(touch_process_th_id, "touch_process");
#endif /* CONFIG_THREAD_NAME */

	/* timer should start
	 * after the thread is created
	 */
	touch_timer_config();

	return 0;
}

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER) && !defined(CONFIG_INPUT_MCHP_SCROLLER_TOUCH_EVENT)
static void compute_touch_button_mask(const struct device *dev)
{
	struct mchp_touch_data *data = dev->data;
	uint8_t channel;
	uint8_t count;

	/* compute mask for all the buttons */
	for (uint8_t ch = 0u; ch < DEF_NUM_CHANNELS; ch++) {
		data->touch_button_mask |= BIT64(ch);
	}

	/* remove the scroller node mask from touch_button_mask */
	for (uint8_t scroller_ch = 0u; scroller_ch < DEF_NUM_SCROLLERS; scroller_ch++) {
		channel = data->qtm_scroller_config1[scroller_ch].start_key;
		count = data->qtm_scroller_config1[scroller_ch].number_of_keys;
		while (count > 0u && channel < DEF_NUM_CHANNELS) {
			data->touch_button_mask &= ~BIT64(channel);
			channel++;
			count--;
		}
	}
}
#endif

/*
 * Public Function definition
 * Note:
 *    This driver is abstracted through the input driver layer, as there are no
 *    direct function mappings available for the public APIs. Therefore, the
 *    following functions are exposed to the application through the
 *    Microchip-defined header file: "zephyr/input/input_mchp_touch_api.h"
 */
uint16_t qtm_get_sensor_node_signal(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		return data->ptc_qtlib_node_stat1[sensor_node].node_acq_signals;
	}

	return 0u;
}

void qtm_update_sensor_node_signal(const struct device *dev, uint16_t sensor_node,
				   uint16_t new_signal)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->ptc_qtlib_node_stat1[sensor_node].node_acq_signals = new_signal;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint16_t qtm_get_sensor_node_reference(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		return data->qtlib_key_data_set1[sensor_node].channel_reference;
	}

	return 0u;
}

void qtm_update_sensor_node_reference(const struct device *dev, uint16_t sensor_node,
				      uint16_t new_reference)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->qtlib_key_data_set1[sensor_node].channel_reference = new_reference;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint16_t qtm_get_sensor_cc_val(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		return data->ptc_qtlib_node_stat1[sensor_node].node_comp_caps;
	}

	return 0u;
}

void qtm_update_sensor_cc_val(const struct device *dev, uint16_t sensor_node, uint16_t new_cc_value)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->ptc_qtlib_node_stat1[sensor_node].node_comp_caps = new_cc_value;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint8_t qtm_get_sensor_csd_val(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		return data->ptc_seq_node_cfg1[sensor_node].node_csd;
	}

	return 0u;
}

void qtm_update_sensor_csd_val(const struct device *dev, uint16_t sensor_node,
			       uint16_t new_csd_value)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->ptc_seq_node_cfg1[sensor_node].node_csd = new_csd_value;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint8_t qtm_get_sensor_prescaler_val(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;
		return NODE_PRSC(data->ptc_seq_node_cfg1[sensor_node].node_rsel_prsc);
	}

	return 0u;
}

uint8_t qtm_get_sensor_threshold_val(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		return data->qtlib_key_configs_set1[sensor_node].channel_threshold;
	}

	return 0u;
}

void qtm_update_sensor_threshold_val(const struct device *dev, uint16_t sensor_node,
				     uint16_t new_threshold_value)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->qtlib_key_configs_set1[sensor_node].channel_threshold = new_threshold_value;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint8_t qtm_get_sensor_state(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		return data->qtlib_key_set1.qtm_touch_key_data[sensor_node].sensor_state;
	}

	return 0u;
}

void qtm_update_sensor_state(const struct device *dev, uint16_t sensor_node, uint8_t new_state)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		data->qtlib_key_set1.qtm_touch_key_data[sensor_node].sensor_state = new_state;
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

void qtm_calibrate_node(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_CHANNELS)) {
		data = dev->data;

		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		/* Calibrate Node */
		if (qtm_calibrate_sensor_node(&data->qtlib_acq_set1, sensor_node) !=
		    TOUCH_SUCCESS) {
			LOG_ERR("Acquisition Calibration Failure::sensor_node = %u", sensor_node);
		}

		/* Initialize key */
		if (qtm_init_sensor_key(&data->qtlib_key_set1, (uint8_t)sensor_node,
					&data->ptc_qtlib_node_stat1[sensor_node]) !=
		    TOUCH_SUCCESS) {
			LOG_ERR("Button Calibration Failure::sensor_node = %u", sensor_node);
		}
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

void qtm_suspend_sensor(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		if (qtm_key_suspend(sensor_node, &data->qtlib_key_set1) != TOUCH_SUCCESS) {
			LOG_ERR("Failed to suspend the sensor[%u]", sensor_node);
		}
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

void qtm_resume_sensor(const struct device *dev, uint16_t sensor_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (sensor_node < DEF_NUM_SENSORS)) {
		data = dev->data;
		k_mutex_lock(&data->mchp_touch_data_lock, K_MSEC(TOUCH_DATA_LOCK_PERIOD_MS));
		if (qtm_key_resume(sensor_node, &data->qtlib_key_set1) != TOUCH_SUCCESS) {
			LOG_ERR("Failed to resume the suspended sensor[%u]", sensor_node);
		}
		k_mutex_unlock(&data->mchp_touch_data_lock);
	}
}

uint8_t qtm_get_def_no_of_sensors(const struct device *dev)
{
	if (dev != NULL) {
		return DEF_NUM_SENSORS;
	}

	return 0u;
}

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
uint8_t qtm_get_def_no_scrollers(const struct device *dev)
{
	if (dev != NULL) {
		return DEF_NUM_SCROLLERS;
	}

	return 0u;
}

uint16_t qtm_get_scroller_delta(const struct device *dev, uint16_t scroller_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (scroller_node < DEF_NUM_SCROLLERS)) {
		data = dev->data;
		return data->qtm_scroller_data1[scroller_node].contact_size;
	}

	return 0u;
}

uint16_t qtm_get_scroller_threshold_val(const struct device *dev, uint16_t scroller_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (scroller_node < DEF_NUM_SCROLLERS)) {
		data = dev->data;
		return data->qtm_scroller_config1[scroller_node].contact_min_threshold;
	}

	return 0u;
}

uint8_t qtm_get_scroller_state(const struct device *dev, uint16_t scroller_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (scroller_node < DEF_NUM_SCROLLERS)) {
		data = dev->data;
		return data->qtm_scroller_control1.qtm_scroller_data[scroller_node].scroller_status;
	}

	return 0u;
}

uint16_t qtm_get_scroller_position(const struct device *dev, uint16_t scroller_node)
{
	struct mchp_touch_data *data;

	if ((dev != NULL) && (scroller_node < DEF_NUM_SCROLLERS)) {
		data = dev->data;
		return data->qtm_scroller_control1.qtm_scroller_data[scroller_node].position;
	}

	return 0;
}
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE)
uint8_t qtm_get_current_frequency(const struct device *dev)
{
	struct mchp_touch_data *data;

	if (dev != NULL) {
		data = dev->data;
		return *data->qtm_freq_hop_autotune_config1.freq_option_select;
	}

	return 0u;
}

uint8_t qtm_get_def_no_frequencies(const struct device *dev)
{
	if (dev != NULL) {
		return NUM_FREQ_STEPS;
	}

	return 0u;
}

uint8_t qtm_get_frequency_by_index(const struct device *dev, uint8_t index)
{
	struct mchp_touch_data *data;

	if (dev != NULL && index < NUM_FREQ_STEPS) {
		data = dev->data;
		return data->qtm_freq_hop_autotune_config1.median_filter_freq[index];
	}

	return 0u;
}

#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE */

uint8_t qtm_get_error_code(const struct device *dev)
{
	struct mchp_touch_data *data;

	if (dev != NULL) {
		data = dev->data;
		return data->module_error_code;
	}

	return 0u;
}

#define GET_X_OR(node_id, prop, idx) X((DT_PROP_BY_IDX(node_id, prop, idx)))
#define GET_Y_OR(node_id, prop, idx) Y((DT_PROP_BY_IDX(node_id, prop, idx)))

#define GET_NODE_PARAM(node_id)                                                                    \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, x_mask), (                                           \
		{                                                                                  \
			.node_xmask = DT_FOREACH_PROP_ELEM_SEP(node_id, x_mask, GET_X_OR, (|)),    \
			.node_ymask = DT_FOREACH_PROP_ELEM_SEP(node_id, y_mask, GET_Y_OR, (|)),    \
			.node_csd = DT_PROP(node_id, csd),                                         \
			.node_rsel_prsc = ((DT_ENUM_IDX(node_id, rselect) << 4u) |                 \
					    DT_ENUM_IDX(node_id, prescaler)),                      \
			.node_gain = ((DT_ENUM_IDX(node_id, analog_gain) << 4u) |                  \
				       DT_ENUM_IDX(node_id, digital_gain)),                        \
			.node_oversampling = DT_ENUM_IDX(node_id, filter_level)                    \
		},                                                                                 \
	), (/* do nothing... */))

#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
#define GET_SCROLLER_PARAM(node_id)                                                                \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, scroller_type), (                                    \
		{                                                                                  \
			.type = DT_ENUM_IDX(node_id, scroller_type),                               \
			.start_key = DT_PROP(node_id, start_key),                                  \
			.number_of_keys = DT_PROP(node_id, number_of_keys),                        \
			.resol_deadband = SCROLLER_RESOL_DEADBAND(                                 \
				DT_ENUM_IDX(node_id, scroller_resolution),                         \
				DT_ENUM_IDX(node_id, scr_db_percent)),                             \
			.position_hysteresis = DT_PROP(node_id, position_hysteresis),              \
			.contact_min_threshold = DT_PROP(node_id, contact_min_threshold)           \
		},                                                                                 \
	), (/* do nothing... */))
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */

#define GET_KEY_PARAM(node_id)                                                                     \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, threshold), (                                        \
		{                                                                                  \
			.channel_threshold = DT_PROP(node_id, threshold),                          \
			.channel_hysteresis = DT_ENUM_IDX(node_id, hysteresis),                    \
			.channel_aks_group = DT_ENUM_IDX(node_id, aks_group),                      \
		},                                                                                 \
	), (/* do nothing... */))

#define GET_BUTTON_EVENT_CODE(node_id)                                                             \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, y_mask), (DT_PROP(node_id, zephyr_code),)            \
	, (/* do nothing... */))

#define GET_SCROLLER_EVENT_CODE(node_id)                                                           \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, scroller_type), (DT_PROP(node_id, zephyr_code),)     \
	, (/* do nothing... */))

/* Macro to get the corresponding clock if available, otherwise NULL */
#define TOUCH_CLK_SYS(inst, clk)                                                                   \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(inst, clk),                                            \
		((void *)DT_INST_CLOCKS_CELL_BY_NAME(inst, clk, subsystem)),                       \
		(NULL))

#define TOUCH_ACQ_GEN_INIT(inst)                                                                   \
	{.num_sensor_nodes = DEF_NUM_CHANNELS,                                                     \
	 .acq_sensor_type = DT_INST_PROP(inst, def_sensor_type),                                   \
	 .calib_option_select =                                                                    \
		 ((DT_INST_ENUM_IDX(inst, def_ptc_tau_target) << CAL_CHRG_TIME_POS) |              \
		  DT_INST_ENUM_IDX(inst, def_ptc_cal_option)),                                     \
	 .freq_option_select = DT_INST_ENUM_IDX(inst, def_sel_freq_init),                          \
	 .ptc_interrupt_priority = DT_INST_PROP_BY_IDX(inst, interrupts, ISR_PRIORITY_IDX)}

#define FREQ_HOP_DELAY_SELECTION(node_id, prop, idx) DT_ENUM_IDX_BY_IDX(node_id, prop, idx),

/* this pin control define should be at top of the touch_config structure definition */
PINCTRL_DT_INST_DEFINE(0);

/* clang-format off */
static struct mchp_touch_config touch_config = {
	.clock_config = {.clock_dev = DEVICE_DT_GET(DT_NODELABEL(clock)),
			 .mclk_sys = TOUCH_CLK_SYS(0, mclk_ptc),
			 .gclk_sys = TOUCH_CLK_SYS(0, gclk_ptc)},
	.button_event_code = {DT_INST_FOREACH_CHILD(0, GET_BUTTON_EVENT_CODE)},
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	.scroller_event_code = {DT_INST_FOREACH_CHILD(0, GET_SCROLLER_EVENT_CODE)},
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER */
#if defined(CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER)
	.uart_dev = DEVICE_DT_GET(DT_INST_PROP(0, data_streamer_port)),
#endif /* CONFIG_INPUT_MCHP_TOUCH_DATASTREAMER */
	.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0)
};

static struct mchp_touch_data touch_data = {
	.time_to_measure_touch_var = 0u,
	.touch_postprocess_request = 0u,
	.module_error_code = 0u,
	.touch_detect_mask = 0u,
	.prev_buttons_data = 0u,
	.ptc_qtlib_acq_gen1 = TOUCH_ACQ_GEN_INIT(0),
	.ptc_seq_node_cfg1 = {DT_INST_FOREACH_CHILD(0, GET_NODE_PARAM)},
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE)
	.freq_hop_delay_selection = {DT_INST_FOREACH_PROP_ELEM(0, def_median_filter_frequencies,
							       FREQ_HOP_DELAY_SELECTION)},
	.qtm_freq_hop_autotune_config1 = {
		 .num_sensors = DEF_NUM_CHANNELS,
		 .num_freqs = NUM_FREQ_STEPS,
		 .enable_freq_autotune = DT_INST_PROP(0, def_freq_autotune_enable),
		 .max_variance_limit = DT_INST_PROP(0, freq_autotune_max_variance),
		 .autotune_count_in_limit = DT_INST_PROP(0, freq_autotune_count_in)},
	.qtm_freq_hop_autotune_data1 = {.module_status = 0u, .current_freq = 0u},
#endif /* CONFIG_INPUT_MCHP_TOUCH_EN_FREQ_AUTO_TUNE */
	.qtlib_key_grp_config_set1 = {DEF_NUM_SENSORS, DT_INST_PROP(0, def_touch_det_int),
				      DT_INST_PROP(0, def_max_on_duration),
				      DT_INST_PROP(0, def_anti_tch_det_int),
				      DT_INST_PROP(0, def_tch_drift_rate),
				      DT_INST_PROP(0, def_anti_tch_drift_rate),
				      DT_INST_PROP(0, def_drift_hold_time),
				      DT_INST_ENUM_IDX(0, def_anti_tch_recal_thrshld),
				      DT_INST_ENUM_IDX(0, def_reburst_mode)},
	.qtlib_key_configs_set1 = {DT_INST_FOREACH_CHILD(0, GET_KEY_PARAM)},
#if defined(CONFIG_INPUT_MCHP_TOUCH_EN_SCROLLER)
	.qtm_scroller_config1 = {DT_INST_FOREACH_CHILD(0, GET_SCROLLER_PARAM)}
#endif
};
/* clang-format on */

DEVICE_DT_INST_DEFINE(0, touch_driver_init, NULL, &touch_data, &touch_config, POST_KERNEL,
		      CONFIG_INPUT_INIT_PRIORITY, NULL);
