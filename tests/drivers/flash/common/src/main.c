/*
 * Copyright (c) 2020-2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/mspi.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/devicetree.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/irq_offload.h>

#if defined(CONFIG_TEST_FORCE_STORAGE_PARTITION)
#define TEST_AREA	storage_partition
#elif defined(CONFIG_FLASH_INFINEON_RRAM)
#define TEST_AREA storage_partition_rram
#elif defined(CONFIG_NORDIC_QSPI_NOR)
#define TEST_AREA_DEV_NODE	DT_INST(0, nordic_qspi_nor)
#elif defined(SOC_SERIES_STM32N6X)
#define TEST_AREA_DEV_NODE	DT_INST(0, st_stm32_xspi_nor)
#elif defined(CONFIG_SPI_NOR)
#define TEST_AREA_DEV_NODE	DT_INST(0, jedec_spi_nor)
#elif defined(CONFIG_FLASH_MSPI_NOR)
#define TEST_AREA_DEV_NODE	DT_INST(0, jedec_nor)
#elif defined(CONFIG_FLASH_RENESAS_RA_QSPI)
#define TEST_AREA_DEV_NODE DT_INST(0, renesas_ra_qspi_nor)
#else
#define TEST_AREA	storage_partition
#endif

#if defined(CONFIG_FLASH_MSPI_NOR)
#define TEST_IS_DTR DT_ENUM_HAS_VALUE(DT_INST(0, jedec_nor), mspi_data_rate,              \
					  mspi_data_rate_dual)
#endif

/* TEST_AREA is only defined for configurations that rely on
 * fixed-partition nodes.
 */
#ifdef TEST_AREA

#define TEST_AREA_OFFSET	PARTITION_OFFSET(TEST_AREA)
#define TEST_AREA_SIZE		PARTITION_SIZE(TEST_AREA)
#define TEST_AREA_MAX		(TEST_AREA_OFFSET + TEST_AREA_SIZE)
#define TEST_AREA_DEVICE	PARTITION_DEVICE(TEST_AREA)

#elif defined(TEST_AREA_DEV_NODE)

#define TEST_AREA_DEVICE	DEVICE_DT_GET(TEST_AREA_DEV_NODE)
#if defined CONFIG_FLASH_RENESAS_RA_OSPI_B
#define TEST_AREA_OFFSET	0x40000
#else
#define TEST_AREA_OFFSET	0xff000
#endif

#if DT_NODE_HAS_PROP(TEST_AREA_DEV_NODE, size_in_bytes)
#define TEST_AREA_MAX DT_PROP(TEST_AREA_DEV_NODE, size_in_bytes)
#elif DT_NODE_HAS_PROP(TEST_AREA_DEV_NODE, size)
#define TEST_AREA_MAX (DT_PROP(TEST_AREA_DEV_NODE, size) / 8)
#else
#define TEST_AREA_MAX DT_REG_SIZE(TEST_AREA_DEV_NODE)
#endif

#else
#error "Unsupported configuration"
#endif

#define EXPECTED_SIZE	MAX(256, CONFIG_FLASH_FILL_BUFFER_SIZE)

#if !defined(CONFIG_FLASH_HAS_EXPLICIT_ERASE) &&		\
	!defined(CONFIG_FLASH_HAS_NO_EXPLICIT_ERASE)
#error There is no flash device enabled or it is missing Kconfig options
#endif

#if DT_NODE_HAS_PROP(DT_BUS(TEST_AREA_DEV_NODE), packet_data_limit)
#define CONTROLLER_PACKET_DATA_LIMIT  DT_PROP(DT_BUS(TEST_AREA_DEV_NODE), packet_data_limit)
#define BUFFER_SIZE_OVER_PACKET_LIMIT CONTROLLER_PACKET_DATA_LIMIT + 1
#endif

static const struct device *const flash_dev = TEST_AREA_DEVICE;
static struct flash_pages_info page_info;
static uint8_t __aligned(4) expected[EXPECTED_SIZE];
static uint8_t erase_value;
static bool ebw_required;

