/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/arch/arm64/arm-smccc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/firmware/scmi/clk.h>
#include <zephyr/drivers/firmware/scmi/protocol.h>
#include <zephyr/drivers/firmware/scmi/shmem.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

#define SHMEM_NODE DT_NODELABEL(scmi_shmem0)

#define RTI_SCMI          DT_NODELABEL(rti_scmi)
#define RTI_REFUSED       DT_NODELABEL(rti_refused)
#define RTI_25MHZ         DT_NODELABEL(rti_25mhz)
#define RTI_3MHZ          DT_NODELABEL(rti_3mhz)
#define RTI_CLK_NOT_READY DT_NODELABEL(rti_clk_not_ready)
#define RTI_RATE_ERROR    DT_NODELABEL(rti_rate_error)
#define RTI_RATE_ZERO     DT_NODELABEL(rti_rate_zero)
#define RTI_DISABLE       DT_NODELABEL(rti_disable)
#define RTI_SETUP         DT_NODELABEL(rti_setup)
#define RTI_BOOT_ENABLED  DT_NODELABEL(rti_boot_enabled)
#define RTI_NMI           DT_NODELABEL(rti_nmi)

#define CLK_RATE_ERROR     1U
#define CLK_RATE_ZERO      2U
#define CLK_RTI            277U
#define CLK_RTI_32K        274U
#define CLK_REFUSED        283U
#define CLK_REFUSED_PARENT 280U
#define CLK_NUM            300U

#define RTI_REGS_SIZE   0x100U
#define RTI_GCTRL       0x00U
#define RTI_DWDCTRL     0x90U
#define RTI_DWDPRLD     0x94U
#define RTI_WDSTATUS    0x98U
#define RTI_WDKEY       0x9cU
#define RTI_WWDRXNCTRL  0xa4U
#define RTI_WWDSIZECTRL 0xa8U

#define DWDCTRL_ENABLED  0xa98559daU
#define DWDCTRL_DISABLED 0x5312acedU

#define WDSTATUS_DWWD BIT(5)

#define REACTION_RESET 0x5U

#define WINDOW_100P  0x5U
#define WINDOW_50P   0x50U
#define WINDOW_25P   0x500U
#define WINDOW_12P5  0x5000U
#define WINDOW_6P25  0x50000U
#define WINDOW_3P125 0x500000U

#define MARKER 0xdeadbeefU

#define FAKE_PLATFORM_INIT_PRIORITY 16

BUILD_ASSERT(FAKE_PLATFORM_INIT_PRIORITY > CONFIG_ARM_SCMI_SHMEM_INIT_PRIORITY);
BUILD_ASSERT(FAKE_PLATFORM_INIT_PRIORITY < CONFIG_ARM_SCMI_TRANSPORT_INIT_PRIORITY);

enum scmi_clock_message {
	PROTOCOL_VERSION = 0x0,
	PROTOCOL_ATTRIBUTES = 0x1,
	CLOCK_RATE_GET = 0x6,
	CLOCK_PARENT_SET = 0xd,
};

struct shmem_area {
	struct scmi_shmem_layout layout;
	uint32_t payload[3];
};

struct install_case {
	struct wdt_window window;
	int ret;
	uint32_t preload;
	uint32_t window_size;
};

static volatile struct shmem_area *area;
static uint32_t rti_parent;
static uint32_t parent_set_clk;
static uint32_t parent_set_parent;
static unsigned int parent_set_calls;
static unsigned int rate_get_calls;

static int32_t fake_rate_get(uint32_t clk, uint32_t *rate)
{
	rate_get_calls++;

	switch (clk) {
	case CLK_RTI:
		*rate = (rti_parent == CLK_RTI_32K) ? 32768U : 25000000U;
		return SCMI_SUCCESS;
	case CLK_RATE_ZERO:
		*rate = 0U;
		return SCMI_SUCCESS;
	case CLK_RATE_ERROR:
		return SCMI_GENERIC_ERROR;
	default:
		return SCMI_NOT_FOUND;
	}
}

static int32_t fake_parent_set(uint32_t clk, uint32_t parent)
{
	parent_set_calls++;
	parent_set_clk = clk;
	parent_set_parent = parent;

	switch (clk) {
	case CLK_RTI:
		rti_parent = parent;
		return SCMI_SUCCESS;
	case CLK_REFUSED:
		return SCMI_DENIED;
	default:
		return SCMI_NOT_FOUND;
	}
}

void __wrap_arm_smccc_smc(unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
			  unsigned long a4, unsigned long a5, unsigned long a6, unsigned long a7,
			  struct arm_smccc_res *res)
{
	uint32_t request[] = {area->payload[0], area->payload[1]};
	uint32_t value = 0U;
	int32_t status;

