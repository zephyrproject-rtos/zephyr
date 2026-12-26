/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_bio

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/misc/bao1x_bio/bao1x_bio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Enable in bits 3:0, and restart and clock divider restart, which clear themselves, above */
#define BIO_CTRL                 0x00
#define BIO_CTRL_EN_MASK         GENMASK(3, 0)
#define BIO_CTRL_RESTART_SHIFT   4
#define BIO_CTRL_CLKDIV_RS_SHIFT 8

/* Number of words in each FIFO, four bits per FIFO */
#define BIO_FLEVEL            0x0c
#define BIO_FLEVEL_OF(val, n) (((val) >> (4U * (n))) & 0xfU)

/* A write puts a word into FIFO n */
#define BIO_TXF(n) (0x10 + 4U * (n))

/* A read takes a word from FIFO n */
#define BIO_RXF(n) (0x20 + 4U * (n))

/* Level that FIFO event n compares with, four bits per event */
#define BIO_ELEVEL          0x30
#define BIO_ELEVEL_SHIFT(n) (4U * (n))
#define BIO_ELEVEL_MASK(n)  (0xfU << BIO_ELEVEL_SHIFT(n))

/* Comparisons that set FIFO event n: less than from bit 0, equal from 8, greater from 16 */
#define BIO_ETYPE         0x34
#define BIO_ETYPE_LT(n)   BIT(n)
#define BIO_ETYPE_EQ(n)   BIT(8U + (n))
#define BIO_ETYPE_GT(n)   BIT(16U + (n))
#define BIO_ETYPE_MASK(n) (BIO_ETYPE_LT(n) | BIO_ETYPE_EQ(n) | BIO_ETYPE_GT(n))

/* A write of ones sets or clears events, a read gives all of them */
#define BIO_EVENT_SET    0x38
#define BIO_EVENT_CLR    0x3c
#define BIO_EVENT_STATUS 0x40

/* Whether the quanta of core n come from a pin, from bit n, and that pin, from bit 4 + 5n */
#define BIO_EXTCLOCK              0x44
#define BIO_EXTCLOCK_USE(n)       BIT(n)
#define BIO_EXTCLOCK_PIN_SHIFT(n) (4U + 5U * (n))
#define BIO_EXTCLOCK_PIN_MASK(n)  (0x1fU << BIO_EXTCLOCK_PIN_SHIFT(n))

/* Divider of the quantum of core n: integer part in bits 31:16, fraction in bits 15:8 */
#define BIO_QDIV(n)       (0x50 + 4U * (n))
#define BIO_QDIV_SHIFT    8
#define BIO_QDIV_ONE      256U
#define BIO_QDIV_MAX      0xffffffU

/* The events that raise interrupt n, and the interrupts that are pulses, which are not used */
#define BIO_IRQMASK(n) (0x70 + 4U * (n))
#define BIO_IRQ_EDGE   0x80

/* Where accesses to memory and to peripherals outside of the windows go */
#define BIO_MEM_GUTTER  0xa0
#define BIO_PERI_GUTTER 0xa4

/* First page and number of pages of window n. They cannot be read back. */
#define BIO_FILTER_BASE(n)   (0xe0 + 8U * (n))
#define BIO_FILTER_BOUNDS(n) (0xe4 + 8U * (n))

#define BIO_CORES_MASK BIT_MASK(BAO1X_BIO_NUM_CORES)

struct bao1x_bio_config {
	DEVICE_MMIO_NAMED_ROM(ctrl);
	DEVICE_MMIO_NAMED_ROM(ram);
	uint32_t clock_frequency;
	void (*irq_config)(void);
	unsigned int irqs[BAO1X_BIO_NUM_IRQS];
	/* The pads that the BIO drives, if any */
	const struct pinctrl_dev_config *pcfg;
};

/* What the handler of one interrupt gets to know which one it is */
struct bao1x_bio_irq {
	const struct device *dev;
	uint8_t irq;
};

struct bao1x_bio_data {
	DEVICE_MMIO_NAMED_RAM(ctrl);
	DEVICE_MMIO_NAMED_RAM(ram);
	struct k_spinlock lock;
	bao1x_bio_irq_handler_t handler[BAO1X_BIO_NUM_IRQS];
	void *user_data[BAO1X_BIO_NUM_IRQS];
};

#define DEV_CFG(dev)  ((const struct bao1x_bio_config *)(dev)->config)
#define DEV_DATA(dev) ((struct bao1x_bio_data *)(dev)->data)

static mm_reg_t bio_ram(const struct device *dev, uint8_t core)
{
	return DEVICE_MMIO_NAMED_GET(dev, ram) + core * BAO1X_BIO_RAM_SIZE;
}

static bool bio_cores_valid(uint8_t cores)
{
	return (cores != 0U) && ((cores & ~BIO_CORES_MASK) == 0U);
}

