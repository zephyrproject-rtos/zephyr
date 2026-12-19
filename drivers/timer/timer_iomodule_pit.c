/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Xilinx IOModule Programmable Interval Timer (PIT) - Child Driver
 *
 * This driver implements a periodic (tick based) system timer using one of the
 * PIT peripherals within the IOModule MFD. The IOModule has up to 4 PITs, each
 * with:
 *   - Preload Register: Initial/reload value for the counter
 *   - Counter Register: Current counter value (down-counter)
 *   - Control Register: Enable, auto-reload
 *
 * PIT Register offsets (from IOModule base, n = 0..3):
 *   PIT_PRELOAD(n): 0x40 + n*0x10
 *   PIT_COUNTER(n): 0x44 + n*0x10
 *   PIT_CONTROL(n): 0x48 + n*0x10
 *
 * PIT interrupt bits in IOModule IER:
 *   Bit 3: PIT 0  |  Bit 4: PIT 1  |  Bit 5: PIT 2  |  Bit 6: PIT 3
 *
 * The PIT selected by the zephyr,system-timer chosen property is used
 * as the system clock. Other enabled PIT instances are left untouched.
 *
 * Tickless operation is not supported.
 */

#define DT_DRV_COMPAT xlnx_iomodule_pit

#include <inttypes.h>
#include <zephyr/drivers/mfd/xlnx_iomodule.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#define TIMER_NODE DT_CHOSEN(zephyr_system_timer)

LOG_MODULE_REGISTER(xlnx_iomodule_pit, CONFIG_XLNX_IOMODULE_PIT_LOG_LEVEL);

/* PIT Control Register bits */
#define IOMODULE_PIT_CTRL_ENABLE      BIT(0) /* Enable the PIT counter */
#define IOMODULE_PIT_CTRL_AUTO_RELOAD BIT(1) /* Auto-reload preload value on expiry */

/* PIT IRQ bit in IOModule IER/ISR/IAR: Bit (3 + timer_id) */
#define IOMODULE_PIT_IRQ_BIT(timer_id) BIT(IOMODULE_IRQ_BIT_PIT(timer_id))

/* Highest PIT timer id supported by the IOModule */
#define IOMODULE_PIT_MAX_TIMER_ID 3

/*
 * In continuous mode the period between two PIT interrupts is the preload
 * value + 2 count events (IOModule PIT specification).
 */
#define IOMODULE_PIT_PERIOD_OVERHEAD 2

BUILD_ASSERT(DT_HAS_CHOSEN(zephyr_system_timer),
	     "zephyr,system-timer must be chosen and point to an xlnx,iomodule-pit node");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(TIMER_NODE, xlnx_iomodule_pit),
	     "zephyr,system-timer must point to an xlnx,iomodule-pit node");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(TIMER_NODE),
	     "The chosen system PIT must be enabled");

/*
 * The PIT chosen as zephyr,system-timer is the system clock. It must be
 * readable, 32 bits wide, not cascaded and clocked at the rate the kernel
 * expects.
 */
BUILD_ASSERT(DT_PROP(TIMER_NODE, xlnx_clock_freq) == CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC,
	     "CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC must match xlnx,clock-freq of the system PIT");
BUILD_ASSERT((DT_PROP(TIMER_NODE, xlnx_clock_freq) % CONFIG_SYS_CLOCK_TICKS_PER_SEC) == 0,
	     "xlnx,clock-freq must be a multiple of CONFIG_SYS_CLOCK_TICKS_PER_SEC");
BUILD_ASSERT(DT_PROP(TIMER_NODE, xlnx_pit_readable),
	     "The system PIT must have xlnx,pit-readable set");
BUILD_ASSERT(DT_PROP(TIMER_NODE, xlnx_pit_size) == 32,
	     "The system PIT must be 32 bits wide");
BUILD_ASSERT(DT_PROP(TIMER_NODE, xlnx_pit_prescaler) == 0,
	     "Cascaded (prescaled) PIT is not supported as system timer");
BUILD_ASSERT((DT_PROP(TIMER_NODE, xlnx_clock_freq) / CONFIG_SYS_CLOCK_TICKS_PER_SEC) >
	     IOMODULE_PIT_PERIOD_OVERHEAD,
	     "Tick period must be longer than the PIT reload overhead");

struct iomodule_pit_config {
	const struct device *parent;
	uint32_t timer_id;
	uint32_t clock_freq;
};

struct iomodule_pit_data {
	mm_reg_t base;
	uint32_t cycles_per_tick;
	uint32_t preload;
	uint32_t last_cycles;  /* cycles of all completed periods (wraps naturally) */
	uint32_t last_pos;     /* position in the period at the previous sample */
	uint32_t unannounced;  /* lapses counted but not yet announced to the kernel */
	bool lap_counted;      /* the lap behind the latched status bit is already counted */
};

/* The system timer instance, selected by zephyr,system-timer in /chosen */
static const struct device *const sys_timer_dev = DEVICE_DT_GET(TIMER_NODE);