static void flash_driver_before(void *arg)
{
	int rc;

	ARG_UNUSED(arg);

	TC_PRINT("Test will run on device %s\n", flash_dev->name);
	zassert_true(device_is_ready(flash_dev));

	/* Check for erase is only needed when there is mix of devices */
	if (IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE)) {
		const struct flash_parameters *fparams = flash_get_parameters(flash_dev);

		erase_value = fparams->erase_value;
		ebw_required = flash_params_get_erase_cap(fparams) & FLASH_ERASE_C_EXPLICIT;
		/* For tests purposes use page (in nrf_qspi_nor page = 64 kB) */
		flash_get_page_info_by_offs(flash_dev, TEST_AREA_OFFSET,
					    &page_info);
	} else {
		TC_PRINT("No devices with erase requirement present\n");
		erase_value = 0x55;
		page_info.start_offset = TEST_AREA_OFFSET;
		/* test_flash_copy uses 2 pages, so split the test area */
		page_info.size = (TEST_AREA_MAX - TEST_AREA_OFFSET) / 2;
	}


	/* Check if test region is not empty */
	uint8_t buf[EXPECTED_SIZE];

	rc = flash_read(flash_dev, TEST_AREA_OFFSET,
			buf, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot read flash");

	/* Fill test buffer with random data */
	const uint8_t dev_erase_value = flash_get_parameters(flash_dev)->erase_value;

	for (int i = 0, val = 0; i < EXPECTED_SIZE; i++, val++) {
		/* Skip both the placeholder and the device erase value */
		while (((uint8_t)val == erase_value) || ((uint8_t)val == dev_erase_value)) {
			val++;
		}
		expected[i] = val;
	}

	/* Check if tested region fits in flash */
	zassert_true((TEST_AREA_OFFSET + EXPECTED_SIZE) <= TEST_AREA_MAX,
		     "Test area exceeds flash size");

	/* Check if test region is suitable for test_flash_copy */
	zassert_true((TEST_AREA_OFFSET + 2 * page_info.size) <= TEST_AREA_MAX,
		     "test_flash_copy needs 2 flash pages");

	/* Check if flash is cleared */
	if (IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE) && ebw_required) {
		bool is_buf_clear = true;

		for (off_t i = 0; i < EXPECTED_SIZE; i++) {
			if (buf[i] != erase_value) {
				is_buf_clear = false;
				break;
			}
		}

		if (!is_buf_clear) {
			/* Erase a nb of pages aligned to the EXPECTED_SIZE */
			rc = flash_erase(flash_dev, page_info.start_offset,
					(page_info.size *
					((EXPECTED_SIZE + page_info.size - 1)
					/ page_info.size)));

			zassert_equal(rc, 0, "Flash memory not properly erased");
		}
	}
}

ZTEST(flash_driver, test_read_unaligned_address)
{
	int rc;
	uint8_t buf[EXPECTED_SIZE];
	const uint8_t canary = erase_value;
	uint32_t start;

	/* Require even length reads and even offsets for DTR configurations */
	const uint8_t step = (IS_ENABLED(TEST_IS_DTR) ? 2 : 1);

	if (IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE) && ebw_required) {
		start = page_info.start_offset;
		/* Erase a nb of pages aligned to the EXPECTED_SIZE */
		rc = flash_erase(flash_dev, page_info.start_offset,
				(page_info.size *
				((EXPECTED_SIZE + page_info.size - 1)
				/ page_info.size)));

		zassert_equal(rc, 0, "Flash memory not properly erased");
	} else {
		start = TEST_AREA_OFFSET;
	}

	rc = flash_write(flash_dev,
			 start,
			 expected, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot write to flash");

	/* read buffer length*/
	for (off_t len = 0; len < 25; len += step) {
		/* address offset */
		for (off_t ad_o = 0; ad_o < 4; ad_o += step) {
			/* buffer offset; leave space for buffer guard */
			for (off_t buf_o = 1; buf_o < 5; buf_o++) {
				/* buffer overflow protection */
				buf[buf_o - 1] = canary;
				buf[buf_o + len] = canary;
				memset(buf + buf_o, 0, len);
				rc = flash_read(flash_dev,
						start + ad_o,
						buf + buf_o, len);
				zassert_equal(rc, 0, "Cannot read flash");
				zassert_equal(memcmp(buf + buf_o,
						expected + ad_o,
						len),
					0, "Flash read failed at len=%d, "
					"ad_o=%d, buf_o=%d", (int)len, (int)ad_o, (int)buf_o);
				/* check buffer guards */
				zassert_equal(buf[buf_o - 1], canary,
					"Buffer underflow at len=%d, "
					"ad_o=%d, buf_o=%d", (int)len, (int)ad_o, (int)buf_o);
				zassert_equal(buf[buf_o + len], canary,
					"Buffer overflow at len=%d, "
					"ad_o=%d, buf_o=%d", (int)len, (int)ad_o, (int)buf_o);
			}
		}
	}
}