int bao1x_bio_stop(const struct device *dev, uint8_t cores)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t ctrl = DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_CTRL;
	k_spinlock_key_t key;

	if (!bio_cores_valid(cores)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	sys_write32(sys_read32(ctrl) & BIO_CTRL_EN_MASK & ~cores, ctrl);
	k_spin_unlock(&data->lock, key);

	return 0;
}

int bao1x_bio_start(const struct device *dev, uint8_t cores)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t ctrl = DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_CTRL;
	k_spinlock_key_t key;
	uint32_t val;

	if (!bio_cores_valid(cores)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	val = (sys_read32(ctrl) & BIO_CTRL_EN_MASK) | cores;
	val |= ((uint32_t)cores << BIO_CTRL_RESTART_SHIFT) |
	       ((uint32_t)cores << BIO_CTRL_CLKDIV_RS_SHIFT);
	sys_write32(val, ctrl);
	k_spin_unlock(&data->lock, key);

	return 0;
}

int bao1x_bio_load(const struct device *dev, uint8_t core, const void *image, size_t len)
{
	mm_reg_t ram;
	int ret;

	if ((core >= BAO1X_BIO_NUM_CORES) || (len > BAO1X_BIO_RAM_SIZE)) {
		return -EINVAL;
	}

	ret = bao1x_bio_stop(dev, BIT(core));
	if (ret != 0) {
		return ret;
	}

	ram = bio_ram(dev, core);

	/* The RAM takes whole words only */
	for (size_t off = 0; off < BAO1X_BIO_RAM_SIZE; off += sizeof(uint32_t)) {
		uint32_t word = 0;

		if (off < len) {
			memcpy(&word, (const uint8_t *)image + off,
			       min(len - off, sizeof(word)));
		}

		sys_write32(word, ram + off);
	}

	return 0;
}

int bao1x_bio_read(const struct device *dev, uint8_t core, size_t offset, void *buf, size_t len)
{
	mm_reg_t ram;
	uint8_t *out = buf;

	if ((core >= BAO1X_BIO_NUM_CORES) || (offset > BAO1X_BIO_RAM_SIZE) ||
	    (len > BAO1X_BIO_RAM_SIZE - offset)) {
		return -EINVAL;
	}

	/* The RAM of a core that runs is on the bus of that core only */
	if ((sys_read32(DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_CTRL) & BIT(core)) != 0U) {
		return -EBUSY;
	}

	ram = bio_ram(dev, core);

	while (len > 0) {
		uint32_t word = sys_read32(ram + ROUND_DOWN(offset, sizeof(word)));
		size_t skip = offset % sizeof(word);
		size_t n = min(len, sizeof(word) - skip);

		memcpy(out, (const uint8_t *)&word + skip, n);
		out += n;
		offset += n;
		len -= n;
	}

	return 0;
}

