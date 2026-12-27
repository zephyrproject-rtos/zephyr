/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 *
 * The application has data in the external flash, which "west flash"
 * programs through the external flash loader. It reads the data back through the
 * flash driver and checks it against values it computes.
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define FLASH_NODE DT_ALIAS(ext_nor0)
/* Start of the memory-mapped window of the flash controller */
#define MM_BASE    DT_REG_ADDR_BY_IDX(DT_PARENT(FLASH_NODE), 1)

#define WORDS          CONFIG_APP_EXT_DATA_WORDS
#define WORD(i)        (0x9e3779b9U * ((uint32_t)(i) + 1U))
#define EXT_WORD(i, _) WORD(i)

static const uint32_t ext_data[WORDS] __attribute__((section(".ext_flash_data"), used)) = {
	LISTIFY(WORDS, EXT_WORD, (,))
};

int main(void)
{
	const struct device *flash = DEVICE_DT_GET(FLASH_NODE);
	off_t offset = (off_t)((uintptr_t)ext_data - MM_BASE);
	uint32_t buf[64];
	int rc;

	printk("external data at %p, flash offset 0x%lx\n", (void *)ext_data, (long)offset);

	if (!device_is_ready(flash)) {
		printk("%s is not ready\n", flash->name);
		return 0;
	}

	for (uint32_t i = 0U; i < WORDS; i += ARRAY_SIZE(buf)) {
		uint32_t count = MIN(WORDS - i, ARRAY_SIZE(buf));

		rc = flash_read(flash, offset + i * sizeof(uint32_t), buf,
				count * sizeof(uint32_t));
		if (rc < 0) {
			printk("flash_read failed: %d\n", rc);
			return 0;
		}

		for (uint32_t j = 0U; j < count; j++) {
			if (buf[j] != WORD(i + j)) {
				printk("external data MISMATCH at word %u: 0x%08x, expected 0x%08x\n",
				       i + j, buf[j], WORD(i + j));
				return 0;
			}
		}
	}

	printk("external data OK, %u bytes\n", WORDS * (uint32_t)sizeof(uint32_t));

	return 0;
}
