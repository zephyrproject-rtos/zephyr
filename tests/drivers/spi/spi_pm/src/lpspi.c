/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <soc.h>
#include <zephyr/irq.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#include "spi_pm.h"

static LPSPI_Type *const regs = (LPSPI_Type *)DT_REG_ADDR(DT_BUS(SPI_PM_TARGET));

static void check_deep_sleep_unlocked(void)
{
	/* The console UART also holds this lock while it finishes sending test output. */
	zassert_true(WAIT_FOR(!pm_policy_state_lock_is_active(PM_STATE_STANDBY, PM_ALL_SUBSTATES),
			      50000, k_busy_wait(10)),
		     "Deep Sleep stayed locked");
}

#ifdef CONFIG_PM_POLICY_CUSTOM
const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	return NULL;
}
#endif

ZTEST(spi_pm, test_lpspi_context_loss)
{
	const struct device *bus = spi_pm_target.bus;
	uint32_t timing;
	uint32_t cfgr1;

	spi_pm_check_transfer(&spi_pm_target);
	timing = regs->CCR;
	cfgr1 = regs->CFGR1;

	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	zassert_false(regs->CR & LPSPI_CR_MEN_MASK);
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_TURN_OFF));

	/* Simulate register loss independently of the SoC's power states. */
	regs->CR = LPSPI_CR_RST_MASK;
	regs->CR = 0;
	zassert_false(regs->CFGR1 & LPSPI_CFGR1_MASTER_MASK);

	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_TURN_ON));
	zassert_false(regs->CR & LPSPI_CR_MEN_MASK);
	zassert_equal(regs->CFGR1, cfgr1);
	zassert_equal(regs->CCR, timing);
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	zassert_true(regs->CR & LPSPI_CR_MEN_MASK);
	zassert_equal(regs->TCR & LPSPI_TCR_FRAMESZ_MASK, LPSPI_TCR_FRAMESZ(7));
	spi_pm_check_transfer(&spi_pm_target);
}

#ifdef CONFIG_SPI_NXP_LPSPI_CPU_RTIO
SPI_DT_IODEV_DEFINE(test_iodev, SPI_PM_TARGET, SPI_PM_OP);
RTIO_DEFINE(test_rtio, 2, 2);
#else
static K_SEM_DEFINE(done, 0, 1);
static int completion_status;

static void complete(const struct device *dev, int status, void *userdata)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(userdata);
	completion_status = status;
	k_sem_give(&done);
}
#endif

#if defined(CONFIG_SPI_NXP_LPSPI_CPU_RTIO) && defined(CONFIG_PM_DEVICE_RUNTIME)
#ifndef CONFIG_SPI_NXP_LPSPI_RTIO_DMA
ZTEST(spi_pm, test_lpspi_rtio_runtime_chain)
{
	const struct device *bus = spi_pm_target.bus;
	uint8_t tx[SPI_PM_LEN] = {SPI_PM_RDID};
	uint8_t rx[2][SPI_PM_LEN] = {0};
	struct rtio_cqe cqes[ARRAY_SIZE(rx)];
	struct rtio_sqe *first = rtio_sqe_acquire(&test_rtio);
	struct rtio_sqe *second = rtio_sqe_acquire(&test_rtio);
	int count;

	zassert_not_null(first);
	zassert_not_null(second);
	rtio_sqe_prep_transceive(first, &test_iodev, RTIO_PRIO_NORM, tx, rx[0], sizeof(tx), NULL);
	rtio_sqe_prep_transceive(second, &test_iodev, RTIO_PRIO_NORM, tx, rx[1], sizeof(tx), NULL);
	first->flags |= RTIO_SQE_CHAINED;

	zassert_ok(pm_device_runtime_enable(bus));
	zassert_ok(rtio_submit(&test_rtio, 0));
	count = rtio_cqe_copy_out(&test_rtio, cqes, ARRAY_SIZE(cqes), K_SECONDS(1));
	zassert_equal(count, ARRAY_SIZE(cqes), "Got %d chained completions", count);
	for (size_t i = 0; i < ARRAY_SIZE(cqes); i++) {
		zassert_ok(cqes[i].result);
		spi_pm_check_reply(rx[i]);
	}
	zassert_equal(pm_device_runtime_usage(bus), 0);
	zassert_ok(pm_device_runtime_disable(bus));
}
#else
ZTEST(spi_pm, test_lpspi_rtio_runtime_dma)
{
	const struct device *bus = spi_pm_target.bus;
	const uint32_t dma_mask = LPSPI_DER_TDDE_MASK | LPSPI_DER_RDDE_MASK;
	uint8_t tx[SPI_PM_LEN] = {SPI_PM_RDID};
	uint8_t rx[SPI_PM_LEN] = {0};
	struct rtio_sqe *sqe = rtio_sqe_acquire(&test_rtio);
	struct rtio_cqe cqe = {0};
	unsigned int key;
	uint32_t der;
	int ret;
	int usage;

	zassert_not_null(sqe);
	rtio_sqe_prep_transceive(sqe, &test_iodev, RTIO_PRIO_NORM, tx, rx, sizeof(tx), NULL);
	zassert_ok(pm_device_runtime_enable(bus));

	/* Capture the active DMA requests and PM reference before the completion IRQ. */
	key = irq_lock();
	ret = rtio_submit(&test_rtio, 0);
	der = regs->DER;
	usage = pm_device_runtime_usage(bus);
	irq_unlock(key);

	zassert_ok(ret);
	zassert_equal(der & dma_mask, dma_mask, "Native RTIO DMA requests not enabled");
	zassert_equal(usage, 1);
	zassert_equal(rtio_cqe_copy_out(&test_rtio, &cqe, 1, K_SECONDS(1)), 1);
	zassert_ok(cqe.result);
	spi_pm_check_reply(rx);
	zassert_equal(pm_device_runtime_usage(bus), 0);
	zassert_ok(pm_device_runtime_disable(bus));
}
#endif
#endif

