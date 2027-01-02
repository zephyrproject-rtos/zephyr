/*
 * Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Soft reset test for the flash_mspi_nor driver, on B-M2MEM-PACK1 cards.
 *
 * After a warm MCU reset, or when a bootloader hands over, the flash chip
 * may still be in a multi-line protocol and ignore commands sent on one
 * line. The test puts the chip into such a state on purpose and checks
 * whether the driver brings it back:
 *
 * 1. Power cycle the card through its LDO enable line. The chip starts in
 *    1S-1S-1S with default volatile settings.
 * 2. Check that RDID in 1S-1S-1S returns the jedec-id from the devicetree,
 *    which also shows that the right card is in the slot.
 * 3. Enter the state selected with CONFIG_TEST_SOFT_RESET_STATE_*, using
 *    1S-1S-1S commands.
 * 4. Check that the state was entered: RDID in the new protocol returns
 *    the ID and RDID in 1S-1S-1S does not. The first check is repeated
 *    after the second, in case the 1S-1S-1S command disturbed the state.
 * 5. Release the controller and run the deferred flash initialization.
 * 6. Check the result: the device_init() return value, then the JEDEC ID,
 *    and erase, write and read back a data pattern through the flash API.
 *
 * Steps 1 to 4 use the MSPI controller directly, with a device ID of their
 * own. A failure in any of them means that the state under test was not
 * set up, so it says nothing about the driver. Such messages start with
 * "setup:".
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define FLASH_NODE DT_NODELABEL(m2mem_flash)
#define AREA_NODE  DT_NODELABEL(m2mem_flash0)

#define ID_LEN    3
#define JEDEC_MFR DT_PROP_BY_IDX(FLASH_NODE, jedec_id, 0)

BUILD_ASSERT(DT_PROP_LEN(FLASH_NODE, jedec_id) >= ID_LEN,
	     "The flash node needs a jedec-id for the state checks");
BUILD_ASSERT(!IS_ENABLED(CONFIG_TEST_SOFT_RESET_STATE_QPI) || JEDEC_MFR == 0x9D,
	     "The QPI state is implemented for ISSI chips only");
BUILD_ASSERT(!(IS_ENABLED(CONFIG_TEST_SOFT_RESET_STATE_OPI_STR) ||
	       IS_ENABLED(CONFIG_TEST_SOFT_RESET_STATE_OPI_DTR)) || JEDEC_MFR == 0xC2,
	     "The OPI states are implemented for Macronix chips only");

/* Card power cycle, with the same timing the shield uses for its reset */
#define LDO_OFF_US 5000U
#define LDO_ON_US  10000U

/* How long to wait for the chip to report the state just entered */
#define STATE_SETTLE_US      10000U
#define STATE_SETTLE_STEP_US 100U

#define XFER_TIMEOUT_MS 100U

/* Last sector of the storage partition, used for the data pattern */
#define AREA_SIZE   4096U
#define AREA_OFFSET (DT_REG_ADDR(AREA_NODE) + DT_REG_SIZE(AREA_NODE) - AREA_SIZE)

/* Commands in 1S-1S-1S, common to both cards */
#define CMD_RDID 0x9FU
#define CMD_WREN 0x06U

/* ISSI IS25LP032D: QPIEN (8.20) and RDJDIDQ (8.30) */
#define ISSI_CMD_QPIEN   0x35U
#define ISSI_CMD_RDJDIDQ 0xAFU

/* Macronix MX25LM51245G: WRCR2 (10-8), Configuration Register 2 at
 * address 0 with SOPI in bit 0 and DOPI in bit 1, RDID in OPI (Table 10).
 * The RDID dummy cycles are the ones the mxicy,mx25u quirk of the driver
 * uses. In DTR, each ID byte comes out twice.
 */
#define MX_CMD_WRCR2      0x72U
#define MX_CR2_ADDR       0x00000000U
#define MX_CR2_SOPI       BIT(0)
#define MX_CR2_DOPI       BIT(1)
#define MX_OCMD_RDID      0x9F60U
#define MX_RDID_DUMMY_STR 4U
#define MX_RDID_DUMMY_DTR 5U