ZTEST(flash_driver, test_read_across_erased_page)
{
	const struct flash_parameters *fparams = flash_get_parameters(flash_dev);
	size_t block_size = fparams->write_block_size;
	off_t second_page = page_info.start_offset + page_info.size;
	off_t read_offset;
	size_t read_span;
	size_t read_size;
	size_t write_size;
	size_t boundary_step;
	const uint8_t programmed_value = 0xa5;
	const uint8_t step = (IS_ENABLED(TEST_IS_DTR) ? 2 : 1);
	uint8_t __aligned(4) write_buf[512];
	uint8_t read_buf[64];
	uint8_t boundary_buf[4];

	if (!IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE) || !ebw_required ||
	    !flash_params_erase_value_readable(fparams)) {
		ztest_test_skip();
		return;
	}

	if (block_size == 0 || block_size > sizeof(write_buf)) {
		ztest_test_skip();
		return;
	}
	zassert_true(page_info.size >= block_size && page_info.size % block_size == 0,
		     "Page size %zu is incompatible with write block size %zu",
		     page_info.size, block_size);

	write_size = ((2 * step + block_size - 1) / block_size) * block_size;
	if (write_size > page_info.size) {
		ztest_test_skip();
		return;
	}

	boundary_step = second_page % step;
	boundary_step = boundary_step == 0 ? step : step - boundary_step;
	read_span = MIN(write_size, sizeof(read_buf) / 2);
	read_span -= read_span % step;
	read_size = 2 * read_span - 2 * boundary_step;
	memset(write_buf, programmed_value, write_size);

	zassert_ok(flash_erase(flash_dev, page_info.start_offset, 2 * page_info.size),
		   "Cannot erase test pages");

	read_offset = second_page - write_size;
	zassert_ok(flash_write(flash_dev, read_offset, write_buf, write_size),
		   "Cannot write first page block");
	zassert_ok(flash_write(flash_dev, second_page, write_buf, write_size),
		   "Cannot write second page block");
	zassert_ok(flash_erase(flash_dev, second_page, page_info.size),
		   "Cannot erase second test page");

	read_offset = second_page - read_span + boundary_step;
	zassert_ok(flash_read(flash_dev, read_offset, read_buf, read_size),
		   "Cannot read across erased page boundary");
	zassert_mem_equal(read_buf, write_buf + write_size - read_span + boundary_step,
			  read_span - boundary_step,
			  "Programmed data before page boundary differs");
	for (size_t i = read_span - boundary_step; i < read_size; i++) {
		zassert_equal(read_buf[i], erase_value,
			      "Expected erased value at offset %zu", i);
	}

	zassert_ok(flash_read(flash_dev, second_page - boundary_step, boundary_buf,
			      2 * boundary_step),
		   "Cannot read partial words across page boundary");
	for (size_t i = 0; i < boundary_step; i++) {
		zassert_equal(boundary_buf[i], programmed_value,
			      "Programmed byte before page boundary differs");
	}
	for (size_t i = boundary_step; i < 2 * boundary_step; i++) {
		zassert_equal(boundary_buf[i], erase_value,
			      "Expected erased byte after page boundary");
	}
}

