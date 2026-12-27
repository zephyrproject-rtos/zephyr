/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <fsl_device_registers.h>
#include <zephyr/devicetree/dma.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

#define IRQ_NODE DT_NODELABEL(lpspi_2)
#define TRANSFER_SIZE 64
#define LOOPBACK_CONFIG                                                                            \
	{.frequency = 250000, .operation = SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8)}

BUILD_ASSERT(!IS_ENABLED(CONFIG_PM_DEVICE));
BUILD_ASSERT(!DT_NODE_HAS_PROP(IRQ_NODE, dmas));
BUILD_ASSERT(TRANSFER_SIZE > DT_PROP(IRQ_NODE, tx_fifo_size));

static struct spi_dt_spec irq_spec = {
	.bus = DEVICE_DT_GET(IRQ_NODE),
	.config = LOOPBACK_CONFIG,
};

static RTIO_IODEV_DEFINE(irq_iodev, &spi_iodev_api, &irq_spec);

#ifdef CONFIG_SPI_NXP_LPSPI_RTIO_DMA
#define DMA_NODE DT_NODELABEL(lpspi_1)
#ifdef CONFIG_SPI_NXP_LPSPI_RTIO_DMA_THRESHOLD
#define DMA_THRESHOLD(node_id) CONFIG_SPI_NXP_LPSPI_RTIO_DMA_THRESHOLD
#else
#define DMA_THRESHOLD(node_id) DT_PROP(node_id, rx_fifo_size)
#endif

BUILD_ASSERT(TRANSFER_SIZE > DMA_THRESHOLD(IRQ_NODE));
BUILD_ASSERT(TRANSFER_SIZE > DMA_THRESHOLD(DMA_NODE));
BUILD_ASSERT(DT_DMAS_HAS_NAME(DMA_NODE, tx) && DT_DMAS_HAS_NAME(DMA_NODE, rx));

static struct spi_dt_spec dma_spec = {
	.bus = DEVICE_DT_GET(DMA_NODE),
	.config = LOOPBACK_CONFIG,
};

static RTIO_IODEV_DEFINE(dma_iodev, &spi_iodev_api, &dma_spec);
#endif

RTIO_DEFINE(test_rtio, 2, 2);

static uint8_t tx[TRANSFER_SIZE] __aligned(32);
static uint8_t rx[TRANSFER_SIZE] __aligned(32);

static void verify_loopback(struct rtio_iodev *iodev, const LPSPI_Type *base, bool expect_dma)
{
	const struct spi_dt_spec *spec = iodev->data;
	const uint32_t dma_mask = LPSPI_DER_TDDE_MASK | LPSPI_DER_RDDE_MASK;
	struct rtio_sqe *sqe = rtio_sqe_acquire(&test_rtio);
	struct rtio_cqe cqe;
	uint32_t ier;
	uint32_t der;
	unsigned int key;
	int ret;

	zassert_true(spi_is_ready_dt(spec));
	zassert_not_null(sqe);
	for (size_t i = 0; i < ARRAY_SIZE(tx); i++) {
		tx[i] = 0x19 + 0x3d * i;
		rx[i] = ~tx[i];
	}
	rtio_sqe_prep_transceive(sqe, iodev, RTIO_PRIO_NORM, tx, rx, sizeof(tx), NULL);

	/* Capture the selected backend before a completion ISR can change IER. */
	key = irq_lock();
	ret = rtio_submit(&test_rtio, 0);
	ier = base->IER;
	der = base->DER;
	irq_unlock(key);

	zassert_ok(ret);
	printk("%s: %zu words, IER=0x%08x, DER=0x%08x\n", spec->bus->name, sizeof(tx), ier, der);
	zassert_equal(der & dma_mask, expect_dma ? dma_mask : 0, "Unexpected DMA request state");
	if (expect_dma) {
		zassert_equal(ier, 0, "Unexpected LPSPI interrupt");
	} else {
		zassert_true(ier & LPSPI_IER_RDIE_MASK, "RX interrupt not enabled");
	}
	if (rtio_cqe_copy_out(&test_rtio, &cqe, 1, K_SECONDS(1)) != 1) {
		zassert_unreachable("Missing CQE");
		return;
	}
	zassert_ok(cqe.result, "Transfer failed");
	zassert_mem_equal(tx, rx, sizeof(tx), "Loopback data differs");
}

ZTEST(lpspi_rtio, test_irq_loopback)
{
	verify_loopback(&irq_iodev, (const LPSPI_Type *)DT_REG_ADDR(IRQ_NODE), false);
}

#ifdef CONFIG_SPI_NXP_LPSPI_RTIO_DMA
ZTEST(lpspi_rtio, test_dma_loopback)
{
	verify_loopback(&dma_iodev, (const LPSPI_Type *)DT_REG_ADDR(DMA_NODE), true);
}
#endif

ZTEST_SUITE(lpspi_rtio, NULL, NULL, NULL, NULL, NULL);
