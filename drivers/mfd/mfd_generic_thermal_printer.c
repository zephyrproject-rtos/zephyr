/*
 * Copyright 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_generic_thermal_printer

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/mfd/generic_thermal_printer.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mfd_generic_thermal_printer, CONFIG_MFD_LOG_LEVEL);

#define MFD_GENERIC_THERMAL_PRINTER_READ_TIMEOUT_MS	2000
#define MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE		16

#define MFD_GENERIC_THERMAL_PRINTER_TIMINGS_DOTS_MIN		8
#define MFD_GENERIC_THERMAL_PRINTER_TIMINGS_DOTS_MAX		2048
#define MFD_GENERIC_THERMAL_PRINTER_TIMINGS_TIME_MIN		30
#define MFD_GENERIC_THERMAL_PRINTER_TIMINGS_TIME_MAX		2550
#define MFD_GENERIC_THERMAL_PRINTER_TIMINGS_INTERVAL_MAX	2550

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD

struct mfd_generic_thermal_printer_write {
	const struct device *mfd;
	bool command;
	uint8_t *data;
	size_t len;
};

K_MSGQ_DEFINE_STATIC_TYPE(mfd_generic_thermal_printer_msgq,
			  struct mfd_generic_thermal_printer_write,
			  CONFIG_MFD_GENERIC_THERMAL_PRINTER_QUEUE_MAX_MSGS);

/* Safe due to being set only once */
static bool mfd_generic_thermal_printer_thread_started;

#endif

struct mfd_generic_thermal_printer_config {
	const struct device *serial;
	const uint8_t *initialize_cmd;
	const size_t initialize_cmd_len;
	const uint8_t *online_cmd;
	const size_t online_cmd_len;
	const uint8_t *paper_status_cmd;
	const size_t paper_status_cmd_len;
	const uint8_t *paper_status_has_value;
	const size_t paper_status_has_value_len;
	const uint8_t *set_timings_cmd;
	const size_t set_timings_cmd_len;
	const size_t set_timings_cmd_replace_dots;
	const size_t set_timings_cmd_replace_time;
	const size_t set_timings_cmd_replace_interval;
	bool no_timings_cmd;
};

struct mfd_generic_thermal_printer_data {
#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	struct k_mutex retry_mutex;
#endif
	int error;
	bool has_paper;
	uint32_t timings_dots;
	uint32_t timings_time;
	uint32_t timings_interval;
};

static void mfd_generic_thermal_printer_write(const struct device *dev,
					      const uint8_t *const data, const size_t len)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;

	for (size_t i = 0U; i < len; i++) {
		uart_poll_out(config->serial, data[i]);
	}
}

static int mfd_generic_thermal_printer_read(const struct device *dev, uint8_t *buf, size_t len)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(MFD_GENERIC_THERMAL_PRINTER_READ_TIMEOUT_MS));
	size_t read = 0U;
	int ret;

	while (read < len) {
		ret = uart_poll_in(config->serial, &buf[read]);
		if (ret == 0) {
			read++;
			continue;
		} else if (ret != -1) {
			return ret;
		}
		if (sys_timepoint_expired(end)) {
			return -ETIMEDOUT;
		}
		k_yield();
	}

	return 0;
}

static void mfd_generic_thermal_printer_flush(const struct device *dev)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;
	uint8_t c;
	int ret;

	while (true) {
		ret = uart_poll_in(config->serial, &c);
		if (ret != 0) {
			return;
		}
	}
}

static bool mfd_generic_thermal_printer_has_paper(const struct device *dev)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;
	struct mfd_generic_thermal_printer_data *data = dev->data;
	uint8_t read_buf[MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	/* Some printers return a readable string when there is no paper, flush it. */
	mfd_generic_thermal_printer_flush(dev);
	mfd_generic_thermal_printer_write(dev, config->paper_status_cmd,
					  config->paper_status_cmd_len);
	ret = mfd_generic_thermal_printer_read(dev, read_buf,
					       config->paper_status_has_value_len);
	data->error = ret;
	if (ret < 0) {
		LOG_ERR("Failed to get printer %p status: %d", dev, ret);
		return data->has_paper;
	}

	ret = memcmp(config->paper_status_has_value, read_buf, config->paper_status_has_value_len);
	if (ret != 0) {
		LOG_WRN("Printer %p indicates it has no paper (%d)", dev, ret);
		data->has_paper = false;
	} else {
		data->has_paper = true;
	}

	return data->has_paper;
}