ZTEST(spi_pm, test_lpspi_active_transfer)
{
	const struct device *bus = spi_pm_target.bus;
	uint8_t tx[SPI_PM_LEN] = {SPI_PM_RDID};
	uint8_t rx[SPI_PM_LEN] = {0};
	int ret;
	int suspend_ret;
	bool busy;
	bool sleep_locked;

#ifdef CONFIG_SPI_NXP_LPSPI_CPU_RTIO
	struct rtio_sqe *sqe = rtio_sqe_acquire(&test_rtio);

	zassert_not_null(sqe);
	rtio_sqe_prep_transceive(sqe, &test_iodev, RTIO_PRIO_NORM, tx, rx, sizeof(tx), NULL);
#else
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
#endif

	check_deep_sleep_unlocked();
	unsigned int key = irq_lock();

#ifdef CONFIG_SPI_NXP_LPSPI_CPU_RTIO
	ret = rtio_submit(&test_rtio, 0);
#else
	ret = spi_transceive_cb(bus, &spi_pm_target.config, &tx_set, &rx_set, complete, NULL);
#endif
	busy = pm_device_is_busy(bus);
	sleep_locked = pm_policy_state_lock_is_active(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	suspend_ret = pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND);
	irq_unlock(key);

	zassert_ok(ret);
#ifdef CONFIG_SPI_NXP_LPSPI_CPU_RTIO
	struct rtio_cqe cqe = {0};

	zassert_equal(rtio_cqe_copy_out(&test_rtio, &cqe, 1, K_SECONDS(1)), 1);
	zassert_ok(cqe.result);
#else
	zassert_ok(k_sem_take(&done, K_SECONDS(1)));
	zassert_ok(completion_status);
#endif
	zassert_true(busy);
	zassert_equal(suspend_ret, -EBUSY);
	if (IS_ENABLED(CONFIG_PM)) {
		zassert_true(sleep_locked);
		check_deep_sleep_unlocked();
	}
	spi_pm_check_reply(rx);
	zassert_false(pm_device_is_busy(bus));
	zassert_false(regs->SR & LPSPI_SR_MBF_MASK);
	zassert_equal(regs->FSR & LPSPI_FSR_TXCOUNT_MASK, 0);
}

#define GPIO_CS_NODE DT_ALIAS(spi_pm_gpio_cs)

ZTEST(spi_pm, test_lpspi_hold_on_cs)
{
	static struct spi_dt_spec held;
	const struct device *bus = spi_pm_target.bus;
	int suspend_ret;
	bool busy;

	held = spi_pm_target;
	held.config.operation |= SPI_HOLD_ON_CS;
#if DT_NODE_HAS_STATUS_OKAY(GPIO_CS_NODE)
	GPIO_Type *const gpio = (GPIO_Type *)DT_REG_ADDR(DT_GPIO_CTLR_BY_IDX(GPIO_CS_NODE,
									  cs_gpios, 0));

	held.config.cs = (struct spi_cs_control){
		.gpio = GPIO_DT_SPEC_GET_BY_IDX(GPIO_CS_NODE, cs_gpios, 0),
		.cs_is_gpio = true,
	};
#elif defined(CONFIG_SPI_NXP_LPSPI_CPU_RTIO)
	ztest_test_skip();
#endif
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_ok(pm_device_runtime_enable(bus));
	}
	spi_pm_check_transfer(&held);
	busy = pm_device_is_busy(bus);