/* The same controller settings the driver applies before its first
 * command, see flash_chip_init() and NON_XIP_DEV_CFG_MASK there.
 */
#define TEST_CFG_MASK                                                                    \
	((MSPI_DEVICE_CONFIG_ALL &                                                       \
	  ~(MSPI_DEVICE_CONFIG_CMD_LEN | MSPI_DEVICE_CONFIG_ADDR_LEN |                   \
	    MSPI_DEVICE_CONFIG_READ_CMD | MSPI_DEVICE_CONFIG_WRITE_CMD |                 \
	    MSPI_DEVICE_CONFIG_RX_DUMMY | MSPI_DEVICE_CONFIG_TX_DUMMY |                  \
	    MSPI_DEVICE_CONFIG_IO_MODE)) |                                               \
	 MSPI_DEVICE_CONFIG_IO_MODE)

static const struct mspi_dev_cfg test_cfg = {
	.ce_num = DT_PROP_OR(FLASH_NODE, mspi_hardware_ce_num, 0),
	.freq = MIN(DT_PROP(FLASH_NODE, mspi_max_frequency), MHZ(50)),
	.io_mode = MSPI_IO_MODE_SINGLE,
	.data_rate = MSPI_DATA_RATE_SINGLE,
	.cpp = MSPI_CPP_MODE_0,
	.endian = DT_ENUM_IDX_OR(FLASH_NODE, mspi_endian, MSPI_XFER_BIG_ENDIAN),
	.ce_polarity = MSPI_CE_ACTIVE_LOW,
	.dqs_enable = false,
};

/* A device ID of the test's own, so the controller sees the driver as a
 * new user when the deferred initialization starts.
 */
static const struct mspi_dev_id test_id = MSPI_DEVICE_ID_DT(FLASH_NODE);

static const struct device *const flash_dev = DEVICE_DT_GET(FLASH_NODE);
static const struct device *const bus = DEVICE_DT_GET(DT_BUS(FLASH_NODE));
static const struct gpio_dt_spec ldo_en = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ldo_en_gpios);
static const uint8_t expected_id[] = DT_PROP(FLASH_NODE, jedec_id);

static uint8_t area_buf[256];

static int set_protocol(enum mspi_io_mode io_mode, enum mspi_data_rate data_rate)
{
	struct mspi_dev_cfg cfg = test_cfg;

	cfg.io_mode = io_mode;
	cfg.data_rate = data_rate;

	return mspi_dev_config(bus, &test_id,
			       MSPI_DEVICE_CONFIG_IO_MODE | MSPI_DEVICE_CONFIG_DATA_RATE, &cfg);
}

static int xfer(enum mspi_xfer_direction dir, uint32_t cmd, uint8_t cmd_length, uint32_t addr,
		uint8_t addr_length, uint16_t dummy, uint8_t *buf, uint32_t len)
{
	const struct mspi_xfer_packet packet = {
		.dir = dir,
		.cmd = cmd,
		.address = addr,
		.num_bytes = len,
		.data_buf = buf,
	};
	const struct mspi_xfer xfer = {
		.xfer_mode = MSPI_PIO,
		.cmd_length = cmd_length,
		.addr_length = addr_length,
		.rx_dummy = (dir == MSPI_RX) ? dummy : 0,
		.tx_dummy = (dir == MSPI_TX) ? dummy : 0,
		.packets = &packet,
		.num_packet = 1,
		.timeout = XFER_TIMEOUT_MS,
	};

	return mspi_transceive(bus, &test_id, &xfer);
}

static int read_id_1s(uint8_t *id)
{
	int rc = set_protocol(MSPI_IO_MODE_SINGLE, MSPI_DATA_RATE_SINGLE);

	if (rc == 0) {
		rc = xfer(MSPI_RX, CMD_RDID, 1, 0, 0, 0, id, ID_LEN);
	}

	return rc;
}

#if defined(CONFIG_TEST_SOFT_RESET_STATE_CLEAN)
#define STATE_NAME "1S-1S-1S"
#elif defined(CONFIG_TEST_SOFT_RESET_STATE_QPI)
#define STATE_NAME "4S-4S-4S (ISSI QPI)"

static int state_enter(void)
{
	return xfer(MSPI_TX, ISSI_CMD_QPIEN, 1, 0, 0, 0, NULL, 0);
}

