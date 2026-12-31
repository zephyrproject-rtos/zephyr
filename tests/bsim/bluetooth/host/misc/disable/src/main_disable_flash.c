/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* bt_disable() while a flash operation is in progress. With the Bluetooth
 * Controller, the nRF flash driver runs its operations in time slots of the
 * Controller's ticker, so here the operation overlaps bt_disable().
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>

#include "bs_tracing.h"
#include "bstests.h"
#include "babblekit/testcase.h"

#define STORAGE_ID   PARTITION_ID(storage_partition)
#define ITERATIONS   5
#define WRITER_PRIO  K_PRIO_COOP(1)
#define WRITER_STACK 1024

static K_THREAD_STACK_DEFINE(writer_stack, WRITER_STACK);
static struct k_thread writer_thread;
static K_SEM_DEFINE(writer_started, 0, 1);
static const struct flash_area *fa;
static int writer_err;

static void writer(void *p1, void *p2, void *p3)
{
	size_t len = (size_t)(uintptr_t)p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&writer_started);

	/* The erase is still in progress when the main thread disables
	 * Bluetooth, even if it takes only one time slot.
	 */
	writer_err = flash_area_erase(fa, 0, len);
}

static void check_erased(size_t len)
{
	uint8_t buf[16];

	for (size_t off = 0; off < len; off += sizeof(buf)) {
		int err = flash_area_read(fa, off, buf, sizeof(buf));

		TEST_ASSERT(err == 0, "flash_area_read failed (err %d)", err);

		for (size_t i = 0; i < sizeof(buf); i++) {
			TEST_ASSERT(buf[i] == 0xff, "Not erased at 0x%zx: 0x%02x", off + i, buf[i]);
		}
	}
}

static void test_disable_flash(void)
{
	struct flash_pages_info page;
	uint8_t data[32];
	size_t data_len;
	int err;

	err = flash_area_open(STORAGE_ID, &fa);
	TEST_ASSERT(err == 0, "flash_area_open failed (err %d)", err);

	err = flash_get_page_info_by_offs(flash_area_get_device(fa), fa->fa_off, &page);
	TEST_ASSERT(err == 0, "flash_get_page_info_by_offs failed (err %d)", err);

	data_len = flash_get_write_block_size(flash_area_get_device(fa));
	TEST_ASSERT(data_len <= sizeof(data), "Write block too big: %zu", data_len);
	memset(data, 0x5a, sizeof(data));

	for (int i = 0; i < ITERATIONS; i++) {
		/* Something to erase */
		err = flash_area_write(fa, 0, data, data_len);
		TEST_ASSERT(err == 0, "flash_area_write failed (err %d)", err);

		err = bt_enable(NULL);
		TEST_ASSERT(err == 0, "bt_enable failed (err %d)", err);

		writer_err = -EINPROGRESS;
		k_thread_create(&writer_thread, writer_stack, K_THREAD_STACK_SIZEOF(writer_stack),
				writer, (void *)(uintptr_t)page.size, NULL, NULL, WRITER_PRIO, 0,
				K_NO_WAIT);

		/* The writer runs first, and this thread runs again once the
		 * writer waits for its flash operation to be done
		 */
		k_sem_take(&writer_started, K_FOREVER);
		TEST_ASSERT(k_thread_join(&writer_thread, K_NO_WAIT) == -EBUSY,
			    "Flash operation already done");

		err = bt_disable();
		TEST_ASSERT(err == 0, "bt_disable failed (err %d)", err);

		err = k_thread_join(&writer_thread, K_SECONDS(5));
		TEST_ASSERT(err == 0, "Flash operation not done (err %d)", err);
		TEST_ASSERT(writer_err == 0, "flash_area_erase failed (err %d)", writer_err);

		check_erased(page.size);
	}

	/* Bluetooth still works */
	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "bt_enable failed (err %d)", err);

	err = bt_disable();
	TEST_ASSERT(err == 0, "bt_disable failed (err %d)", err);

	TEST_PASS("Disable during a flash operation passed");
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "disable_flash",
		.test_descr = "bt_disable() while a flash operation is in progress",
		.test_main_f = test_disable_flash,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_main_disable_flash_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