static int mfd_generic_thermal_printer_init(const struct device *dev)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;
	struct mfd_generic_thermal_printer_data *data = dev->data;
	uint8_t read_buf[MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];
	int ret;

	if (!device_is_ready(config->serial)) {
		LOG_ERR_DEVICE_NOT_READY(config->serial);
		return -ENODEV;
	}

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	ret = k_mutex_init(&data->retry_mutex);
	if (ret != 0) {
		return ret;
	}
#endif

	LOG_DBG("Reset printer at %p", dev);
	mfd_generic_thermal_printer_write(dev, config->initialize_cmd, config->initialize_cmd_len);
	mfd_generic_thermal_printer_write(dev, config->online_cmd, config->online_cmd_len);
	mfd_generic_thermal_printer_write(dev, config->paper_status_cmd,
					  config->paper_status_cmd_len);
	ret = mfd_generic_thermal_printer_read(dev, read_buf, config->paper_status_has_value_len);
	if (ret < 0) {
		LOG_ERR("Failed to get printer %p status: %d", dev, ret);
		return ret;
	}
	if (memcmp(config->paper_status_has_value, read_buf,
	    config->paper_status_has_value_len) != 0) {
		LOG_WRN("Printer %p indicates it has no paper", dev);
		data->has_paper = false;
	} else {
		data->has_paper = true;
	}

	ret = mfd_generic_thermal_printer_timings(dev, data->timings_dots, data->timings_time,
						  data->timings_interval);

	/* Fail init only if the issue is invalid configuration */
	if (ret == -EINVAL) {
		return ret;
	}

	return 0;
}

static int mfd_generic_thermal_printer_process(const struct device *dev,
					       const uint8_t *const data,
					       const size_t len,
					       const bool command)
{
#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	struct mfd_generic_thermal_printer_data *dev_data = dev->data;

	(void)k_mutex_lock(&dev_data->retry_mutex, K_FOREVER);
#endif

	if (command) {
		mfd_generic_thermal_printer_write(dev, data, len);
#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
		(void)k_mutex_unlock(&dev_data->retry_mutex);
#endif
		return 0;
	}

	if (!mfd_generic_thermal_printer_has_paper(dev)) {
#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
		(void)k_mutex_unlock(&dev_data->retry_mutex);
#endif
		return -ENOSPC;
	}

	mfd_generic_thermal_printer_write(dev, data, len);

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	(void)k_mutex_unlock(&dev_data->retry_mutex);
#endif

	return 0;
}

int mfd_generic_thermal_printer_queue_noalloc(const struct device *dev,
					      uint8_t *data,
					      const size_t len,
					      const bool command)
{
	struct mfd_generic_thermal_printer_data *dev_data = dev->data;
	int ret;

	if (dev_data->error != 0) {
		k_free(data);
		return dev_data->error;
	}

	if (!command && !dev_data->has_paper) {
		k_free(data);
		return -ENOSPC;
	}

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	/* Process only synchronously at init */
	if (!mfd_generic_thermal_printer_thread_started) {
		ret = mfd_generic_thermal_printer_process(dev, data, len, command);
		k_free(data);
		return ret;
	}

	struct mfd_generic_thermal_printer_write write = {
		.mfd = dev,
		.data = data,
		.len = len,
		.command = command,
	};

	ret = k_msgq_put(&mfd_generic_thermal_printer_msgq, &write, K_FOREVER);
	if (ret < 0) {
		k_free(data);
		LOG_ERR("Failed to queue data");
	}

	return ret;
#else
	ret = mfd_generic_thermal_printer_process(dev, data, len, command);
	k_free(data);
	return ret;
#endif
}

