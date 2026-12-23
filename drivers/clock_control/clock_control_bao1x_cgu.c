/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_cgu

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/bao1x-cgu.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Clock skipping, which hardens a clock against side channels at the cost of speed */
#define CGUSEC          0x00U
#define CGUSEC_PKE_SKIP BIT(12)

/* Source of the top clock: the system clock or the PLL */
#define CGUSEL0     0x10U
#define CGUSEL0_PLL BIT(0)

/* Dividers of the clocks, from the one of FCLK on, a word apart */
#define CGUFD       0x14U
#define CGUFD_PKE   0x34U
#define CGUFD_PER   0x3cU
#define CGUFD_MASK  GENMASK(7, 0)
#define CGUFD_STEPS 256U

/* Puts a new source of the top clock and new dividers to use */
#define CGUSET        0x2cU
#define CGUSET_COMMIT 0x32U

/* Source of the system clock: the internal oscillator or the crystal */
#define CGUSEL1      0x30U
#define CGUSEL1_XTAL BIT(0)

/* Gates of the groups of ACLK, HCLK, ICLK and PCLK, a word apart: a set bit for running */
#define CGUGR 0x60U

/* Puts new settings of the PLL to use, and the sleep of the PLL */
#define IPCAR        0x90U
#define IPCAR_COMMIT 0x32U
#define IPCLPEN      0x98U
#define IPCLPEN_PLL  BIT(1)

/*
 * The PLL: N over M times the system clock, divided twice for each of its two outputs.
 * The first output is the top clock, the second one the clock of the public key engine.
 */
#define IPCPLL_MN      0xa0U
#define IPCPLL_MN_N    GENMASK(11, 0)
#define IPCPLL_MN_M    GENMASK(16, 12)
#define IPCPLL_Q       0xa8U
#define IPCPLL_Q_Q0    GENMASK(2, 0)
#define IPCPLL_Q_Q1    GENMASK(6, 4)
#define IPCPLL_Q_PKE   GENMASK(15, 8)
#define IPCPLL_Q_PKE_0 GENMASK(10, 8)
#define IPCPLL_Q_PKE_1 GENMASK(14, 12)

/*
 * The public key engine works up to 175 MHz. The bootloader leaves its output of the PLL
 * undivided, at which the engine gives wrong results: divide it by four and by three.
 */
#define PKE_Q0 3U
#define PKE_Q1 2U
#define PKE_FD 0xffU

/* Loops to wait with the CPU on the system clock, where no timer is calibrated */
#define WAIT_SWITCH 1000U
#define WAIT_SLEEP  4096U
#define WAIT_LOCK   200000U

#define GATE_FLAG  0x100U
#define GATE_CLOCK GENMASK(7, 4)
#define GATE_BIT   GENMASK(3, 0)

struct bao1x_cgu_config {
	DEVICE_MMIO_ROM;
	uint32_t osc_rate;
	uint32_t xtal_rate;
};

struct bao1x_cgu_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

/* The register and the bit of a gate, false if the specifier names none */
static bool bao1x_cgu_gate(const struct device *dev, clock_control_subsys_t sys, mm_reg_t *reg,
			   uint32_t *bit)
{
	const uint32_t id = (uint32_t)(uintptr_t)sys;
	const uint32_t group = FIELD_GET(GATE_CLOCK, id);

	if ((id & ~(GATE_FLAG | GATE_CLOCK | GATE_BIT)) != 0U || (id & GATE_FLAG) == 0U ||
	    group < BAO1X_CGU_ACLK || group > BAO1X_CGU_PCLK || FIELD_GET(GATE_BIT, id) > 7U) {
		return false;
	}

	*reg = DEVICE_MMIO_GET(dev) + CGUGR + (4U * (group - BAO1X_CGU_ACLK));
	*bit = BIT(FIELD_GET(GATE_BIT, id));

	return true;
}

