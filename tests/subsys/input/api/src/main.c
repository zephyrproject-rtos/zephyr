/*
 * Copyright 2023 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/input/input.h>
#include <zephyr/ztest.h>
#include <zephyr/device.h>

static struct input_common_data fake_dev_data;
static const struct device fake_dev = {
	.data = &fake_dev_data,
};
static int message_count_filtered;
static int message_count_unfiltered;

#if CONFIG_INPUT_MODE_THREAD

static K_SEM_DEFINE(cb_start, 1, 1);
static K_SEM_DEFINE(cb_done, 1, 1);

static void input_cb_filtered(struct input_event *evt, void *user_data)
{
	TC_PRINT("%s: %d\n", __func__, message_count_filtered);

	k_sem_take(&cb_start, K_FOREVER);

	if (evt->dev == &fake_dev && evt->code == message_count_filtered) {
		message_count_filtered++;
	}

	k_sem_give(&cb_start);
}
INPUT_CALLBACK_DEFINE(&fake_dev, input_cb_filtered, NULL);

static void input_cb_unfiltered(struct input_event *evt, void *user_data)
{
	TC_PRINT("%s: %d\n", __func__, message_count_unfiltered);

	message_count_unfiltered++;

	if (message_count_unfiltered == CONFIG_INPUT_QUEUE_MAX_MSGS + 1) {
		TC_PRINT("cb: done\n");
		k_sem_give(&cb_done);
	}
}
INPUT_CALLBACK_DEFINE_NAMED(NULL, input_cb_unfiltered, NULL,
			    input_cb_unfiltered_custom_name);

ZTEST(input_api, test_sequence_thread)
{
	int i;
	int ret;

	message_count_filtered = 0;
	message_count_unfiltered = 0;

	k_sem_take(&cb_start, K_FOREVER);
	k_sem_take(&cb_done, K_FOREVER);

	/* fill the queue */
	for (i = 0; i < CONFIG_INPUT_QUEUE_MAX_MSGS; i++) {
		TC_PRINT("report: %d\n", i);
		ret = input_report_key(&fake_dev, i, 1);
		zassert_equal(ret, 0, "ret: %d", ret);
	}

	/* one extra with no dev to acconut for the message pending in the
	 * locked cb
	 */
	ret = input_report_key(NULL, 0, 1);
	zassert_equal(ret, 0, "ret: %d", ret);

	zassert_false(input_queue_empty());

	/* next message finds the queue full */
	ret = input_report(&fake_dev, INPUT_EV_KEY, 0, 1, K_NO_WAIT);
	zassert_equal(ret, -ENOMSG, "ret: %d", ret);

	k_sem_give(&cb_start);

	/* wait for cb to get all the messages */
	k_sem_take(&cb_done, K_FOREVER);

	zassert_equal(message_count_filtered, CONFIG_INPUT_QUEUE_MAX_MSGS);
	zassert_equal(message_count_unfiltered, CONFIG_INPUT_QUEUE_MAX_MSGS + 1);
}

#else /* CONFIG_INPUT_MODE_THREAD */

static void input_cb_filtered(struct input_event *evt, void *user_data)
{
	if (evt->dev == &fake_dev) {
		message_count_filtered++;
	}
}
INPUT_CALLBACK_DEFINE(&fake_dev, input_cb_filtered, NULL);

static void input_cb_unfiltered(struct input_event *evt, void *user_data)
{
	message_count_unfiltered++;
}
INPUT_CALLBACK_DEFINE(NULL, input_cb_unfiltered, NULL);

ZTEST(input_api, test_synchronous)
{
	int ret;

	message_count_filtered = 0;
	message_count_unfiltered = 0;

	ret = input_report_key(&fake_dev, 0, 1);
	zassert_equal(ret, 0, "ret: %d", ret);

	ret = input_report_key(NULL, 0, 1);
	zassert_equal(ret, 0, "ret: %d", ret);

	zassert_equal(message_count_filtered, 1);
	zassert_equal(message_count_unfiltered, 2);
}

static struct input_event last_event;

static void input_cb_last_event(struct input_event *evt, void *user_data)
{
	memcpy(&last_event, evt, sizeof(last_event));
}
INPUT_CALLBACK_DEFINE(NULL, input_cb_last_event, NULL);