#if DT_NODE_HAS_STATUS_OKAY(GPIO_CS_NODE)
	bool gpio_before = (gpio->PDOR & BIT(held.config.cs.gpio.pin)) != 0;
#endif
	struct spi_dt_spec other = held;

	zexpect_equal(spi_release_dt(&other), -EPERM);
	zexpect_true(pm_device_is_busy(bus));
#if DT_NODE_HAS_STATUS_OKAY(GPIO_CS_NODE)
	zexpect_equal((gpio->PDOR & BIT(held.config.cs.gpio.pin)) != 0, gpio_before);
#endif
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zexpect_equal(pm_device_runtime_usage(bus), 1);
	}
	suspend_ret = pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND);
	zassert_ok(spi_release_dt(&held));
#if DT_NODE_HAS_STATUS_OKAY(GPIO_CS_NODE)
	zassert_true(gpio_before);
	zassert_false(gpio->PDOR & BIT(held.config.cs.gpio.pin));
#endif
	zassert_true(busy);
	zassert_equal(suspend_ret, -EBUSY);
	zassert_false(pm_device_is_busy(bus));
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_usage(bus), 0);
		zassert_ok(pm_device_runtime_disable(bus));
	}
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	spi_pm_check_transfer(&spi_pm_target);
}

ZTEST(spi_pm, test_lpspi_invalid_transfer_releases_pm)
{
	struct spi_dt_spec invalid = spi_pm_target;
	const struct device *bus = spi_pm_target.bus;
	uint8_t command = SPI_PM_RDID;
	const struct spi_buf tx_buf = {.buf = &command, .len = sizeof(command)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};

	invalid.config.operation = SPI_WORD_SET(IS_ENABLED(CONFIG_SPI_NXP_LPSPI_CPU_RTIO) ? 16 : 1);
	zassert_equal(spi_write_dt(&invalid, &tx_set), -EINVAL);
	zassert_false(pm_device_is_busy(bus));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	spi_pm_check_transfer(&spi_pm_target);
}

#if defined(CONFIG_SPI_NXP_LPSPI_CPU) && !defined(CONFIG_SPI_NXP_LPSPI_DMA)
ZTEST(spi_pm, test_lpspi_timeout_releases_pm)
{
	const struct device *bus = spi_pm_target.bus;
	const unsigned int irq = DT_IRQN(DT_BUS(SPI_PM_TARGET));
	uint8_t command = SPI_PM_RDID;
	const struct spi_buf tx_buf = {.buf = &command, .len = sizeof(command)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	int ret;

	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_ok(pm_device_runtime_enable(bus));
	}
	irq_disable(irq);
	ret = spi_write_dt(&spi_pm_target, &tx_set);
	irq_enable(irq);

	zassert_equal(ret, -ETIMEDOUT);
	zassert_false(pm_device_is_busy(bus));
	check_deep_sleep_unlocked();
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_usage(bus), 0);
		zassert_ok(pm_device_runtime_disable(bus));
	}
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	spi_pm_check_transfer(&spi_pm_target);
}
#endif

#if defined(CONFIG_SPI_NXP_LPSPI_RTIO_DMA) && DT_NODE_HAS_STATUS_OKAY(GPIO_CS_NODE)
ZTEST(spi_pm, test_lpspi_non_dma_instance)
{
	const struct device *bus = DEVICE_DT_GET(GPIO_CS_NODE);
	LPSPI_Type *const base = (LPSPI_Type *)DT_REG_ADDR(GPIO_CS_NODE);
	const struct spi_config cfg = {.frequency = 1000000, .operation = SPI_WORD_SET(8)};
	uint8_t data[SPI_PM_LEN] = {0};
	const struct spi_buf tx_buf = {.buf = data, .len = sizeof(data)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};

	zassert_true(device_is_ready(bus));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_TURN_OFF));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_TURN_ON));
	zassert_ok(pm_device_action_run(bus, PM_DEVICE_ACTION_RESUME));
	zassert_false(base->CR & LPSPI_CR_MEN_MASK);
	zassert_ok(spi_write(bus, &cfg, &tx_set));
	zassert_false(pm_device_is_busy(bus));
}
#endif