static inline uint32_t iomodule_pit_read_reg(const struct iomodule_pit_data *data,
					     uint32_t offset)
{
	return sys_read32(data->base + offset);
}

static inline void iomodule_pit_write_reg(const struct iomodule_pit_data *data, uint32_t offset,
					  uint32_t value)
{
	sys_write32(value, data->base + offset);
}

static inline void iomodule_pit_set_preload(const struct device *dev, uint32_t value)
{
	const struct iomodule_pit_config *config = dev->config;
	const struct iomodule_pit_data *data = dev->data;

	iomodule_pit_write_reg(data, IOMODULE_REG_PIT_PRELOAD(config->timer_id), value);
}

static inline void iomodule_pit_set_control(const struct device *dev, uint32_t flags)
{
	const struct iomodule_pit_config *config = dev->config;
	const struct iomodule_pit_data *data = dev->data;

	iomodule_pit_write_reg(data, IOMODULE_REG_PIT_CONTROL(config->timer_id), flags);
}

/**
 * @brief Count one completed period
 *
 * @param data PIT runtime state
 */
static inline void iomodule_pit_count_lap(struct iomodule_pit_data *data)
{
	data->last_cycles += data->cycles_per_tick;
	data->unannounced++;
}

/**
 * @brief Sample the PIT counter and return the total cycle count
 *
 * The PIT is a down-counter that reloads from the preload value, so one
 * sample cannot show how many laps passed. Two things are used together:
 *
 * - The position in the current period (preload - counter). It only grows
 *   between laps, so a position lower than at the previous sample means the
 *   counter has reloaded.
 * - The lap status bit in the IOModule ISR register. It is set by each lap
 *   and stays set until the interrupt is acknowledged, so it shows a lap
 *   that no sample has counted yet.
 *
 * lap_counted records that the lap behind the latched bit is already
 * counted, so a lap is never counted twice. The ISR clears it when it
 * acknowledges the interrupt.
 *
 * The status bit and the counter are read as one pair, retried if the bit
 * changes between the reads, so the two readings belong to the same moment.
 *
 * Call with the system clock lock held. Sampling at least once per
 * period is required to reliably observe each PIT reload.
 *
 * Known limitation: multiple PIT expirations occurring without
 * intermediate counter samples cannot be recovered. The hardware
 * provides only a single latched interrupt status bit. As a result,
 * kernel time may fall behind after prolonged interrupt-disabled
 * intervals.
 *
 * @return Cycles of all completed periods plus the position in the current one
 */
static uint32_t iomodule_pit_sample(const struct device *dev)
{
	const struct iomodule_pit_config *config = dev->config;
	struct iomodule_pit_data *data = dev->data;
	uint32_t irq_bit = IOMODULE_PIT_IRQ_BIT(config->timer_id);
	uint32_t latched;
	uint32_t again;
	uint32_t counter;
	uint32_t pos;

	/* Read the lap status and the counter as one pair; retry if a lap lands in between */
	do {
		latched = iomodule_pit_read_reg(data, IOMODULE_REG_ISR) & irq_bit;
		counter = iomodule_pit_read_reg(data, IOMODULE_REG_PIT_COUNTER(config->timer_id));
		again = iomodule_pit_read_reg(data, IOMODULE_REG_ISR) & irq_bit;
	} while (latched != again);

	pos = data->preload - counter;

	if (pos < data->last_pos) {
		/* The counter reloaded since the previous sample */
		iomodule_pit_count_lap(data);
		if (latched != 0U) {
			data->lap_counted = true;
		}
	} else if ((latched != 0U) && !data->lap_counted) {
		/* A lap is latched but the position did not wrap: count it once */
		iomodule_pit_count_lap(data);
		data->lap_counted = true;
	}

	data->last_pos = pos;

	return data->last_cycles + pos;
}

/**
 * @brief PIT interrupt handler called by MFD parent
 *
 * The MFD parent's ISR dispatches here when PIT interrupt bits
 * (bits 3-6) are pending in the IOModule IPR. Only the system timer
 * instance registers this handler.
 */
static void iomodule_pit_isr(const struct device *dev)
{
	const struct iomodule_pit_config *config = dev->config;
	struct iomodule_pit_data *data = dev->data;
	sys_clock_ticks_t ticks;
	k_spinlock_key_t key;

	key = sys_clock_lock();

	/*
	 * Sample before acknowledging. The sample needs the lap status bit,
	 * which the acknowledge clears. A lapse after the acknowledge leaves
	 * the interrupt pending, so the ISR runs again.
	 */
	(void)iomodule_pit_sample(dev);

	iomodule_pit_write_reg(data, IOMODULE_REG_IAR, IOMODULE_PIT_IRQ_BIT(config->timer_id));
	data->lap_counted = false;

	/*
	 * Announce all periods observed since the previous announcement.
	 * Multiple unobserved PIT expirations cannot be recovered because
	 * the hardware provides only a single latched interrupt status bit.
	 */
	ticks = data->unannounced;
	data->unannounced = 0;

	sys_clock_announce_locked(ticks, key);
}