static int state_read_id(uint8_t *id)
{
	int rc = set_protocol(MSPI_IO_MODE_QUAD, MSPI_DATA_RATE_SINGLE);

	if (rc == 0) {
		rc = xfer(MSPI_RX, ISSI_CMD_RDJDIDQ, 1, 0, 0, 0, id, ID_LEN);
	}

	return rc;
}
#else /* CONFIG_TEST_SOFT_RESET_STATE_OPI_STR || CONFIG_TEST_SOFT_RESET_STATE_OPI_DTR */
#define OPI_DTR IS_ENABLED(CONFIG_TEST_SOFT_RESET_STATE_OPI_DTR)
#define STATE_NAME (OPI_DTR ? "8D-8D-8D (Macronix DOPI)" : "8S-8S-8S (Macronix SOPI)")

static int state_enter(void)
{
	uint8_t cr2 = OPI_DTR ? MX_CR2_DOPI : MX_CR2_SOPI;
	int rc;

	rc = xfer(MSPI_TX, CMD_WREN, 1, 0, 0, 0, NULL, 0);
	if (rc == 0) {
		rc = xfer(MSPI_TX, MX_CMD_WRCR2, 1, MX_CR2_ADDR, 4, 0, &cr2, sizeof(cr2));
	}

	return rc;
}

static int state_read_id(uint8_t *id)
{
	uint8_t raw[2 * ID_LEN];
	int rc;

	if (OPI_DTR == 0) {
		rc = set_protocol(MSPI_IO_MODE_OCTAL, MSPI_DATA_RATE_SINGLE);
		if (rc == 0) {
			rc = xfer(MSPI_RX, MX_OCMD_RDID, 2, 0, 4, MX_RDID_DUMMY_STR, id, ID_LEN);
		}

		return rc;
	}

	rc = set_protocol(MSPI_IO_MODE_OCTAL, MSPI_DATA_RATE_DUAL);
	if (rc == 0) {
		rc = xfer(MSPI_RX, MX_OCMD_RDID, 2, 0, 4, MX_RDID_DUMMY_DTR, raw, sizeof(raw));
	}

	for (size_t i = 0; i < ID_LEN; i++) {
		id[i] = raw[2 * i];
	}

	return rc;
}
#endif

static int power_cycle(void)
{
	int rc;

	rc = gpio_pin_set_dt(&ldo_en, 0);
	if (rc == 0) {
		k_busy_wait(LDO_OFF_US);
		rc = gpio_pin_set_dt(&ldo_en, 1);
	}
	if (rc == 0) {
		k_busy_wait(LDO_ON_US);
	}

	return rc;
}

#if !defined(CONFIG_TEST_SOFT_RESET_STATE_CLEAN)
static bool state_id_matches(uint8_t *id)
{
	return state_read_id(id) == 0 && memcmp(id, expected_id, ID_LEN) == 0;
}

static void enter_state(void)
{
	uint8_t id[ID_LEN] = {0};
	uint32_t waited_us = 0;

	zassert_ok(state_enter(), "setup: cannot send the commands that enter %s", STATE_NAME);

	while (!state_id_matches(id)) {
		zassert_true(waited_us < STATE_SETTLE_US,
			     "setup: no ID in %s after entering it, read %02x %02x %02x",
			     STATE_NAME, id[0], id[1], id[2]);
		k_busy_wait(STATE_SETTLE_STEP_US);
		waited_us += STATE_SETTLE_STEP_US;
	}

	zassert_ok(read_id_1s(id), "setup: RDID in 1S-1S-1S failed");
	zassert_true(memcmp(id, expected_id, ID_LEN) != 0,
		     "setup: chip still answers RDID in 1S-1S-1S after entering %s",
		     STATE_NAME);

	zassert_true(state_id_matches(id),
		     "setup: chip left %s after the 1S-1S-1S check, read %02x %02x %02x",
		     STATE_NAME, id[0], id[1], id[2]);

	TC_PRINT("setup: chip is in %s\n", STATE_NAME);
}
#endif