int mfd_generic_thermal_printer_queue(const struct device *dev,
				      const uint8_t *const data,
				      const size_t len,
				      const bool command)
{
	struct mfd_generic_thermal_printer_data *dev_data = dev->data;

	if (dev_data->error != 0) {
		return dev_data->error;
	}

	if (!command && !dev_data->has_paper) {
		return -ENOSPC;
	}

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	int ret;

	/* Process only synchronously at init */
	if (!mfd_generic_thermal_printer_thread_started) {
		return mfd_generic_thermal_printer_process(dev, data, len, command);
	}

	struct mfd_generic_thermal_printer_write write = {
		.mfd = dev,
		.data = k_malloc(len),
		.len = len,
		.command = command,
	};

	if (write.data == NULL) {
		LOG_ERR("Failed to allocate data storage");
		return -ENOMEM;
	}

	memcpy(write.data, data, len);

	ret = k_msgq_put(&mfd_generic_thermal_printer_msgq, &write, K_FOREVER);
	if (ret < 0) {
		k_free(write.data);
		LOG_ERR("Failed to queue data");
	}

	return ret;
#else
	return mfd_generic_thermal_printer_process(dev, data, len, command);
#endif
}

int mfd_generic_thermal_printer_timings(const struct device *dev,
					const uint32_t dots,
					const uint32_t time_,
					const uint32_t interval)
{
	const struct mfd_generic_thermal_printer_config *config = dev->config;
	struct mfd_generic_thermal_printer_data *data = dev->data;
	uint8_t buf[MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE];

	if (config->no_timings_cmd) {
		return 0;
	}

	if (dots < MFD_GENERIC_THERMAL_PRINTER_TIMINGS_DOTS_MIN
	    || dots > MFD_GENERIC_THERMAL_PRINTER_TIMINGS_DOTS_MAX) {
		return -EINVAL;
	}
	if (time_ < MFD_GENERIC_THERMAL_PRINTER_TIMINGS_TIME_MIN
	    || time_ > MFD_GENERIC_THERMAL_PRINTER_TIMINGS_TIME_MAX) {
		return -EINVAL;
	}
	if (interval > MFD_GENERIC_THERMAL_PRINTER_TIMINGS_INTERVAL_MAX) {
		return -EINVAL;
	}

	data->timings_dots = dots;
	data->timings_time = time_;
	data->timings_interval = interval;

	memcpy(buf, config->set_timings_cmd, config->set_timings_cmd_len);
	buf[config->set_timings_cmd_replace_dots] = data->timings_dots / 8U - 1U;
	buf[config->set_timings_cmd_replace_time] = data->timings_time / 10U;
	buf[config->set_timings_cmd_replace_interval] = data->timings_interval / 10U;

	return mfd_generic_thermal_printer_queue(dev, buf, config->set_timings_cmd_len, true);
}

int mfd_generic_thermal_printer_retry(const struct device *dev)
{
	struct mfd_generic_thermal_printer_data *data = dev->data;

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	(void)k_mutex_lock(&data->retry_mutex, K_FOREVER);
#endif
	(void)mfd_generic_thermal_printer_has_paper(dev);

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD
	(void)k_mutex_unlock(&data->retry_mutex);
#endif

	if (data->error != 0) {
		return data->error;
	}

	if (!data->has_paper) {
		return -ENOSPC;
	}

	return data->error;
}

#ifdef CONFIG_MFD_GENERIC_THERMAL_PRINTER_MODE_THREAD

static void mfd_generic_thermal_printer_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct mfd_generic_thermal_printer_write write;
	int ret;

	mfd_generic_thermal_printer_thread_started = true;

	while (true) {
		ret = k_msgq_get(&mfd_generic_thermal_printer_msgq, &write, K_FOREVER);
		if (ret != 0) {
			LOG_ERR("k_msgq_get error: %d", ret);
			continue;
		}

		ret = mfd_generic_thermal_printer_process(write.mfd,
							  write.data,
							  write.len,
							  write.command);

		if (ret != 0) {
			LOG_WRN("Write of %zu bytes failed: %d", write.len, ret);
		}

		k_free(write.data);
	}
}