static int bao1x_cgu_switch(const struct device *dev, clock_control_subsys_t sys, bool on)
{
	struct bao1x_cgu_data *data = dev->data;
	k_spinlock_key_t key;
	mm_reg_t reg;
	uint32_t bit;
	uint32_t val;

	if (!bao1x_cgu_gate(dev, sys, &reg, &bit)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	val = sys_read32(reg);
	val = on ? (val | bit) : (val & ~bit);
	sys_write32(val, reg);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static uint32_t bao1x_cgu_sys_rate(const struct device *dev)
{
	const struct bao1x_cgu_config *cfg = dev->config;

	if ((sys_read32(DEVICE_MMIO_GET(dev) + CGUSEL1) & CGUSEL1_XTAL) != 0U) {
		return cfg->xtal_rate;
	}

	return cfg->osc_rate;
}

/* The frequency of the oscillator of the PLL, before the dividers of its outputs */
static uint64_t bao1x_cgu_vco_rate(const struct device *dev)
{
	const uint32_t mn = sys_read32(DEVICE_MMIO_GET(dev) + IPCPLL_MN);
	const uint32_t m = FIELD_GET(IPCPLL_MN_M, mn);

	if (m == 0U) {
		return 0U;
	}

	return ((uint64_t)bao1x_cgu_sys_rate(dev) * FIELD_GET(IPCPLL_MN_N, mn)) / m;
}

static uint64_t bao1x_cgu_top_rate(const struct device *dev)
{
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t q;

	if ((sys_read32(base + CGUSEL0) & CGUSEL0_PLL) == 0U) {
		return bao1x_cgu_sys_rate(dev);
	}

	q = sys_read32(base + IPCPLL_Q);

	return bao1x_cgu_vco_rate(dev) /
	       ((FIELD_GET(IPCPLL_Q_Q0, q) + 1U) * (FIELD_GET(IPCPLL_Q_Q1, q) + 1U));
}

static uint64_t bao1x_cgu_pke_rate(const struct device *dev)
{
	const uint32_t q = sys_read32(DEVICE_MMIO_GET(dev) + IPCPLL_Q);

	return bao1x_cgu_vco_rate(dev) /
	       ((FIELD_GET(IPCPLL_Q_PKE_0, q) + 1U) * (FIELD_GET(IPCPLL_Q_PKE_1, q) + 1U));
}

static void bao1x_cgu_wait(uint32_t loops)
{
	for (volatile uint32_t i = 0U; i < loops; i++) {
		arch_nop();
	}
}

/*
 * Give the public key engine a clock that it works with. The dividers of the outputs of
 * the PLL only change while the PLL sleeps, so the CPU runs from the system clock
 * meanwhile, with interrupts off as no timer keeps time then.
 */
static int bao1x_cgu_pke_on(const struct device *dev)
{
	struct bao1x_cgu_data *data = dev->data;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	const uint32_t sel = sys_read32(base + CGUSEL0);
	const uint32_t q = sys_read32(base + IPCPLL_Q);
	const uint32_t pke_q = (q & ~IPCPLL_Q_PKE) | FIELD_PREP(IPCPLL_Q_PKE_0, PKE_Q0) |
			       FIELD_PREP(IPCPLL_Q_PKE_1, PKE_Q1);

	if (q != pke_q) {
		sys_write32(sel & ~CGUSEL0_PLL, base + CGUSEL0);
		sys_write32(CGUSET_COMMIT, base + CGUSET);
		bao1x_cgu_wait(WAIT_SWITCH);

		sys_write32(sys_read32(base + IPCLPEN) | IPCLPEN_PLL, base + IPCLPEN);
		sys_write32(IPCAR_COMMIT, base + IPCAR);
		bao1x_cgu_wait(WAIT_SLEEP);

		sys_write32(pke_q, base + IPCPLL_Q);
		sys_write32(IPCAR_COMMIT, base + IPCAR);
		sys_write32(sys_read32(base + IPCLPEN) & ~IPCLPEN_PLL, base + IPCLPEN);
		sys_write32(IPCAR_COMMIT, base + IPCAR);
		bao1x_cgu_wait(WAIT_LOCK);

		sys_write32(sel, base + CGUSEL0);
		sys_write32(CGUSET_COMMIT, base + CGUSET);
		bao1x_cgu_wait(WAIT_SWITCH);
	}

	sys_write32(sys_read32(base + CGUSEC) & ~CGUSEC_PKE_SKIP, base + CGUSEC);
	sys_write32(PKE_FD, base + CGUFD_PKE);
	sys_write32(CGUSET_COMMIT, base + CGUSET);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_cgu_on(const struct device *dev, clock_control_subsys_t sys)
{
	if ((uint32_t)(uintptr_t)sys == BAO1X_CGU_PKECLK) {
		return bao1x_cgu_pke_on(dev);
	}

	return bao1x_cgu_switch(dev, sys, true);
}

static int bao1x_cgu_off(const struct device *dev, clock_control_subsys_t sys)
{
	return bao1x_cgu_switch(dev, sys, false);
}

static enum clock_control_status bao1x_cgu_get_status(const struct device *dev,
						       clock_control_subsys_t sys)
{
	mm_reg_t reg;
	uint32_t bit;

	if (!bao1x_cgu_gate(dev, sys, &reg, &bit)) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}

	return (sys_read32(reg) & bit) != 0U ? CLOCK_CONTROL_STATUS_ON : CLOCK_CONTROL_STATUS_OFF;
}

static int bao1x_cgu_get_rate(const struct device *dev, clock_control_subsys_t sys, uint32_t *rate)
{
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint64_t hz;
	mm_reg_t reg;
	uint32_t bit;
	uint32_t fd;

	if (bao1x_cgu_gate(dev, sys, &reg, &bit)) {
		/* A gated block runs from the clock of its group */
		id = FIELD_GET(GATE_CLOCK, id);
	} else if (id > BAO1X_CGU_PKECLK) {
		return -EINVAL;
	}

	switch (id) {
	case BAO1X_CGU_PKECLK:
		reg = base + CGUFD_PKE;
		hz = bao1x_cgu_pke_rate(dev);
		break;
	case BAO1X_CGU_PERCLK:
		reg = base + CGUFD_PER;
		hz = bao1x_cgu_top_rate(dev);
		break;
	default:
		reg = base + CGUFD + (4U * id);
		hz = bao1x_cgu_top_rate(dev);
		break;
	}

	/* A divider of zero stops the clock */
	fd = sys_read32(reg) & CGUFD_MASK;
	hz = fd == 0U ? 0U : (hz * (fd + 1U)) / CGUFD_STEPS;
	if (id == BAO1X_CGU_AOCLK || id == BAO1X_CGU_PERCLK) {
		/* These two have a register stage after the divider that halves them */
		hz /= 2U;
	}

	/* The undivided output of the PLL for the public key engine is beyond 32 bits */
	*rate = (uint32_t)MIN(hz, UINT32_MAX);

	return 0;
}

static DEVICE_API(clock_control, bao1x_cgu_api) = {
	.on = bao1x_cgu_on,
	.off = bao1x_cgu_off,
	.get_status = bao1x_cgu_get_status,
	.get_rate = bao1x_cgu_get_rate,
};

static int bao1x_cgu_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

#define BAO1X_CGU_INIT(n)                                                                          \
	static const struct bao1x_cgu_config bao1x_cgu_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.osc_rate = DT_PROP(DT_INST_CLOCKS_CTLR_BY_IDX(n, 0), clock_frequency),            \
		.xtal_rate = DT_PROP(DT_INST_CLOCKS_CTLR_BY_IDX(n, 1), clock_frequency),           \
	};                                                                                         \
	static struct bao1x_cgu_data bao1x_cgu_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, bao1x_cgu_init, NULL, &bao1x_cgu_data_##n, &bao1x_cgu_config_##n, \
			      PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &bao1x_cgu_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_CGU_INIT)