static uint8_t pattern(size_t i)
{
	/* Different in every 256-byte page, so a page read from the wrong
	 * place does not go unnoticed.
	 */
	return (uint8_t)(i ^ (i >> 8) ^ 0xA5);
}

static void program_area(void)
{
	zassert_ok(flash_erase(flash_dev, AREA_OFFSET, AREA_SIZE), "erase failed");

	for (size_t off = 0; off < AREA_SIZE; off += sizeof(area_buf)) {
		for (size_t i = 0; i < sizeof(area_buf); i++) {
			area_buf[i] = pattern(off + i);
		}

		zassert_ok(flash_write(flash_dev, AREA_OFFSET + off, area_buf, sizeof(area_buf)),
			   "write at 0x%x failed", (uint32_t)(AREA_OFFSET + off));
	}
}

static void check_area(void)
{
	for (size_t off = 0; off < AREA_SIZE; off += sizeof(area_buf)) {
		zassert_ok(flash_read(flash_dev, AREA_OFFSET + off, area_buf, sizeof(area_buf)),
			   "read at 0x%x failed", (uint32_t)(AREA_OFFSET + off));

		for (size_t i = 0; i < sizeof(area_buf); i++) {
			zassert_equal(area_buf[i], pattern(off + i),
				      "data at 0x%x is 0x%02x, expected 0x%02x",
				      (uint32_t)(AREA_OFFSET + off + i), area_buf[i],
				      pattern(off + i));
		}
	}
}

ZTEST(mspi_nor_soft_reset, test_init_from_state)
{
	uint8_t id[ID_LEN] = {0};
	int rc;

	TC_PRINT("state under test: %s, initial-soft-reset: %s\n", STATE_NAME,
		 DT_PROP(FLASH_NODE, initial_soft_reset) ? "yes" : "no");

	zassert_false(device_is_ready(flash_dev),
		      "setup: flash driver already initialized, is zephyr,deferred-init set?");

	zassert_ok(power_cycle(), "setup: cannot power cycle the card");

	zassert_ok(mspi_dev_config(bus, &test_id, TEST_CFG_MASK, &test_cfg),
		   "setup: cannot configure the controller");

	zassert_ok(read_id_1s(id), "setup: RDID in 1S-1S-1S failed");
	zassert_mem_equal(id, expected_id, ID_LEN,
			  "setup: RDID after power-up read %02x %02x %02x, expected %02x %02x "
			  "%02x (wrong card in the slot?)",
			  id[0], id[1], id[2], expected_id[0], expected_id[1], expected_id[2]);

#if !defined(CONFIG_TEST_SOFT_RESET_STATE_CLEAN)
	enter_state();
#endif

	zassert_ok(set_protocol(MSPI_IO_MODE_SINGLE, MSPI_DATA_RATE_SINGLE),
		   "setup: cannot restore 1S-1S-1S on the controller");
	zassert_ok(mspi_get_channel_status(bus, 0), "setup: cannot release the controller");

	rc = device_init(flash_dev);
	TC_PRINT("device_init: %d\n", rc);

	if (!IS_ENABLED(CONFIG_TEST_SOFT_RESET_EXPECT_RECOVERY)) {
		zassert_true(rc < 0,
			     "initialization succeeded with no soft reset, so %s does not "
			     "affect the driver",
			     STATE_NAME);
		return;
	}

	zassert_ok(rc, "driver did not bring the chip back from %s", STATE_NAME);

	zassert_ok(flash_read_jedec_id(flash_dev, id), "JEDEC ID read failed");
	zassert_mem_equal(id, expected_id, ID_LEN, "JEDEC ID after init: %02x %02x %02x", id[0],
			  id[1], id[2]);

	program_area();
	check_area();
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(bus), "setup: MSPI controller not ready");
	zassert_true(gpio_is_ready_dt(&ldo_en), "setup: LDO enable GPIO not ready");
	zassert_ok(gpio_pin_configure_dt(&ldo_en, GPIO_OUTPUT_ACTIVE),
		   "setup: cannot configure the LDO enable GPIO");

	return NULL;
}

static void after_test(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Leave the card as it is after power-up. */
	(void)power_cycle();
}

ZTEST_SUITE(mspi_nor_soft_reset, NULL, suite_setup, NULL, after_test, NULL);