K_THREAD_DEFINE(mfd_generic_thermal_printer,
		CONFIG_MFD_GENERIC_THERMAL_PRINTER_THREAD_STACK_SIZE,
		mfd_generic_thermal_printer_thread,
		NULL, NULL, NULL,
		K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

#endif

#define MFD_GENERIC_THERMAL_PRINTER_DEFINE(inst)						\
	static const struct mfd_generic_thermal_printer_config					\
			mfd_generic_thermal_printer_config##inst = {				\
		.serial = DEVICE_DT_GET(DT_INST_BUS(inst)),					\
		.initialize_cmd = (const uint8_t[]) DT_INST_PROP(inst, initialize_cmd),	\
		.initialize_cmd_len = DT_INST_PROP_LEN(inst, initialize_cmd),			\
		.online_cmd = (const uint8_t[]) DT_INST_PROP(inst, online_cmd),			\
		.online_cmd_len = DT_INST_PROP_LEN(inst, online_cmd),				\
		.paper_status_cmd = (const uint8_t[]) DT_INST_PROP(inst, paper_status_cmd),	\
		.paper_status_cmd_len = DT_INST_PROP_LEN(inst, paper_status_cmd),		\
		.paper_status_has_value = (const uint8_t[]) DT_INST_PROP(inst,			\
			paper_status_has_value),						\
		.paper_status_has_value_len = DT_INST_PROP_LEN(inst, paper_status_has_value),	\
		.set_timings_cmd = (const uint8_t[]) DT_INST_PROP(inst, set_timings_cmd),	\
		.set_timings_cmd_len = DT_INST_PROP_LEN(inst, set_timings_cmd),			\
		.set_timings_cmd_replace_dots = DT_INST_PROP(inst,				\
							     set_timings_cmd_replace_dots),	\
		.set_timings_cmd_replace_time = DT_INST_PROP(inst,				\
							     set_timings_cmd_replace_time),	\
		.set_timings_cmd_replace_interval = DT_INST_PROP(inst,				\
							     set_timings_cmd_replace_interval),	\
		.no_timings_cmd = DT_INST_PROP(inst, no_timings_cmd),				\
	};											\
												\
	BUILD_ASSERT(MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE					\
		>= DT_INST_PROP_LEN(inst, paper_status_has_value),				\
		"paper-status-has-value must be shorter than "					\
		STRINGIFY(MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE));				\
	BUILD_ASSERT(MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE					\
		>= DT_INST_PROP_LEN(inst, set_timings_cmd),					\
		"set-timings-cmd must be shorter than "						\
		STRINGIFY(MFD_GENERIC_THERMAL_PRINTER_BUFFER_SIZE));				\
	BUILD_ASSERT(DT_INST_PROP(inst, set_timings_cmd_replace_dots) <				\
		     DT_INST_PROP_LEN(inst, set_timings_cmd),					\
		     "set-timings-cmd-replace-dots must be within set-timings-cmd");		\
	BUILD_ASSERT(DT_INST_PROP(inst, set_timings_cmd_replace_time) <				\
		     DT_INST_PROP_LEN(inst, set_timings_cmd),					\
		     "set-timings-cmd-replace-time must be within set-timings-cmd");		\
	BUILD_ASSERT(DT_INST_PROP(inst, set_timings_cmd_replace_interval) <			\
		     DT_INST_PROP_LEN(inst, set_timings_cmd),					\
		     "set-timings-cmd-replace-interval must be within set-timings-cmd");	\
												\
	static struct mfd_generic_thermal_printer_data						\
		mfd_generic_thermal_printer_data##inst = {					\
		.timings_dots = DT_INST_PROP(inst, init_timings_dots),				\
		.timings_time = DT_INST_PROP(inst, init_timings_time),				\
		.timings_interval = DT_INST_PROP(inst, init_timings_interval),			\
		.error = 0,									\
	};											\
												\
	DEVICE_DT_INST_DEFINE(inst, &mfd_generic_thermal_printer_init, NULL,			\
			      &mfd_generic_thermal_printer_data##inst,				\
			      &mfd_generic_thermal_printer_config##inst, POST_KERNEL,		\
			      CONFIG_MFD_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(MFD_GENERIC_THERMAL_PRINTER_DEFINE)
