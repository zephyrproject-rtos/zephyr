/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/misc/bao1x_bio/bao1x_bio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* The RAM console of the dabao/bao1x/bio0 to bio3 board targets, in the RAM of the core */
#define BIO_CONSOLE_OFFSET 0xf80
#define BIO_CONSOLE_SIZE   0x80

int main(void)
{
	static const uint8_t bio_core0_image[] = {
#include <bio_core0.inc>
	};
	static const uint8_t bio_core1_image[] = {
#include <bio_core1.inc>
	};
	static const uint8_t bio_core2_image[] = {
#include <bio_core2.inc>
	};
	static const uint8_t bio_core3_image[] = {
#include <bio_core3.inc>
	};
	static const struct {
		const uint8_t *data;
		size_t size;
	} images[BAO1X_BIO_NUM_CORES] = {
		{bio_core0_image, sizeof(bio_core0_image)},
		{bio_core1_image, sizeof(bio_core1_image)},
		{bio_core2_image, sizeof(bio_core2_image)},
		{bio_core3_image, sizeof(bio_core3_image)},
	};
	const struct device *bio = DEVICE_DT_GET(DT_NODELABEL(bio));
	char console[BIO_CONSOLE_SIZE];
	int ret;

	if (!device_is_ready(bio)) {
		printk("%s is not ready\n", bio->name);
		return 0;
	}

	for (uint8_t core = 0; core < BAO1X_BIO_NUM_CORES; core++) {
		ret = bao1x_bio_load(bio, core, images[core].data, images[core].size);
		if (ret != 0) {
			printk("Loading BIO core %u failed: %d\n", core, ret);
			return 0;
		}
	}

	ret = bao1x_bio_start(bio, BIT_MASK(BAO1X_BIO_NUM_CORES));
	if (ret != 0) {
		printk("Starting the BIO cores failed: %d\n", ret);
		return 0;
	}

	printk("Started %u BIO cores\n", BAO1X_BIO_NUM_CORES);

	k_msleep(100);

	/* The vex core reaches the RAM of a BIO core only while that core is stopped */
	ret = bao1x_bio_stop(bio, BIT_MASK(BAO1X_BIO_NUM_CORES));
	if (ret != 0) {
		printk("Stopping the BIO cores failed: %d\n", ret);
		return 0;
	}

	for (uint8_t core = 0; core < BAO1X_BIO_NUM_CORES; core++) {
		ret = bao1x_bio_read(bio, core, BIO_CONSOLE_OFFSET, console, sizeof(console));
		if (ret != 0) {
			printk("Reading the console of BIO core %u failed: %d\n", core, ret);
			return 0;
		}

		console[sizeof(console) - 1] = '\0';
		printk("BIO core %u: %s", core, console);
	}

	return 0;
}