	ARG_UNUSED(a0);
	ARG_UNUSED(a1);
	ARG_UNUSED(a2);
	ARG_UNUSED(a3);
	ARG_UNUSED(a4);
	ARG_UNUSED(a5);
	ARG_UNUSED(a6);
	ARG_UNUSED(a7);

	switch (SCMI_MESSAGE_HDR_TAKE_MSGID(area->layout.msg_hdr)) {
	case PROTOCOL_VERSION:
		value = SCMI_CLK_PROTOCOL_SUPPORTED_VERSION;
		status = SCMI_SUCCESS;
		break;
	case PROTOCOL_ATTRIBUTES:
		value = CLK_NUM;
		status = SCMI_SUCCESS;
		break;
	case CLOCK_RATE_GET:
		status = fake_rate_get(request[0], &value);
		break;
	case CLOCK_PARENT_SET:
		status = fake_parent_set(request[0], request[1]);
		break;
	default:
		status = SCMI_NOT_SUPPORTED;
		break;
	}

	area->payload[0] = (uint32_t)status;
	area->payload[1] = value;
	area->payload[2] = 0U;
	area->layout.len = sizeof(area->layout.msg_hdr) + sizeof(area->payload);
	area->layout.chan_status |= SCMI_SHMEM_CHAN_STATUS_BUSY_BIT;

	res->a0 = 0;
}

static int fake_platform_init(void)
{
	mm_reg_t regmap;

	device_map(&regmap, DT_REG_ADDR(SHMEM_NODE), DT_REG_SIZE(SHMEM_NODE), K_MEM_CACHE_NONE);
	area = (volatile struct shmem_area *)regmap;
	scmi_shmem_mark_channel_free(DEVICE_DT_GET(SHMEM_NODE));

	return 0;
}

SYS_INIT(fake_platform_init, PRE_KERNEL_1, FAKE_PLATFORM_INIT_PRIORITY);

