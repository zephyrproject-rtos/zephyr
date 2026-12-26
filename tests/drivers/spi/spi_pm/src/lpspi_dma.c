/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <zephyr/ztest.h>

void test_lpspi_pm_stop_dma(const struct device *dev, const struct device *tx_dev,
			    uint32_t tx_channel, const struct device *rx_dev,
			    uint32_t rx_channel);

#define lpspi_pm_active   test_lpspi_pm_active
#define lpspi_pm_finish   test_lpspi_pm_finish
#define lpspi_pm_stop_dma test_lpspi_pm_stop_dma
#define lpspi_runtime_put  test_lpspi_runtime_put
#include "../../../../../drivers/spi/spi_nxp_lpspi/spi_nxp_lpspi_dma.c"
#undef lpspi_runtime_put
#undef lpspi_pm_stop_dma
#undef lpspi_pm_finish
#undef lpspi_pm_active

static LPSPI_Type registers;
static struct spi_nxp_dma_data dma_data;
static struct lpspi_data test_data;
static struct lpspi_config test_config;
static bool transfer_active;
static int completion_count;
static int completion_status;
static int finish_count;
static int runtime_put_count;

static const struct spi_config peripheral_config = {
	.operation = SPI_OP_MODE_PERIPHERAL | SPI_WORD_SET(8),
};

static const struct device spi_dev = {
	.name = "test_lpspi",
	.config = &test_config,
	.data = &test_data,
};

static const struct device dma_dev = {
	.name = "test_dma",
};

bool test_lpspi_pm_active(const struct device *dev)
{
	ARG_UNUSED(dev);

	return transfer_active;
}

void test_lpspi_pm_finish(const struct device *dev)
{
	struct lpspi_data *data = dev->data;

	data->pm.finishing = false;
	transfer_active = false;
	finish_count++;
}

void test_lpspi_runtime_put(const struct device *dev)
{
	ARG_UNUSED(dev);

	runtime_put_count++;
}

void test_lpspi_pm_stop_dma(const struct device *dev, const struct device *tx_dev,
			    uint32_t tx_channel, const struct device *rx_dev,
			    uint32_t rx_channel)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(tx_dev);
	ARG_UNUSED(tx_channel);
	ARG_UNUSED(rx_dev);
	ARG_UNUSED(rx_channel);
}

static void transfer_complete(const struct device *dev, int status, void *userdata)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(userdata);

	completion_count++;
	completion_status = status;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	ARG_UNUSED(lpspi_dma_init);

	/* The HAL marks read-only register fields const; this instance is RAM-backed. */
	memset((void *)&registers, 0, sizeof(registers));
	dma_data = (struct spi_nxp_dma_data){
		.dma_rx.channel = 2,
		.dma_tx.channel = 1,
		.state = LPSPI_TRANSFER_STATE_TX_DONE,
	};
	test_data = (struct lpspi_data){
		.ctx = {
			.config = &peripheral_config,
			.asynchronous = true,
			.callback = transfer_complete,
		},
		.driver_data = &dma_data,
	};
	k_sem_init(&test_data.ctx.lock, 0, 1);
	test_config = (struct lpspi_config){
		.reg_base = {.addr = (mm_reg_t)&registers},
	};
	transfer_active = true;
	completion_count = 0;
	completion_status = INT_MIN;
	finish_count = 0;
	runtime_put_count = 0;
}

ZTEST(lpspi_dma_pm, test_peripheral_completion_waits_for_pcs_release)
{
	registers.SR = LPSPI_SR_MBF_MASK;

	lpspi_dma_callback(&dma_dev, (void *)&spi_dev, dma_data.dma_rx.channel, 0);

	zassert_true(test_data.pm.finishing);
	zassert_true(transfer_active);
	zassert_equal(completion_count, 0);
	zassert_equal(finish_count, 0);
	zassert_equal(runtime_put_count, 0);
	zassert_equal(registers.IER, LPSPI_IER_TCIE_MASK | LPSPI_IER_TDIE_MASK);

	registers.SR = 0;
	lpspi_isr(&spi_dev);

	zassert_false(test_data.pm.finishing);
	zassert_false(transfer_active);
	zassert_equal(completion_count, 1);
	zassert_equal(completion_status, 0);
	zassert_equal(finish_count, 1);
	zassert_equal(runtime_put_count, 1);
	zassert_equal(registers.IER, 0);
}

ZTEST_SUITE(lpspi_dma_pm, NULL, NULL, before, NULL, NULL);
