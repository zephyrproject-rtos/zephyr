/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define CONFIG_MAX30210_TRIGGER       1
#define CONFIG_SENSOR_MAX30210_STREAM 1
#ifdef MAX30210_TEST_OWN_THREAD
#define CONFIG_MAX30210_TRIGGER_OWN_THREAD 1
#define CONFIG_MAX30210_THREAD_STACK_SIZE  1024
#define CONFIG_MAX30210_THREAD_PRIORITY    5
#else
#define CONFIG_MAX30210_TRIGGER_GLOBAL_THREAD 1
#endif

#include "max30210.h"
#include <zephyr/drivers/sensor_clock.h>
#include <zephyr/ztest.h>

static int fake_gpio_interrupt(const struct gpio_dt_spec *spec, gpio_flags_t flags)
{
	ARG_UNUSED(spec);
	ARG_UNUSED(flags);
	return 0;
}

static int scheduled;
static int completed;
static int completion_error;
static bool fail_enable;
static bool fail_status_read;
static const struct device *resubmit_dev;
static uint8_t status_register;

#ifndef MAX30210_TEST_OWN_THREAD
static int fake_work_submit(struct k_work *work)
{
	ARG_UNUSED(work);
	scheduled++;
	return 1;
}
#endif

static void fake_sqe_ok(struct rtio_iodev_sqe *sqe, int result)
{
	completed++;
	completion_error = result;
	if (resubmit_dev != NULL) {
		const struct device *dev = resubmit_dev;

		resubmit_dev = NULL;
		status_register = TEMP_RDY_MASK;
		max30210_submit(dev, sqe);
	}
}

static void fake_sqe_err(struct rtio_iodev_sqe *sqe, int result)
{
	ARG_UNUSED(sqe);
	completed++;
	completion_error = result;
}

#define gpio_pin_interrupt_configure_dt fake_gpio_interrupt
#ifndef MAX30210_TEST_OWN_THREAD
#define k_work_submit fake_work_submit
#endif
#define rtio_iodev_sqe_ok  fake_sqe_ok
#define rtio_iodev_sqe_err fake_sqe_err
#include "max30210_trigger.c"
#undef LOG_MODULE_DECLARE
#define LOG_MODULE_DECLARE(...)
#include "max30210_stream.c"

static int ready_events;

int max30210_reg_read(const struct device *dev, uint8_t reg, uint8_t *val, uint8_t length)
{
	ARG_UNUSED(dev);

	if (reg == STATUS) {
		if (fail_status_read) {
			fail_status_read = false;
			return -EIO;
		}
		*val = status_register;
		status_register = 0;
	} else if (reg == FIFO_COUNTER_1) {
		*val = 0;
	} else if (reg == FIFO_COUNTER_2) {
		*val = MAX30210_FIFO_DEPTH;
	} else if (reg == FIFO_DATA) {
		memset(val, 0, length);
	} else {
		return -EIO;
	}
	return 0;
}

int max30210_reg_update(const struct device *dev, uint8_t reg, uint8_t mask, uint8_t val)
{
	ARG_UNUSED(dev);
	if (fail_enable && reg == INTERRUPT_ENABLE && mask == FIFO_FULL_EN_MASK && val == 1) {
		return -EIO;
	}
	return 0;
}

static void ready_handler(const struct device *dev, const struct sensor_trigger *trigger)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(trigger);
	ready_events++;
}

static void check_submission(bool fail, bool resubmit, bool fail_worker_read)
{
	static const struct device gpio;
	static const struct max30210_config config = {
		.interrupt_gpio.port = &gpio,
		.fifo_watermark = 4,
	};
	static struct max30210_data data;
	const struct device dev = {
		.name = "max30210-status-test",
		.config = &config,
		.data = &data,
	};
	struct sensor_stream_trigger trigger = {
		.trigger = SENSOR_TRIG_FIFO_WATERMARK,
		.opt = SENSOR_STREAM_DATA_INCLUDE,
	};
	struct sensor_read_config read_config = {
		.sensor = &dev,
		.is_streaming = true,
		.triggers = &trigger,
		.count = 1,
		.max = 1,
	};
	struct rtio_iodev iodev = {.data = &read_config};
	uint8_t buffer[sizeof(struct max30210_fifo_data) +
		       MAX30210_FIFO_DEPTH * MAX30210_BYTES_PER_SAMPLE] __aligned(8);
	struct rtio_iodev_sqe sqe = {
		.sqe.iodev = &iodev,
		.sqe.rx.buf = buffer,
		.sqe.rx.buf_len = sizeof(buffer),
	};
	struct max30210_fifo_data *fifo = (struct max30210_fifo_data *)buffer;

	scheduled = 0;
	completed = 0;
	ready_events = 0;
	memset(&data, 0, sizeof(data));
	data.temp_rdy_handler = ready_handler;
	fail_enable = fail;
	fail_status_read = false;
	resubmit_dev = resubmit ? &dev : NULL;
	status_register = TEMP_RDY_MASK | FIFO_FULL_MASK;
	data.dev = &dev;
#ifdef CONFIG_MAX30210_TRIGGER_OWN_THREAD
	k_sem_init(&data.gpio_sem, 0, K_SEM_MAX_LIMIT);
#endif

	max30210_submit(&dev, &sqe);
	zassert_equal(status_register, 0);
#ifdef CONFIG_MAX30210_TRIGGER_OWN_THREAD
	zassert_equal(k_sem_count_get(&data.gpio_sem), 1);
#else
	zassert_equal(scheduled, 1);
#endif
	fail_status_read = fail_worker_read;
	zassert_equal(max30210_thread_cb(&dev), fail_worker_read ? -EFAULT : 0);
	zassert_equal(ready_events, 1);
	zassert_equal(completed, 1);
	zassert_equal(completion_error, fail ? -EIO : 0);
	if (!fail) {
		zassert_equal(fifo->sample_count, MAX30210_FIFO_DEPTH);
		zassert_true((fifo->status & FIFO_FULL_MASK) != 0);
	}
	if (resubmit) {
#ifdef CONFIG_MAX30210_TRIGGER_OWN_THREAD
		zassert_equal(k_sem_count_get(&data.gpio_sem), 2);
#else
		zassert_equal(scheduled, 2);
#endif
		zassert_ok(max30210_thread_cb(&dev));
		zassert_equal(ready_events, 2);
	}
}

ZTEST(max30210_status, test_submission_preserves_queued_status)
{
	check_submission(false, false, false);
}

ZTEST(max30210_status, test_failed_submission_preserves_status)
{
	check_submission(true, false, false);
}

ZTEST(max30210_status, test_reentrant_stream_submission)
{
	check_submission(false, true, false);
}

ZTEST(max30210_status, test_failed_worker_read_preserves_status)
{
	check_submission(false, false, true);
}

ZTEST_SUITE(max30210_status, NULL, NULL, NULL, NULL, NULL);