/**
 * @brief Ticks that have elapsed but have not yet been announced to the kernel
 *
 * The kernel computes uptime as the announced ticks plus this value. Counting
 * lapses here lets uptime advance while the system clock lock is held. Each lapse is
 * counted in exactly one place: here or in the ISR, which announces and clears
 * the count.
 */
sys_clock_ticks_t sys_clock_elapsed(void)
{
	const struct iomodule_pit_data *data = sys_timer_dev->data;

	if (!device_is_ready(sys_timer_dev)) {
		return 0;
	}

	/* The kernel calls this with the system clock lock already held */
	__ASSERT_NO_MSG(sys_clock_is_locked());

	(void)iomodule_pit_sample(sys_timer_dev);

	return data->unannounced;
}

uint32_t sys_clock_cycle_get_32(void)
{
	k_spinlock_key_t key;
	uint32_t cycles;

	/* The PIT registers must not be accessed before the driver has initialized them */
	if (!device_is_ready(sys_timer_dev)) {
		return 0;
	}

	/*
	 * Take the system clock lock, the same lock the timer ISR holds, so the
	 * sample state (last_pos, last_cycles, lap_counted, unannounced) is
	 * never updated concurrently. The hardware counter continues running
	 * while the lock is held. Observed counter reloads are included in the
	 * accumulated cycle count. Multiple unobserved reloads cannot be
	 * recovered.
	 */
	key = sys_clock_lock();
	cycles = iomodule_pit_sample(sys_timer_dev);
	sys_clock_unlock(key);

	return cycles;
}

static int iomodule_pit_init(const struct device *dev)
{
	const struct iomodule_pit_config *config = dev->config;
	struct iomodule_pit_data *data = dev->data;

	/* Only the system timer instance is started, other PITs are left untouched */
	if (dev != sys_timer_dev) {
		return 0;
	}

	if (!device_is_ready(config->parent)) {
		LOG_ERR("IOModule MFD parent not ready");
		return -ENODEV;
	}

	/* Get shared base address from MFD parent */
	data->base = xlnx_iomodule_get_base_addr(config->parent);
	data->cycles_per_tick = config->clock_freq / CONFIG_SYS_CLOCK_TICKS_PER_SEC;
	data->preload = data->cycles_per_tick - IOMODULE_PIT_PERIOD_OVERHEAD;
	data->last_cycles = 0;
	data->last_pos = 0;
	data->unannounced = 0;
	data->lap_counted = false;

	LOG_DBG("IOModule PIT%" PRIu32 " at base 0x%" PRIxPTR ", clock %" PRIu32
		" Hz, cycles/tick %" PRIu32,
		config->timer_id, (uintptr_t)data->base, config->clock_freq,
		data->cycles_per_tick);

	/* Disable the PIT */
	iomodule_pit_set_control(dev, 0);

	/*
	 * Set preload so the full period (preload + IOMODULE_PIT_PERIOD_OVERHEAD)
	 * equals the desired tick period, cycles_per_tick.
	 */
	iomodule_pit_set_preload(dev, data->preload);

	/* Register per-PIT ISR with MFD parent */
	xlnx_iomodule_set_pit_irq_handler(config->parent, dev, config->timer_id,
					  iomodule_pit_isr);

	/*
	 * Enable PIT interrupt in IOModule IER via MFD parent API.
	 * IER is write-only, so we must use the shadow register.
	 */
	xlnx_iomodule_irq_enable(config->parent, IOMODULE_PIT_IRQ_BIT(config->timer_id));

	/* Enable the PIT: enable + auto-reload */
	iomodule_pit_set_control(dev, IOMODULE_PIT_CTRL_ENABLE | IOMODULE_PIT_CTRL_AUTO_RELOAD);

	LOG_INF("IOModule PIT%" PRIu32 " registered as system timer", config->timer_id);

	return 0;
}

#define IOMODULE_PIT_INIT(n)                                                                       \
	BUILD_ASSERT(DT_INST_PROP(n, xlnx_pit_timer_id) <= IOMODULE_PIT_MAX_TIMER_ID,              \
		     "xlnx,pit-timer-id must be in the range 0..3");                               \
                                                                                                   \
	static struct iomodule_pit_data iomodule_pit_data_##n;                                     \
                                                                                                   \
	static const struct iomodule_pit_config iomodule_pit_config_##n = {                        \
		.parent = DEVICE_DT_GET(DT_INST_PARENT(n)),                                        \
		.timer_id = DT_INST_PROP(n, xlnx_pit_timer_id),                                    \
		.clock_freq = DT_INST_PROP(n, xlnx_clock_freq),                                    \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, iomodule_pit_init, NULL, &iomodule_pit_data_##n,                  \
			      &iomodule_pit_config_##n, PRE_KERNEL_2,                              \
			      CONFIG_SYSTEM_CLOCK_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(IOMODULE_PIT_INIT)