ZTEST(flash_driver, test_flash_fill)
{
	uint8_t buf[EXPECTED_SIZE];
	int rc;
	off_t i;

	if (IS_ENABLED(CONFIG_FLASH_HAS_EXPLICIT_ERASE) && ebw_required) {
		/* Erase a nb of pages aligned to the EXPECTED_SIZE */
		rc = flash_erase(flash_dev, page_info.start_offset,
				(page_info.size *
				((EXPECTED_SIZE + page_info.size - 1)
				/ page_info.size)));

		zassert_equal(rc, 0, "Flash memory not properly erased");
	} else {
		rc = flash_fill(flash_dev, 0x55, page_info.start_offset,
				(page_info.size *
				((EXPECTED_SIZE + page_info.size - 1)
				/ page_info.size)));
		zassert_equal(rc, 0, "Leveling memory with fill failed\n");
	}

	/* Fill the device with 0xaa */
	rc = flash_fill(flash_dev, 0xaa, page_info.start_offset,
			(page_info.size *
			((EXPECTED_SIZE + page_info.size - 1)
			/ page_info.size)));
	zassert_equal(rc, 0, "Fill failed\n");

	rc = flash_read(flash_dev, TEST_AREA_OFFSET,
			buf, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot read flash");

	for (i = 0; i < EXPECTED_SIZE; i++) {
		if (buf[i] != 0xaa) {
			break;
		}
	}
	zassert_equal(i, EXPECTED_SIZE, "Expected device to be filled with 0xaa");
}

ZTEST(flash_driver, test_flash_flatten)
{
	uint8_t buf[EXPECTED_SIZE];
	int rc;
	off_t i;

	rc = flash_flatten(flash_dev, page_info.start_offset,
			   (page_info.size *
			   ((EXPECTED_SIZE + page_info.size - 1)
			   / page_info.size)));

	zassert_equal(rc, 0, "Flash not leveled not properly erased");

	/* Fill the device with 0xaa */
	rc = flash_fill(flash_dev, 0xaa, page_info.start_offset,
			(page_info.size *
			((EXPECTED_SIZE + page_info.size - 1)
			/ page_info.size)));
	zassert_equal(rc, 0, "Fill failed\n");

	rc = flash_read(flash_dev, TEST_AREA_OFFSET,
			buf, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot read flash");

	for (i = 0; i < EXPECTED_SIZE; i++) {
		if (buf[i] != 0xaa) {
			break;
		}
	}
	zassert_equal(i, EXPECTED_SIZE, "Expected device to be filled with 0xaa");
}

ZTEST(flash_driver, test_flash_erase)
{
	int rc;
	uint8_t read_buf[EXPECTED_SIZE];
	bool comparison_result;
	const struct flash_parameters *fparams = flash_get_parameters(flash_dev);

	erase_value = fparams->erase_value;

	/* Write test data */
	rc = flash_write(flash_dev, page_info.start_offset, expected, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot write to flash");

	/* Confirm write operation */
	rc = flash_read(flash_dev, page_info.start_offset, read_buf, EXPECTED_SIZE);
	zassert_equal(rc, 0, "Cannot read flash");

	comparison_result = true;
	for (int i = 0; i < EXPECTED_SIZE; i++) {
		if (read_buf[i] != expected[i]) {
			comparison_result = false;
			TC_PRINT("i=%d:\tread_buf[i]=%d\texpected[i]=%d\n", i, read_buf[i],
				 expected[i]);
		}
	}
	zassert_true(comparison_result, "Write operation failed");
	/* Cross check - confirm that expected data is pseudo-random */
	zassert_not_equal(read_buf[0], expected[1], "These values shall be different");

	/* Erase a nb of pages aligned to the EXPECTED_SIZE */
	rc = flash_erase(
		flash_dev, page_info.start_offset,
		(page_info.size * ((EXPECTED_SIZE + page_info.size - 1) / page_info.size)));
	zassert_equal(rc, 0, "Flash memory not properly erased");

	if (flash_params_erase_value_readable(fparams)) {
		/* Confirm erase operation */
		rc = flash_read(flash_dev, page_info.start_offset, read_buf, EXPECTED_SIZE);
		zassert_equal(rc, 0, "Cannot read flash");

		comparison_result = true;
		for (int i = 0; i < EXPECTED_SIZE; i++) {
			if (read_buf[i] != erase_value) {
				comparison_result = false;
				TC_PRINT("i=%d:\tread_buf[i]=%d\texpected=%d\n", i, read_buf[i],
					 erase_value);
			}
		}
		zassert_true(comparison_result, "Erase operation failed");
	}

	/* Cross check - confirm that expected data
	 * doesn't contain erase_value
	 */
	zassert_not_equal(expected[0], erase_value, "These values shall be different");
}

#ifdef CONFIG_TEST_FLASH_WRITE_FROM_ISR
static int isr_write_rc;

static void write_from_isr(const void *arg)
{
	ARG_UNUSED(arg);

	isr_write_rc = flash_write(flash_dev, page_info.start_offset, expected, EXPECTED_SIZE);
}

ZTEST(flash_driver, test_flash_write_from_isr)
{
	uint8_t read_buf[EXPECTED_SIZE];
	int rc;

	isr_write_rc = -EINVAL;
	irq_offload(write_from_isr, NULL);
	zassert_ok(isr_write_rc, "Cannot write to flash from ISR context");

	rc = flash_read(flash_dev, page_info.start_offset, read_buf, EXPECTED_SIZE);
	zassert_ok(rc, "Cannot read flash");
	zassert_mem_equal(read_buf, expected, EXPECTED_SIZE, "Data written from ISR differs");
}
#endif /* CONFIG_TEST_FLASH_WRITE_FROM_ISR */

ZTEST(flash_driver, test_flash_write_read_over_the_packet_limit)
{

#if !defined(CONTROLLER_PACKET_DATA_LIMIT)
	TC_PRINT("Given bus controller does not have 'packet_data_limit' property\n");
	ztest_test_skip();
#else
	int rc;
	const uint8_t pattern = 0xA1;
	static uint8_t large_data_buf[BUFFER_SIZE_OVER_PACKET_LIMIT];

	/* Flatten area corresponding to the size of two packets */
	rc = flash_flatten(flash_dev, page_info.start_offset, 2 * CONTROLLER_PACKET_DATA_LIMIT);
	zassert_equal(rc, 0, "Flash flatten failed: %d", rc);

	/* Fill flash area with buffer size over the configured packet limit */
	rc = flash_fill(flash_dev, pattern, page_info.start_offset, BUFFER_SIZE_OVER_PACKET_LIMIT);
	zassert_equal(rc, 0, "Flash fill failed");

	/* Read flash area with buffer size over the MSPI packet limit */
	rc = flash_read(flash_dev, page_info.start_offset, large_data_buf,
			BUFFER_SIZE_OVER_PACKET_LIMIT);
	zassert_equal(rc, 0, "Flash read failed");

	/* Compare read data to the pre-defined pattern */
	for (int i = 0; i < BUFFER_SIZE_OVER_PACKET_LIMIT; i++) {
		zassert_equal(large_data_buf[i], pattern,
			      "large_data_buf[%u]=%x read, does not match written pattern %x", i,
			      large_data_buf[i], pattern);
	}
#endif
}

ZTEST(flash_driver, test_supply_gpios_control)
{
	if (!DT_NODE_HAS_PROP(TEST_AREA_DEV_NODE, supply_gpios)) {
		ztest_test_skip();
	}

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), test_gpios)
	const struct gpio_dt_spec test_gpio =
		GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), test_gpios);
	zassert_true(gpio_is_ready_dt(&test_gpio), "Test GPIO is not ready\n");
	zassert_ok(gpio_pin_configure_dt(&test_gpio, GPIO_INPUT | GPIO_PULL_DOWN),
		   "Failed to configure test pin\n");
	zassert_equal(gpio_pin_get(test_gpio.port, test_gpio.pin), 1, "Supply GPIO is not set\n");