ZTEST(input_api, test_report_apis)
{
	int ret;

	ret = input_report_key(&fake_dev, INPUT_KEY_A, 1);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_KEY);
	zassert_equal(last_event.code, INPUT_KEY_A);
	zassert_equal(last_event.value, 1);

	ret = input_report_key(&fake_dev, INPUT_KEY_B, 1234);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_KEY);
	zassert_equal(last_event.code, INPUT_KEY_B);
	zassert_equal(last_event.value, 1); /* key events are always 0 or 1 */

	ret = input_report_abs(&fake_dev, INPUT_ABS_X, 100);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_ABS);
	zassert_equal(last_event.code, INPUT_ABS_X);
	zassert_equal(last_event.value, 100);

	ret = input_report_rel(&fake_dev, INPUT_REL_Y, -100);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_REL);
	zassert_equal(last_event.code, INPUT_REL_Y);
	zassert_equal(last_event.value, -100);

	ret = input_report(&fake_dev, INPUT_EV_MSC, INPUT_MSC_SCAN, 0x12341234, K_FOREVER);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_MSC);
	zassert_equal(last_event.code, INPUT_MSC_SCAN);
	zassert_equal(last_event.value, 0x12341234);

	ret = input_report(&fake_dev, INPUT_EV_VENDOR_START, 0xaaaa, 0xaaaaaaaaU, K_FOREVER);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_VENDOR_START);
	zassert_equal(last_event.code, 0xaaaa);
	zassert_equal(last_event.value, 0xaaaaaaaaU);

	ret = input_report(&fake_dev, INPUT_EV_VENDOR_STOP, 0x5555, 0x55555555, K_FOREVER);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_VENDOR_STOP);
	zassert_equal(last_event.code, 0x5555);
	zassert_equal(last_event.value, 0x55555555);

	message_count_unfiltered = 0;
	ret = input_sync(&fake_dev);
	zassert_equal(ret, 0);
	if (IS_ENABLED(CONFIG_INPUT_SYNC)) {
		zassert_equal(message_count_unfiltered, 1);
		zassert_equal(last_event.dev, &fake_dev);
		zassert_equal(last_event.type, INPUT_EV_SYN);
		zassert_equal(last_event.code, INPUT_SYN_REPORT);
		zassert_equal(last_event.value, 0);
	} else {
		zassert_equal(message_count_unfiltered, 0);
		zassert_equal(last_event.type, INPUT_EV_VENDOR_STOP);
	}

	/* Second sync with no intervening event is automatically skipped */
	message_count_unfiltered = 0;
	ret = input_sync(&fake_dev);
	zassert_equal(ret, 0);
	zassert_equal(message_count_unfiltered, 0);

	/* Sync with NULL device is emitted unconditionally when enabled */
	message_count_unfiltered = 0;
	ret = input_sync(NULL);
	zassert_equal(ret, 0);
	if (IS_ENABLED(CONFIG_INPUT_SYNC)) {
		zassert_equal(message_count_unfiltered, 1);
		zassert_is_null(last_event.dev);
		zassert_equal(last_event.type, INPUT_EV_SYN);
		zassert_equal(last_event.code, INPUT_SYN_REPORT);
		zassert_equal(last_event.value, 0);
	} else {
		zassert_equal(message_count_unfiltered, 0);
	}

	ret = input_report(&fake_dev, INPUT_EV_KEY, INPUT_KEY_C, 1, K_NO_WAIT);
	zassert_equal(ret, 0);
	zassert_equal(last_event.dev, &fake_dev);
	zassert_equal(last_event.type, INPUT_EV_KEY);
	zassert_equal(last_event.code, INPUT_KEY_C);
	zassert_equal(last_event.value, 1);
}

#endif /* CONFIG_INPUT_MODE_THREAD */

static K_SEM_DEFINE(work_sem, 0, 1);
static k_tid_t last_work_tid;

static void test_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	last_work_tid = k_current_get();
	k_sem_give(&work_sem);
}

ZTEST(input_api, test_workqueue)
{
	static struct k_work work;
	static struct k_work_delayable dwork;
	int ret;

	k_work_init(&work, test_work_handler);
	k_work_init_delayable(&dwork, test_work_handler);

	k_sem_reset(&work_sem);
	last_work_tid = NULL;
	ret = input_work_submit(&work);
	zassert_equal(ret, 1);
	ret = k_sem_take(&work_sem, K_MSEC(100));
	zassert_equal(ret, 0);
	if (IS_ENABLED(CONFIG_INPUT_DEDICATED_WORKQUEUE)) {
		zassert_not_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	} else {
		zassert_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	}

	k_sem_reset(&work_sem);
	last_work_tid = NULL;
	ret = input_work_schedule(&dwork, K_MSEC(10));
	zassert_equal(ret, 1);
	ret = k_sem_take(&work_sem, K_MSEC(100));
	zassert_equal(ret, 0);
	if (IS_ENABLED(CONFIG_INPUT_DEDICATED_WORKQUEUE)) {
		zassert_not_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	} else {
		zassert_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	}

	k_sem_reset(&work_sem);
	last_work_tid = NULL;
	ret = input_work_reschedule(&dwork, K_MSEC(10));
	zassert_equal(ret, 1);
	ret = k_sem_take(&work_sem, K_MSEC(100));
	zassert_equal(ret, 0);
	if (IS_ENABLED(CONFIG_INPUT_DEDICATED_WORKQUEUE)) {
		zassert_not_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	} else {
		zassert_equal(last_work_tid, k_work_queue_thread_get(&k_sys_work_q));
	}
}

ZTEST_SUITE(input_api, NULL, NULL, NULL, NULL, NULL);