static void check_installs(const struct device *dev, uintptr_t phys,
			   const struct install_case *cases, size_t num)
{
	mm_reg_t regs;

	device_map(&regs, phys, RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	for (size_t i = 0; i < num; i++) {
		const struct install_case *c = &cases[i];
		const struct wdt_timeout_cfg cfg = {
			.window = c->window,
			.flags = WDT_FLAG_RESET_SOC,
		};
		bool installed = c->ret == 0;
		int ret;

		sys_write32(MARKER, regs + RTI_DWDPRLD);
		sys_write32(MARKER, regs + RTI_WWDRXNCTRL);
		sys_write32(MARKER, regs + RTI_WWDSIZECTRL);

		ret = wdt_install_timeout(dev, &cfg);

		zexpect_equal(ret, c->ret, "{%u, %u} ms: ret %d", c->window.min, c->window.max,
			      ret);
		zexpect_equal(sys_read32(regs + RTI_DWDPRLD), installed ? c->preload : MARKER,
			      "{%u, %u} ms: preload %u", c->window.min, c->window.max,
			      sys_read32(regs + RTI_DWDPRLD));
		zexpect_equal(sys_read32(regs + RTI_WWDSIZECTRL),
			      installed ? c->window_size : MARKER, "{%u, %u} ms: window size 0x%x",
			      c->window.min, c->window.max, sys_read32(regs + RTI_WWDSIZECTRL));
		zexpect_equal(sys_read32(regs + RTI_WWDRXNCTRL),
			      installed ? REACTION_RESET : MARKER, "{%u, %u} ms: reaction 0x%x",
			      c->window.min, c->window.max, sys_read32(regs + RTI_WWDRXNCTRL));
	}
}

ZTEST(wdt_ti_rti, test_parent_select)
{
	static const struct install_case cases[] = {
		{{0, 100}, 0, 0, WINDOW_100P},
		{{0, 249}, 0, 0, WINDOW_100P},
		{{0, 250}, 0, 0, WINDOW_100P},
		{{0, 251}, 0, 1, WINDOW_100P},
		{{100, 200}, 0, 0, WINDOW_100P},
		{{0, 2000}, 0, 7, WINDOW_100P},
		{{700, 1400}, 0, 5, WINDOW_100P},
		{{500, 1000}, 0, 3, WINDOW_50P},
		{{1050, 1400}, 0, 5, WINDOW_50P},
		{{750, 1000}, 0, 3, WINDOW_25P},
		{{875, 1000}, 0, 3, WINDOW_12P5},
		{{1875, 2000}, 0, 7, WINDOW_6P25},
		{{3875, 4000}, 0, 15, WINDOW_3P125},
		{{0, 1024000}, 0, 4095, WINDOW_100P},
		{{0, 1024001}, -EINVAL},
	};
	const struct device *dev = DEVICE_DT_GET(RTI_SCMI);
	unsigned int parent_sets = parent_set_calls;

	zassert_ok(device_init(dev));
	zassert_equal(parent_set_calls, parent_sets + 1);
	zassert_equal(parent_set_clk, CLK_RTI);
	zassert_equal(parent_set_parent, CLK_RTI_32K);

	check_installs(dev, DT_REG_ADDR(RTI_SCMI), cases, ARRAY_SIZE(cases));
}

ZTEST(wdt_ti_rti, test_parent_refused)
{
	const struct device *dev = DEVICE_DT_GET(RTI_REFUSED);
	unsigned int parent_sets = parent_set_calls;
	unsigned int rate_gets = rate_get_calls;

	zassert_equal(device_init(dev), -EACCES);
	zassert_equal(parent_set_calls, parent_sets + 1);
	zassert_equal(parent_set_clk, CLK_REFUSED);
	zassert_equal(parent_set_parent, CLK_REFUSED_PARENT);
	zassert_equal(rate_get_calls, rate_gets);
	zassert_false(device_is_ready(dev));
}

ZTEST(wdt_ti_rti, test_clock_errors)
{
	unsigned int parent_sets = parent_set_calls;

	zassert_equal(device_init(DEVICE_DT_GET(RTI_CLK_NOT_READY)), -ENODEV);
	zassert_equal(device_init(DEVICE_DT_GET(RTI_RATE_ERROR)), -EIO);
	zassert_equal(device_init(DEVICE_DT_GET(RTI_RATE_ZERO)), -EINVAL);
	zassert_equal(parent_set_calls, parent_sets);
}

ZTEST(wdt_ti_rti, test_install_25mhz)
{
	static const struct install_case cases[] = {
		{{600, 1200}, 0, 3662, WINDOW_100P},
		{{0, 1000}, 0, 3051, WINDOW_100P},
		{{500, 1000}, 0, 3051, WINDOW_100P},
		{{512, 1024}, 0, 3124, WINDOW_50P},
		{{0, 1342}, 0, 4095, WINDOW_100P},
		{{0, 1343}, -EINVAL},
		{{700, 1400}, -EINVAL},
	};

	check_installs(DEVICE_DT_GET(RTI_25MHZ), DT_REG_ADDR(RTI_25MHZ), cases, ARRAY_SIZE(cases));
}

ZTEST(wdt_ti_rti, test_install_3mhz)
{
	static const struct install_case cases[] = {
		{{600, 1200}, 0, 439, WINDOW_100P},
		{{512, 1024}, 0, 374, WINDOW_50P},
		{{0, 11184}, 0, 4095, WINDOW_100P},
		{{0, 11185}, -EINVAL},
	};

	check_installs(DEVICE_DT_GET(RTI_3MHZ), DT_REG_ADDR(RTI_3MHZ), cases, ARRAY_SIZE(cases));
}

ZTEST(wdt_ti_rti, test_disable)
{
	const struct device *dev = DEVICE_DT_GET(RTI_DISABLE);
	mm_reg_t regs;

	device_map(&regs, DT_REG_ADDR(RTI_DISABLE), RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	sys_write32(DWDCTRL_DISABLED, regs + RTI_DWDCTRL);
	sys_write32(MARKER, regs + RTI_WDKEY);

	zexpect_equal(wdt_disable(dev), -EFAULT);
	zexpect_equal(sys_read32(regs + RTI_DWDCTRL), DWDCTRL_DISABLED);
	zexpect_equal(sys_read32(regs + RTI_WDKEY), MARKER);

	zassert_ok(wdt_setup(dev, 0));

	zexpect_equal(wdt_disable(dev), -EPERM);
	zexpect_equal(sys_read32(regs + RTI_DWDCTRL), DWDCTRL_ENABLED);
	zexpect_equal(sys_read32(regs + RTI_WDKEY), MARKER);
}

static unsigned int installed_calls;
static unsigned int refused_calls;

static void installed_callback(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);

	installed_calls++;
}

static void refused_callback(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);

	refused_calls++;
}