#endif
}

struct test_cb_data_type {
	size_t page_counter; /* used to count how many pages was iterated */
	size_t exit_page;    /* terminate iteration when this page is reached */
};

static bool flash_callback(const struct flash_pages_info *info, void *data)
{
	struct test_cb_data_type *cb_data = (struct test_cb_data_type *)data;

	cb_data->page_counter++;

	if (cb_data->page_counter >= cb_data->exit_page) {
		return false;
	}

	return true;
}

ZTEST(flash_driver, test_get_size)
{
#if CONFIG_TEST_DRIVER_FLASH_SIZE != -1
	uint64_t size;

	zassert_ok(flash_get_size(flash_dev, &size));
	zassert_equal(size, (uint64_t)CONFIG_TEST_DRIVER_FLASH_SIZE, "Expected %llu, got %llu\n",
		      (uint64_t)CONFIG_TEST_DRIVER_FLASH_SIZE, size);
#else
	/* The test is sipped only because there is no uniform way to get device size */
	ztest_test_skip();
#endif
}

ZTEST(flash_driver, test_flash_page_layout)
{
	int rc;
	struct flash_pages_info page_info_off = {0};
	struct flash_pages_info page_info_idx = {0};
	size_t page_count;
	struct test_cb_data_type test_cb_data = {0};

#if !defined(CONFIG_FLASH_PAGE_LAYOUT)
	ztest_test_skip();
#endif

	/* Get page info with flash_get_page_info_by_offs() */
	rc = flash_get_page_info_by_offs(flash_dev, TEST_AREA_OFFSET, &page_info_off);
	zassert_true(rc == 0, "flash_get_page_info_by_offs returned %d", rc);
	TC_PRINT("start_offset=0x%tx\tsize=%zd\tindex=%lu\n",
		 (ptrdiff_t)page_info_off.start_offset, page_info_off.size,
		 (unsigned long)page_info_off.index);
	zassert_true(page_info_off.start_offset >= 0, "start_offset is %d", rc);
	zassert_true(page_info_off.size > 0, "size is %d", rc);
	zassert_true(page_info_off.index >= 0, "index is %d", rc);

	/* Get info for the same page with flash_get_page_info_by_idx() */
	rc = flash_get_page_info_by_idx(flash_dev, page_info_off.index, &page_info_idx);
	zassert_true(rc == 0, "flash_get_page_info_by_offs returned %d", rc);
	zassert_equal(page_info_off.start_offset, page_info_idx.start_offset);
	zassert_equal(page_info_off.size, page_info_idx.size);
	zassert_equal(page_info_off.index, page_info_idx.index);

	page_count = flash_get_page_count(flash_dev);
	TC_PRINT("page_count=%zu\n", page_count);
	zassert_true(page_count > 0, "flash_get_page_count returned %d", rc);
	zassert_true(page_count >= page_info_off.index);

	/* Test that callback is executed for every page */
	test_cb_data.exit_page = page_count + 1;
	flash_page_foreach(flash_dev, flash_callback, &test_cb_data);
	zassert_true(page_count == test_cb_data.page_counter,
		     "page_count = %zu not equal to pages counted with cb = %zu", page_count,
		     test_cb_data.page_counter);

	/* Test that callback can cancel iteration */
	test_cb_data.page_counter = 0;
	test_cb_data.exit_page = page_count >> 1;
	flash_page_foreach(flash_dev, flash_callback, &test_cb_data);
	zassert_true(test_cb_data.exit_page == test_cb_data.page_counter,
		     "%zu pages were iterated while it shall stop on page %zu",
		     test_cb_data.page_counter, test_cb_data.exit_page);
}

