/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/dt-bindings/wuc/wuc_nxp_powercon.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>

#include <fsl_clock.h>
#include <fsl_edma.h>
#include <fsl_lptmr.h>
#include <fsl_memcon.h>

#define TIMEOUT_TIMER  DT_CHOSEN(zephyr_system_timer_companion)
#define DMA_NODE       DT_NODELABEL(wake_edma3)
#define DMA_CHANNEL    0U
#define DMA_SLOT       7U /* Mux3 WAKE_LPTMR0 request */
#define REQUESTS       4U
#define REQUEST_MS     500U
#define REQUEST_BYTES  64U
#define TRANSFER_BYTES (REQUESTS * REQUEST_BYTES)
#define WAKE_SRAM      Z_GENERIC_SECTION(LINKER_DT_NODE_REGION_NAME(DT_NODELABEL(wake_sram)))
#define DMA_PATTERN    0xA5A50000U

static const struct pm_state_info deep_sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(deep_sleep));
static K_SEM_DEFINE(done, 0, 1);
static int dma_result = -EAGAIN;

static struct {
	uint32_t start;
	uint32_t elapsed;
	bool dma_pending;
	bool timeout_pending;
} wake;

static void dma_callback(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(channel);

	dma_result = status;
	k_sem_give(&done);
}

/*
 * Only start generating requests once the idle thread has selected Deep Sleep.
 * The independent VBAT timer is already running as the system timer companion.
 * Sample its raw counter to measure the interval without using kernel ticks.
 */
static void on_entry(enum pm_state state, uint8_t substate)
{
	if (state == deep_sleep.state && substate == deep_sleep.substate_id) {
		wake.start = LPTMR_GetCurrentTimerCount(VBAT__LPTMR);
		LPTMR_StartTimer(WAKE__LPTMR_0);
	}
}

/* Record the wake source before either interrupt handler clears its pending bit. */
static void on_exit(enum pm_state state, uint8_t substate)
{
	if (state == deep_sleep.state && substate == deep_sleep.substate_id) {
		wake.elapsed = LPTMR_GetCurrentTimerCount(VBAT__LPTMR) - wake.start;
		wake.dma_pending = k_irq_is_pending(DT_IRQN(DMA_NODE));
		wake.timeout_pending = k_irq_is_pending(DT_IRQN(TIMEOUT_TIMER));
		LPTMR_StopTimer(WAKE__LPTMR_0);
	}
}

static int run_transfer(const struct device *dma, struct dma_config *config)
{
	static struct pm_notifier notifier = {
		.report_substate = true,
		.substate_entry = on_entry,
		.substate_exit = on_exit,
	};
	const struct device *wuc = DEVICE_DT_GET(DT_NODELABEL(powercon_wuc));
	lptmr_config_t timer;
	int ret;

	if (!device_is_ready(dma) || !device_is_ready(wuc)) {
		return -ENODEV;
	}

	/*
	 * Keeping WAKE SRAM powered preserves its contents. The RAM controller
	 * also needs a clock for the DMA accesses while the CPU sleeps. Use
	 * the EVK's three handshake inputs, including CMC2 for WAKE eDMA.
	 */
	CLOCK_SetClockGateMode(kCLOCK_WAKE_ram_ctrl, kCLOCK_BusON_FuncON, GENMASK(2, 0), false);

	/* S1 B0 supplies the DMA descriptor RAM separately from WAKE SRAM. */
	MEMCON_SLICE_SetSleepBlockMode(SYSCON__MEMCON_S1, 0U, kMEMCON_PowerModeActive);

	/*
	 * Only the DMA request uses WAKE_LPTMR0. Leave its TIE bit clear and
	 * its IRQ masked at both the NVIC and CMC0. The separate VBAT LPTMR
	 * provides a fallback if the channel never raises an interrupt.
	 */
	irq_disable(DT_IRQN(DT_NODELABEL(wake_lptmr_0)));
	CLOCK_SetRootClockMux(kCLOCK_Root_WAKE_lptmr0_fclk, kCLOCK_LPTMR0_ClockRoot_LP1M_WAKE);
	LPTMR_GetDefaultConfig(&timer);
	LPTMR_Init(WAKE__LPTMR_0, &timer);
	LPTMR_SetTimerPeriod(WAKE__LPTMR_0, MSEC_TO_COUNT(REQUEST_MS, 1000000U));
	LPTMR_EnableTimerDMA(WAKE__LPTMR_0, true);

	ret = dma_config(dma, DMA_CHANNEL, config);
	if (ret != 0) {
		goto stop_timer;
	}

	/* The 1 MHz LPTMR clock is asynchronous to the WAKE eDMA bus. */
	EDMA_EnableAsyncRequest(WAKE__EDMA3, DMA_CHANNEL, true);
	ret = dma_start(dma, DMA_CHANNEL);
	if (ret != 0) {
		goto stop_dma;
	}

	/* CMC2 accepts each timer request. CMC0 accepts the major-loop IRQ. */
	ret = wuc_enable_wakeup_source(wuc, NXP_POWERCON_WUC_WAKE_DMA_LPTMR0);
	if (ret != 0) {
		goto stop_dma;
	}
	ret = wuc_enable_wakeup_source(wuc, NXP_POWERCON_WUC_IRQ_WAKE_EDMA3_CH0);
	if (ret != 0) {
		goto disable_request;
	}

	pm_notifier_register(&notifier);
	if (pm_state_force(0U, &deep_sleep)) {
		ret = k_sem_take(&done, K_SECONDS(5));
	} else {
		ret = -ENOTSUP;
	}
	if (pm_notifier_unregister(&notifier) != 0) {
		ret = -EIO;
	}
	if (wuc_disable_wakeup_source(wuc, NXP_POWERCON_WUC_IRQ_WAKE_EDMA3_CH0) != 0) {
		ret = -EIO;
	}
disable_request:
	if (wuc_disable_wakeup_source(wuc, NXP_POWERCON_WUC_WAKE_DMA_LPTMR0) != 0) {
		ret = -EIO;
	}
stop_dma:
	EDMA_EnableAsyncRequest(WAKE__EDMA3, DMA_CHANNEL, false);
	if (dma_stop(dma, DMA_CHANNEL) != 0) {
		ret = -EIO;
	}
stop_timer:
	LPTMR_EnableTimerDMA(WAKE__LPTMR_0, false);
	LPTMR_Deinit(WAKE__LPTMR_0);
	return ret;
}