ZTEST(wdt_ti_rti, test_busy_after_setup)
{
	static const struct wdt_timeout_cfg installed = {
		.window = {0, 1000},
		.callback = installed_callback,
		.flags = WDT_FLAG_RESET_NONE,
	};
	static const struct wdt_timeout_cfg refused = {
		.window = {0, 500},
		.callback = refused_callback,
		.flags = WDT_FLAG_RESET_NONE,
	};
	static const uint32_t offsets[] = {
		RTI_GCTRL, RTI_DWDCTRL,    RTI_DWDPRLD,     RTI_WDSTATUS,
		RTI_WDKEY, RTI_WWDRXNCTRL, RTI_WWDSIZECTRL,
	};
	const struct device *dev = DEVICE_DT_GET(RTI_SETUP);
	mm_reg_t regs;

	device_map(&regs, DT_REG_ADDR(RTI_SETUP), RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	zassert_ok(wdt_install_timeout(dev, &installed));
	zassert_ok(wdt_setup(dev, 0));

	ARRAY_FOR_EACH(offsets, i) {
		sys_write32(MARKER, regs + offsets[i]);
	}

	zexpect_equal(wdt_install_timeout(dev, &refused), -EBUSY);
	zexpect_equal(wdt_setup(dev, WDT_OPT_PAUSE_HALTED_BY_DBG), -EBUSY);

	ARRAY_FOR_EACH(offsets, i) {
		zexpect_equal(sys_read32(regs + offsets[i]), MARKER, "offset 0x%x: 0x%x",
			      offsets[i], sys_read32(regs + offsets[i]));
	}

	installed_calls = 0U;
	refused_calls = 0U;

	sys_write32(WDSTATUS_DWWD, regs + RTI_WDSTATUS);
	k_irq_set_pending(DT_IRQN(RTI_SETUP));
	k_msleep(1);

	zexpect_equal(installed_calls, 1U);
	zexpect_equal(refused_calls, 0U);
}

ZTEST(wdt_ti_rti, test_enabled_by_boot_loader)
{
	static const struct install_case cases[] = {
		{{0, 1000}, 0, 3051, WINDOW_100P},
	};
	const struct device *dev = DEVICE_DT_GET(RTI_BOOT_ENABLED);
	mm_reg_t regs;

	device_map(&regs, DT_REG_ADDR(RTI_BOOT_ENABLED), RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	sys_write32(DWDCTRL_ENABLED, regs + RTI_DWDCTRL);

	check_installs(dev, DT_REG_ADDR(RTI_BOOT_ENABLED), cases, ARRAY_SIZE(cases));
	zexpect_ok(wdt_setup(dev, 0));
	zexpect_equal(sys_read32(regs + RTI_DWDCTRL), DWDCTRL_ENABLED);
}

static void timeout_callback(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);
}

ZTEST(wdt_ti_rti, test_reset_callback)
{
	static const struct wdt_timeout_cfg cfg = {
		.window = {0, 1000},
		.callback = timeout_callback,
		.flags = WDT_FLAG_RESET_SOC,
	};
	mm_reg_t regs;

	device_map(&regs, DT_REG_ADDR(RTI_25MHZ), RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	sys_write32(MARKER, regs + RTI_DWDPRLD);
	sys_write32(MARKER, regs + RTI_WWDRXNCTRL);
	sys_write32(MARKER, regs + RTI_WWDSIZECTRL);

	zexpect_equal(wdt_install_timeout(DEVICE_DT_GET(RTI_25MHZ), &cfg), -ENOTSUP);
	zexpect_equal(sys_read32(regs + RTI_DWDPRLD), MARKER);
	zexpect_equal(sys_read32(regs + RTI_WWDRXNCTRL), MARKER);
	zexpect_equal(sys_read32(regs + RTI_WWDSIZECTRL), MARKER);
}

ZTEST(wdt_ti_rti, test_refused_callback)
{
	static const struct wdt_timeout_cfg installed = {
		.window = {0, 1000},
		.callback = installed_callback,
		.flags = WDT_FLAG_RESET_NONE,
	};
	static const struct {
		struct wdt_timeout_cfg cfg;
		int ret;
	} refused[] = {
		{{{0, 500}, refused_callback, .flags = WDT_FLAG_RESET_SOC}, -ENOTSUP},
		{{{0, 1343}, refused_callback, .flags = WDT_FLAG_RESET_NONE}, -EINVAL},
	};
	const struct device *dev = DEVICE_DT_GET(RTI_NMI);
	mm_reg_t regs;

	device_map(&regs, DT_REG_ADDR(RTI_NMI), RTI_REGS_SIZE, K_MEM_CACHE_NONE);

	for (size_t i = 0; i < ARRAY_SIZE(refused); i++) {
		installed_calls = 0U;
		refused_calls = 0U;

		zassert_ok(wdt_install_timeout(dev, &installed));
		zexpect_equal(wdt_install_timeout(dev, &refused[i].cfg), refused[i].ret);

		sys_write32(WDSTATUS_DWWD, regs + RTI_WDSTATUS);
		k_irq_set_pending(DT_IRQN(RTI_NMI));
		k_msleep(1);

		zexpect_equal(installed_calls, 1U);
		zexpect_equal(refused_calls, 0U);
	}
}

ZTEST_SUITE(wdt_ti_rti, NULL, NULL, NULL, NULL, NULL);
