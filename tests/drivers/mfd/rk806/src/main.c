/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/mfd/rk8xx.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/ztest.h>

static const struct device *const pmic = DEVICE_DT_GET(DT_NODELABEL(pmic));
static const struct device *const buck = DEVICE_DT_GET(DT_NODELABEL(buck));
static const struct device *const sd_io = DEVICE_DT_GET(DT_NODELABEL(sd_io));

/* A test controller lets us inject errors in spi_release() as well as transfers. */
static const struct spi_config *owner;
static uint8_t regs[256] = {[0x5a] = 0x80, [0x5b] = 0x62, [0x52] = 0xe0};
static uint8_t aux_regs[256] = {[0x5a] = 0x80, [0x5b] = 0x62};
static uint8_t addr;
static unsigned int releases;
static unsigned int writes;
static int tx_error;
static int command_error;
static int rx_error;
static int release_error;
static int non_owner_error = -EINVAL;
static unsigned int probe_releases;

static int transfer(const struct device *dev, const struct spi_config *config,
		    const struct spi_buf_set *tx, const struct spi_buf_set *rx)
{
	const uint8_t *cmd;
	uint8_t *bank = config->peripheral == 0 ? regs : aux_regs;

	if (rx != NULL) {
		bool bad_id = config->peripheral == DT_REG_ADDR(DT_NODELABEL(bad_id));


		if (tx != NULL || config != owner || rx->count != 1 || rx->buffers->len != 1) {
			return -EINVAL;
		}
		*(uint8_t *)rx->buffers->buf = bad_id ? 0xff : bank[addr];
		return rx_error;
	}

	if (tx_error != 0) {
		return tx_error;
	}
	if (owner != NULL || tx == NULL || tx->count != 1 || tx->buffers->len < 3) {
		return -EINVAL;
	}
	cmd = tx->buffers->buf;
	if (cmd[2] != 0) {
		return -EINVAL;
	}
	if (cmd[0] == 0 && tx->buffers->len == 3 && (config->operation & SPI_LOCK_ON) != 0 &&
	    (config->operation & SPI_HOLD_ON_CS) != 0) {
		owner = config;
		addr = cmd[1];
		return command_error;
	}
	if (config->peripheral < 2 && cmd[0] == 0x80 && tx->buffers->len == 4 &&
	    (config->operation & (SPI_LOCK_ON | SPI_HOLD_ON_CS)) == 0) {
		bank[cmd[1]] = cmd[3];
		writes++;
		return 0;
	}
	return -EINVAL;
}

static int release(const struct device *dev, const struct spi_config *config)
{
	releases++;
	if (config != owner) {
		return non_owner_error;
	}
	/* Fail the first release after reading CHIP_VER, retaining the bus. */
	if (config->peripheral == DT_REG_ADDR(DT_NODELABEL(probe_fault)) && addr == 0x5b) {
		probe_releases++;
		if (probe_releases == 1) {
			return -EIO;
		}
	}
	if (release_error == 0) {
		owner = NULL;
	}
	return release_error;
}

static DEVICE_API(spi, test_api) = {
	.transceive = transfer,
	.release = release,
};

SPI_DEVICE_DT_DEFINE(DT_NODELABEL(spi0), NULL, NULL, NULL, NULL, POST_KERNEL,
		     CONFIG_SPI_INIT_PRIORITY, &test_api);

static void *setup(void)
{
	static bool first_setup = true;

	zassert_true(device_is_ready(pmic));
	zassert_false(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(bad_id))));
	zassert_true(device_is_ready(buck));
	zassert_true(device_is_ready(sd_io));
	if (first_setup) {
		zassert_equal(writes, 0);
		first_setup = false;
	}
	return NULL;
}

ZTEST(rk806, test_probe_release_failure)
{
	uint8_t value;

	zassert_false(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(probe_fault))));
	zassert_equal(probe_releases, 2);
	zassert_is_null(owner);
	zassert_ok(mfd_rk8xx_reg_read(pmic, 0x5a, &value));
	zassert_equal(value, 0x80);
}

ZTEST(rk806, test_release_errors)
{
	const int errors[] = {-EINVAL, -EPERM, -EIO};

	for (size_t i = 0; i < ARRAY_SIZE(errors); i++) {
		uint8_t value = 0x55;
		unsigned int count = releases;

		/*
		 * Initial command failure before lock acquisition: best-effort
		 * release fails as non-owner but must not wedge future calls.
		 */
		non_owner_error = errors[i];
		tx_error = -EBUSY;
		zassert_equal(mfd_rk8xx_reg_read(pmic, 0x5a, &value), -EBUSY);
		tx_error = 0;
		zassert_equal(value, 0x55);
		zassert_ok(mfd_rk8xx_reg_read(pmic, 0x5a, &value));
		zassert_equal(value, 0x80);
		zassert_equal(releases, count + 2);

		/*
		 * Confirmed ownership with release failure: any negative errno
		 * (including -EINVAL and -EPERM) must keep release pending and
		 * block switching to the write config until release succeeds.
		 */
		release_error = errors[i];
		zassert_equal(mfd_rk8xx_reg_read(pmic, 0x5b, &value), errors[i]);
		zassert_equal(value, 0x80);
		zassert_not_null(owner);
		zassert_equal(mfd_rk8xx_reg_write(pmic, 0x52, 0xe0), errors[i]);
		zassert_not_null(owner);
		release_error = 0;
		zassert_ok(mfd_rk8xx_reg_write(pmic, 0x52, 0xe0));
		zassert_is_null(owner);
		zassert_equal(releases, count + 5);
	}
	non_owner_error = -EINVAL;
}