int main(void)
{
	static uint32_t WAKE_SRAM src[TRANSFER_BYTES / sizeof(uint32_t)];
	static uint32_t WAKE_SRAM dst[ARRAY_SIZE(src)];
	struct dma_block_config block = {
		.source_address = (uintptr_t)src,
		.dest_address = (uintptr_t)dst,
		.block_size = sizeof(src),
	};
	struct dma_config config = {
		.dma_slot = DMA_SLOT,
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = sizeof(src[0]),
		.dest_data_size = sizeof(dst[0]),
		.source_burst_length = REQUEST_BYTES,
		.dest_burst_length = REQUEST_BYTES,
		.block_count = 1U,
		.head_block = &block,
		.dma_callback = dma_callback,
	};
	uint32_t elapsed_ms;
	int ret;

	/* Keep automatic idle in Wait. Force exactly one Deep Sleep attempt. */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	printk("Deep Sleep: WAKE_LPTMR0 -> WAKE_EDMA3 CH0 -> IRQ %u, %u x %u ms\n",
	       DT_IRQN(DMA_NODE), REQUESTS, REQUEST_MS);
	for (size_t i = 0U; i < ARRAY_SIZE(src); i++) {
		src[i] = DMA_PATTERN + i;
		dst[i] = 0U;
	}

	/* Let the console finish transmitting before the one-shot Deep Sleep request. */
	k_msleep(100);
	ret = run_transfer(DEVICE_DT_GET(DMA_NODE), &config);
	if (ret != 0 || dma_result != DMA_STATUS_COMPLETE) {
		printk("DMA transfer failed (wait %d, callback %d)\n", ret, dma_result);
		return 1;
	}

	elapsed_ms =
		(uint64_t)wake.elapsed * MSEC_PER_SEC / DT_PROP(TIMEOUT_TIMER, clock_frequency);
	printk("Elapsed %u ms, DMA pending %d, timeout pending %d\n", elapsed_ms, wake.dma_pending,
	       wake.timeout_pending);

	/* A transfer completed after a timeout or an early wake is not a DMA wakeup. */
	if (!wake.dma_pending || wake.timeout_pending ||
	    !IN_RANGE(elapsed_ms, REQUESTS * REQUEST_MS - 200U, REQUESTS * REQUEST_MS + 200U)) {
		printk("Unexpected wakeup\n");
		return 1;
	}

	/* Check the expected pattern so two cleared buffers cannot pass. */
	for (size_t i = 0U; i < ARRAY_SIZE(dst); i++) {
		if (dst[i] != DMA_PATTERN + i || src[i] != DMA_PATTERN + i) {
			printk("Data mismatch at word %zu\n", i);
			return 1;
		}
	}

	printk("DMA wakeup complete, %zu bytes verified\n", sizeof(dst));
	return 0;
}