static void test_flash_copy_inner(const struct device *src_dev, off_t src_offset,
				  const struct device *dst_dev, off_t dst_offset, off_t size,
				  uint8_t *buf, size_t buf_size, int expected_result)
{
	off_t remaining = size;
	int actual_result;

	if ((expected_result == 0) && (size != 0) && (src_offset != dst_offset)) {
		/* prepare for successful copy */
		zassert_ok(flash_flatten(src_dev, src_offset, (size_t)size));
		zassert_ok(flash_fill(src_dev, 0xaa, src_offset, (size_t)size));
		zassert_ok(flash_flatten(dst_dev, dst_offset, (size_t)size));
	}

	/* perform copy (if args are valid) */
	actual_result = flash_copy(src_dev, src_offset, dst_dev, dst_offset, size, buf, buf_size);
	zassert_equal(actual_result, expected_result,
		      "flash_copy(%p, %tx, %p, %tx, %zu, %p, %zu) failed: expected: %d actual: %d",
		      src_dev, (ptrdiff_t)src_offset, dst_dev, (ptrdiff_t)dst_offset, (size_t)size,
		      buf, buf_size, expected_result, actual_result);

	if ((expected_result == 0) && (size != 0) && (src_offset != dst_offset)) {
		/* verify a successful copy */
		while (remaining > 0) {
			size_t read_size = MIN((size_t)remaining, buf_size);

			zassert_ok(flash_read(dst_dev, dst_offset, buf, read_size));
			for (size_t i = 0; i < read_size; i++) {
				zassert_equal(buf[i], 0xaa, "incorrect data (%02x) at %zu", buf[i],
					      (size_t)(size - remaining + i));
			}
			remaining -= (off_t)read_size;
			dst_offset += (off_t)read_size;
		}
	}
}