int bao1x_bio_fifo_put(const struct device *dev, uint8_t fifo, uint32_t val)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;
	int ret = 0;

	if (fifo >= BAO1X_BIO_NUM_FIFOS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if (BIO_FLEVEL_OF(sys_read32(base + BIO_FLEVEL), fifo) >= BAO1X_BIO_FIFO_DEPTH) {
		ret = -EAGAIN;
	} else {
		sys_write32(val, base + BIO_TXF(fifo));
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

int bao1x_bio_fifo_get(const struct device *dev, uint8_t fifo, uint32_t *val)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;
	int ret = 0;

	if (fifo >= BAO1X_BIO_NUM_FIFOS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if (BIO_FLEVEL_OF(sys_read32(base + BIO_FLEVEL), fifo) == 0U) {
		ret = -EAGAIN;
	} else {
		*val = sys_read32(base + BIO_RXF(fifo));
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

int bao1x_bio_event_set(const struct device *dev, uint32_t events)
{
	if ((events & ~BAO1X_BIO_EVENTS_MASK) != 0U) {
		return -EINVAL;
	}

	sys_write32(events, DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_EVENT_SET);

	return 0;
}

int bao1x_bio_event_clear(const struct device *dev, uint32_t events)
{
	if ((events & ~BAO1X_BIO_EVENTS_MASK) != 0U) {
		return -EINVAL;
	}

	sys_write32(events, DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_EVENT_CLR);

	return 0;
}

uint32_t bao1x_bio_event_get(const struct device *dev)
{
	return sys_read32(DEVICE_MMIO_NAMED_GET(dev, ctrl) + BIO_EVENT_STATUS);
}

int bao1x_bio_fifo_event_set(const struct device *dev, uint8_t event, uint8_t when,
			     uint8_t level)
{
	const uint8_t when_mask =
		BAO1X_BIO_FIFO_EVENT_LT | BAO1X_BIO_FIFO_EVENT_EQ | BAO1X_BIO_FIFO_EVENT_GT;
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;
	uint32_t etype;

	if ((event >= BAO1X_BIO_NUM_FIFO_EVENTS) || ((when & ~when_mask) != 0U) ||
	    (level > BAO1X_BIO_FIFO_DEPTH)) {
		return -EINVAL;
	}

	/* Keep the event from following the old comparisons with the new level */
	key = k_spin_lock(&data->lock);
	etype = sys_read32(base + BIO_ETYPE) & ~BIO_ETYPE_MASK(event);
	sys_write32(etype, base + BIO_ETYPE);
	sys_write32((sys_read32(base + BIO_ELEVEL) & ~BIO_ELEVEL_MASK(event)) |
			    ((uint32_t)level << BIO_ELEVEL_SHIFT(event)),
		    base + BIO_ELEVEL);

	if ((when & BAO1X_BIO_FIFO_EVENT_LT) != 0U) {
		etype |= BIO_ETYPE_LT(event);
	}
	if ((when & BAO1X_BIO_FIFO_EVENT_EQ) != 0U) {
		etype |= BIO_ETYPE_EQ(event);
	}
	if ((when & BAO1X_BIO_FIFO_EVENT_GT) != 0U) {
		etype |= BIO_ETYPE_GT(event);
	}
	sys_write32(etype, base + BIO_ETYPE);
	k_spin_unlock(&data->lock, key);

	return 0;
}

int bao1x_bio_irq_set(const struct device *dev, uint8_t irq, uint32_t events,
		      bao1x_bio_irq_handler_t handler, void *user_data)
{
	const struct bao1x_bio_config *cfg = dev->config;
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;

	if ((irq >= BAO1X_BIO_NUM_IRQS) || ((events != 0U) && (handler == NULL))) {
		return -EINVAL;
	}

	irq_disable(cfg->irqs[irq]);

	key = k_spin_lock(&data->lock);
	data->handler[irq] = handler;
	data->user_data[irq] = user_data;
	sys_write32(events, base + BIO_IRQMASK(irq));
	k_spin_unlock(&data->lock, key);

	if (events != 0U) {
		irq_enable(cfg->irqs[irq]);
	}

	return 0;
}

static void bao1x_bio_isr(const void *arg)
{
	const struct bao1x_bio_irq *irq = arg;
	const struct device *dev = irq->dev;
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	uint32_t events = sys_read32(base + BIO_EVENT_STATUS) &
			  sys_read32(base + BIO_IRQMASK(irq->irq));

	if ((events != 0U) && (data->handler[irq->irq] != NULL)) {
		data->handler[irq->irq](dev, irq->irq, events, data->user_data[irq->irq]);
	}
}

int bao1x_bio_quantum_set(const struct device *dev, uint8_t core, uint32_t freq_hz,
			  uint32_t *actual_hz)
{
	const struct bao1x_bio_config *cfg = dev->config;
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	uint64_t clk = (uint64_t)cfg->clock_frequency * BIO_QDIV_ONE;
	k_spinlock_key_t key;
	uint64_t divider;

	if ((core >= BAO1X_BIO_NUM_CORES) || (freq_hz == 0U)) {
		return -EINVAL;
	}

	divider = DIV_ROUND_CLOSEST(clk, freq_hz);

	/* The divider divides by one or by two and more, but by nothing in between */
	if ((divider > BIO_QDIV_MAX) || (divider < BIO_QDIV_ONE) ||
	    ((divider > BIO_QDIV_ONE) && (divider < 2U * BIO_QDIV_ONE))) {
		return -ERANGE;
	}

	key = k_spin_lock(&data->lock);
	sys_write32((uint32_t)divider << BIO_QDIV_SHIFT, base + BIO_QDIV(core));
	sys_write32((sys_read32(base + BIO_CTRL) & BIO_CTRL_EN_MASK) |
			    BIT(BIO_CTRL_CLKDIV_RS_SHIFT + core),
		    base + BIO_CTRL);
	sys_write32(sys_read32(base + BIO_EXTCLOCK) & ~BIO_EXTCLOCK_USE(core), base + BIO_EXTCLOCK);
	k_spin_unlock(&data->lock, key);

	if (actual_hz != NULL) {
		*actual_hz = (uint32_t)(clk / divider);
	}

	return 0;
}

int bao1x_bio_quantum_pin_set(const struct device *dev, uint8_t core, uint8_t pin)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;
	uint32_t val;

	if ((core >= BAO1X_BIO_NUM_CORES) || (pin >= BAO1X_BIO_NUM_PINS)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	val = sys_read32(base + BIO_EXTCLOCK) & ~BIO_EXTCLOCK_PIN_MASK(core);
	val |= BIO_EXTCLOCK_USE(core) | ((uint32_t)pin << BIO_EXTCLOCK_PIN_SHIFT(core));
	sys_write32(val, base + BIO_EXTCLOCK);
	k_spin_unlock(&data->lock, key);

	return 0;
}

int bao1x_bio_dma_window_set(const struct device *dev, uint8_t window, uintptr_t base,
			     size_t size)
{
	struct bao1x_bio_data *data = dev->data;
	mm_reg_t regs = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	k_spinlock_key_t key;

	if ((window >= BAO1X_BIO_NUM_DMA_WINDOWS) || ((base % BAO1X_BIO_DMA_PAGE_SIZE) != 0U) ||
	    ((size % BAO1X_BIO_DMA_PAGE_SIZE) != 0U) ||
	    ((uint64_t)base + size > BIT64(32))) {
		return -EINVAL;
	}

	/* Close the window while it moves */
	key = k_spin_lock(&data->lock);
	sys_write32(0, regs + BIO_FILTER_BOUNDS(window));
	sys_write32(base / BAO1X_BIO_DMA_PAGE_SIZE, regs + BIO_FILTER_BASE(window));
	sys_write32(size / BAO1X_BIO_DMA_PAGE_SIZE, regs + BIO_FILTER_BOUNDS(window));
	k_spin_unlock(&data->lock, key);

	return 0;
}

int bao1x_bio_dma_gutter_set(const struct device *dev, uintptr_t mem, uintptr_t peri)
{
	mm_reg_t regs = DEVICE_MMIO_NAMED_GET(dev, ctrl);

	sys_write32(mem, regs + BIO_MEM_GUTTER);
	sys_write32(peri, regs + BIO_PERI_GUTTER);

	return 0;
}

static int bao1x_bio_init(const struct device *dev)
{
	const struct bao1x_bio_config *cfg = dev->config;
	mm_reg_t base;

	if (cfg->pcfg != NULL) {
		int ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);

		if (ret != 0) {
			return ret;
		}
	}

	DEVICE_MMIO_NAMED_MAP(dev, ctrl, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ram, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_NAMED_GET(dev, ctrl);

	for (uint8_t irq = 0; irq < BAO1X_BIO_NUM_IRQS; irq++) {
		sys_write32(0, base + BIO_IRQMASK(irq));
	}
	sys_write32(0, base + BIO_IRQ_EDGE);
	cfg->irq_config();

	return bao1x_bio_stop(dev, BIO_CORES_MASK);
}

BUILD_ASSERT(BAO1X_BIO_NUM_IRQS == 4U, "The lists of interrupts below have four entries");

#define BAO1X_BIO_IRQ(i, n)                                                                \
	{                                                                                  \
		.dev = DEVICE_DT_INST_GET(n),                                              \
		.irq = i,                                                                  \
	}

#define BAO1X_BIO_IRQN(i, n) DT_INST_IRQN_BY_IDX(n, i)

#define BAO1X_BIO_IRQ_CONNECT(i, n)                                                        \
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, i), 0, bao1x_bio_isr, &bao1x_bio_irqs_##n[i], 0)

#define BAO1X_BIO_INIT(n)                                                                  \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default), (PINCTRL_DT_INST_DEFINE(n);))     \
                                                                                           \
	static const struct bao1x_bio_irq bao1x_bio_irqs_##n[] = {                         \
		LISTIFY(4, BAO1X_BIO_IRQ, (,), n),                                         \
	};                                                                                 \
                                                                                           \
	static void bao1x_bio_irq_config_##n(void)                                         \
	{                                                                                  \
		LISTIFY(4, BAO1X_BIO_IRQ_CONNECT, (;), n);                                 \
	}                                                                                  \
                                                                                           \
	static struct bao1x_bio_data bao1x_bio_data_##n;                                   \
                                                                                           \
	static const struct bao1x_bio_config bao1x_bio_cfg_##n = {                         \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ctrl, DT_DRV_INST(n)),                  \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ram, DT_DRV_INST(n)),                   \
		.clock_frequency = DT_INST_PROP(n, clock_frequency),                       \
		.irq_config = bao1x_bio_irq_config_##n,                                    \
		.irqs = {LISTIFY(4, BAO1X_BIO_IRQN, (,), n)},                              \
		.pcfg = COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(n, default),                  \
				    (PINCTRL_DT_INST_DEV_CONFIG_GET(n)), (NULL)),          \
	};                                                                                 \
                                                                                           \
	DEVICE_DT_INST_DEFINE(n, bao1x_bio_init, NULL, &bao1x_bio_data_##n,                \
			      &bao1x_bio_cfg_##n, POST_KERNEL,                             \
			      CONFIG_KERNEL_INIT_PRIORITY_OBJECTS, NULL);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_BIO_INIT)