ZTEST(rk806, test_failed_command)
{
	uint8_t value = 0x55;
	unsigned int count = releases;

	/* The controller acquired the lock before the command failed. */
	command_error = -ETIMEDOUT;
	zassert_equal(mfd_rk8xx_reg_read(pmic, 0x5a, &value), -ETIMEDOUT);
	zassert_equal(releases, count + 1);
	zassert_is_null(owner);

	command_error = 0;
	zassert_ok(mfd_rk8xx_reg_read(pmic, 0x5a, &value));
	zassert_equal(value, 0x80);
	zassert_is_null(owner);
}

ZTEST(rk806, test_failed_read)
{
	const int errors[] = {-EINVAL, -EPERM, -EIO};
	uint8_t value = 0x55;
	unsigned int count = releases;

	rx_error = -ETIMEDOUT;
	zassert_equal(mfd_rk8xx_reg_read(pmic, 0x5a, &value), -ETIMEDOUT);
	zassert_equal(releases, count + 1);
	zassert_equal(value, 0x55);

	for (size_t i = 0; i < ARRAY_SIZE(errors); i++) {
		rx_error = -ETIMEDOUT;
		release_error = errors[i];
		zassert_equal(mfd_rk8xx_reg_read(pmic, 0x5a, &value), -ETIMEDOUT);
		rx_error = 0;
		zassert_equal(value, 0x55);
		zassert_not_null(owner);
		zassert_equal(mfd_rk8xx_reg_write(pmic, 0x52, 0xe0), errors[i]);
		release_error = 0;
		zassert_ok(mfd_rk8xx_reg_write(pmic, 0x52, 0xe0));
		zassert_is_null(owner);
	}
}

ZTEST(rk806, test_buck_ranges)
{
	int32_t uv;

	zassert_equal(regulator_count_voltages(buck), 256);
	zassert_ok(regulator_set_voltage(buck, 1000000, 1600000));
	zassert_equal(regs[0x1a], 80);
	zassert_ok(regulator_set_voltage(buck, 1499000, 1500000));
	zassert_equal(regs[0x1a], 160);
	zassert_ok(regulator_set_voltage(buck, 3400000, 3400000));
	zassert_equal(regs[0x1a], 236);
	zassert_ok(regulator_list_voltage(buck, 255, &uv));
	zassert_equal(uv, 3400000);
	zassert_equal(regulator_list_voltage(buck, 65536, &uv), -EINVAL);
}

ZTEST(rk806, test_independent_outputs)
{
	const struct device *aux = DEVICE_DT_GET(DT_NODELABEL(aux_io));
	int32_t uv;

	/* Both PMICs use the same PLDO5 register address on different chip selects. */
	zassert_true(device_is_ready(aux));
	zassert_ok(regulator_set_voltage(sd_io, 1800000, 1800000));
	zassert_ok(regulator_set_voltage(aux, 3300000, 3300000));
	zassert_equal(regs[0x52], 0x68);
	zassert_equal(aux_regs[0x52], 0xe0);
	zassert_ok(regulator_get_voltage(sd_io, &uv));
	zassert_equal(uv, 1800000);
	zassert_ok(regulator_get_voltage(aux, &uv));
	zassert_equal(uv, 3300000);
}

ZTEST(rk806, test_pldo5)
{
	int32_t uv;

	zassert_ok(regulator_enable(sd_io));
	zassert_equal(regs[5], 0x22);
	zassert_ok(regulator_set_voltage(sd_io, 1800000, 1800000));
	zassert_equal(regs[0x52], 0x68);
	zassert_ok(regulator_get_voltage(sd_io, &uv));
	zassert_equal(uv, 1800000);
	zassert_equal(regulator_set_voltage(sd_io, 1800001, 1800002), -EINVAL);
	zassert_equal(regulator_set_voltage(sd_io, 3400000, 3400000), -EINVAL);
	tx_error = -EIO;
	zassert_equal(regulator_set_voltage(sd_io, 3300000, 3300000), -EIO);
	tx_error = 0;
	zassert_equal(regs[0x52], 0x68);
	zassert_ok(regulator_set_voltage(sd_io, 3300000, 3300000));
	zassert_equal(regs[0x52], 0xe0);
	zassert_ok(regulator_disable(sd_io));
	zassert_equal(regs[5], 0x20);
}

ZTEST_SUITE(rk806, NULL, setup, NULL, NULL, NULL);