ZTEST(flash_driver, test_flash_copy)
{
	uint8_t buf[EXPECTED_SIZE];
	const off_t off_max = (sizeof(off_t) == sizeof(int32_t)) ? INT32_MAX : INT64_MAX;

	/*
	 * Rather than explicitly testing 128+ permutations of input,
	 * merge redundant cases:
	 *  - src_dev or dst_dev are invalid
	 *  - src_offset or dst_offset are invalid
	 *  - src_offset + size or dst_offset + size overflow
	 *  - buf is NULL
	 *  - buf size is invalid
	 */
	test_flash_copy_inner(NULL, -1, NULL, -1, -1, NULL, 0, -EINVAL);
	test_flash_copy_inner(NULL, -1, NULL, -1, -1, NULL, sizeof(buf), -EINVAL);
	test_flash_copy_inner(NULL, -1, NULL, -1, -1, buf, sizeof(buf), -EINVAL);
	test_flash_copy_inner(NULL, -1, NULL, -1, page_info.size, buf, sizeof(buf), -EINVAL);
	test_flash_copy_inner(NULL, -1, NULL, -1, page_info.size, buf, sizeof(buf), -EINVAL);
	test_flash_copy_inner(NULL, page_info.start_offset, NULL,
			      page_info.start_offset + page_info.size, page_info.size, buf,
			      sizeof(buf), -ENODEV);
	test_flash_copy_inner(flash_dev, page_info.start_offset, flash_dev,
			      page_info.start_offset + page_info.size, page_info.size, buf,
			      sizeof(buf), 0);

	/* zero-sized copy should succeed */
	test_flash_copy_inner(flash_dev, page_info.start_offset, flash_dev,
			      page_info.start_offset + page_info.size, 0, buf, sizeof(buf), 0);

	/* copy with same offset should succeed */
	test_flash_copy_inner(flash_dev, page_info.start_offset, flash_dev, page_info.start_offset,
			      page_info.size, buf, sizeof(buf), 0);

	/* copy with integer overflow should fail */
	test_flash_copy_inner(flash_dev, off_max, flash_dev, page_info.start_offset, 42, buf,
			      sizeof(buf), -EINVAL);

	/* copy with overlapping ranges should fail */
	test_flash_copy_inner(flash_dev, page_info.start_offset, flash_dev,
			      page_info.start_offset + (page_info.size / 4),
			      page_info.size - (page_info.size / 4), buf, sizeof(buf), -EINVAL);
}

ZTEST_SUITE(flash_driver, NULL, NULL, flash_driver_before, NULL, NULL);
