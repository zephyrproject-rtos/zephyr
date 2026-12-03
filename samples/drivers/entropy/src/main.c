/*
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define SAMPLE_BYTES (CONFIG_SAMPLE_ENTROPY_CHECK_KB * 1024U)
#define CHUNK_SIZE   256U

/*
 * Pass criteria are deliberately wide (several standard deviations) so that
 * a healthy generator practically never fails: this is a sanity check, not a
 * certification test.
 * Chi-square with 255 degrees of freedom has a mean of 255 and a standard
 * deviation of about 23.
 */
#define CHI_SQUARE_MIN          150U
#define CHI_SQUARE_MAX          400U
/* Allowed deviation of the ratio of ones from 1/2, in thousandths */
#define ONES_RATIO_TOLERANCE_PM 5U

static const struct device *const rng = DEVICE_DT_GET(DT_CHOSEN(zephyr_entropy));

static uint8_t buf[4096];
static uint32_t histogram[256];

static volatile int isr_ret;
static volatile int isr_count;
static uint8_t isr_buf[16];

static void isr_timer_cb(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr_ret = entropy_get_entropy_isr(rng, isr_buf, sizeof(isr_buf), 0);
	isr_count++;
}

K_TIMER_DEFINE(isr_timer, isr_timer_cb, NULL);

static int check_thread_reads(void)
{
	static const size_t sizes[] = {1, 3, 4, 7, 16, 17, 64, 1000, sizeof(buf)};
	int failures = 0;

	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		int64_t start = k_uptime_get();
		int ret = entropy_get_entropy(rng, buf, sizes[i]);

		printk("READ len=%zu ret=%d time=%lld ms\n", sizes[i], ret, k_uptime_get() - start);
		if (ret != 0) {
			failures++;
		}
	}

	return failures;
}

/* Read from ISR context while a thread keeps draining the same driver */
static int check_isr_read(void)
{
	k_timer_start(&isr_timer, K_MSEC(10), K_MSEC(10));
	for (int i = 0; i < 200; i++) {
		(void)entropy_get_entropy(rng, buf, 32);
		k_msleep(5);
	}
	k_timer_stop(&isr_timer);

	printk("ISR reads=%d last_ret=%d\n", isr_count, isr_ret);

	/*
	 * entropy_get_entropy_isr() returns the number of bytes read, or a
	 * negative errno. -ENODATA is acceptable: the pool can be empty.
	 */
	if (isr_count == 0 || (isr_ret < 0 && isr_ret != -ENODATA)) {
		return 1;
	}

	return 0;
}

static int check_statistics(void)
{
	uint64_t ones = 0;
	uint64_t sum = 0;
	uint64_t chi_square_x100 = 0;
	uint64_t expected = SAMPLE_BYTES / 256U;
	uint64_t half = SAMPLE_BYTES * 4U;
	uint64_t dev_pm;
	int failures = 0;

	for (size_t done = 0; done < SAMPLE_BYTES; done += CHUNK_SIZE) {
		int ret = entropy_get_entropy(rng, buf, CHUNK_SIZE);

		if (ret != 0) {
			printk("STATS read failed: %d\n", ret);
			return 1;
		}

		for (size_t i = 0; i < CHUNK_SIZE; i++) {
			histogram[buf[i]]++;
			ones += POPCOUNT(buf[i]);
			sum += buf[i];
		}

		if (IS_ENABLED(CONFIG_SAMPLE_ENTROPY_CHECK_DUMP)) {
			if (done == 0) {
				printk("ENTROPY DUMP BEGIN\n");
			}
			for (size_t i = 0; i < CHUNK_SIZE; i++) {
				printk("%02x", buf[i]);
			}
			printk("\n");
		}
	}

	if (IS_ENABLED(CONFIG_SAMPLE_ENTROPY_CHECK_DUMP)) {
		printk("ENTROPY DUMP END\n");
	}

	for (int i = 0; i < 256; i++) {
		int64_t diff = (int64_t)histogram[i] - (int64_t)expected;

		chi_square_x100 += (uint64_t)(diff * diff) * 100U / expected;
	}

	/* Deviation of the ratio of ones from 1/2, in thousandths */
	dev_pm = (ones > half ? ones - half : half - ones) * 1000U / (SAMPLE_BYTES * 8U);

	printk("STATS bytes=%u chi_square=%u.%02u (255 dof) mean_x100=%u ones_dev=%u/1000\n",
	       SAMPLE_BYTES, (uint32_t)(chi_square_x100 / 100U), (uint32_t)(chi_square_x100 % 100U),
	       (uint32_t)(sum * 100U / SAMPLE_BYTES), (uint32_t)dev_pm);

	if (chi_square_x100 < CHI_SQUARE_MIN * 100U || chi_square_x100 > CHI_SQUARE_MAX * 100U) {
		printk("STATS chi-square out of range [%u, %u]\n", CHI_SQUARE_MIN, CHI_SQUARE_MAX);
		failures++;
	}

	if (dev_pm > ONES_RATIO_TOLERANCE_PM) {
		printk("STATS ratio of ones out of range\n");
		failures++;
	}

	return failures;
}

int main(void)
{
	int failures;

	printk("Entropy check on %s\n", rng->name);

	if (!device_is_ready(rng)) {
		printk("Entropy device not ready\n");
		return 0;
	}

	failures = check_thread_reads();
	failures += check_isr_read();
	failures += check_statistics();

	if (failures == 0) {
		printk("ENTROPY CHECK PASSED\n");
	} else {
		printk("ENTROPY CHECK FAILED (%d)\n", failures);
	}

	return 0;
}
