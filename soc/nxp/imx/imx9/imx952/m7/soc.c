/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/pm/pm.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/drivers/firmware/scmi/clk.h>
#include <zephyr/drivers/firmware/scmi/nxp/cpu.h>
#include <zephyr/drivers/firmware/scmi/power.h>
#include <zephyr/drivers/firmware/scmi/util.h>
#include <zephyr/dt-bindings/clock/imx952_clock.h>
#include <zephyr/dt-bindings/power/imx952_power.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <soc.h>

#if defined(CONFIG_I2S_MCUX_SAI) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sai3_2))
#define IMX952_SCMI_MISC_NODE        DT_NODELABEL(scmi_misc)
#define IMX952_SCMI_MISC_ID          DT_REG_ADDR_RAW(IMX952_SCMI_MISC_NODE)
#define IMX952_SCMI_MISC_VERSION     0x10001U
#define IMX952_SCMI_MISC_CONTROL_SET 0x3U
#define IMX952_SCMI_MISC_AUDMIX      8U
#define IMX952_AUDMIX_BYPASS         0U

DT_SCMI_PROTOCOL_DEFINE_NODEV(IMX952_SCMI_MISC_NODE, NULL, IMX952_SCMI_MISC_VERSION, NULL);

static int set_sai3_audmix_bypass(void)
{
	/* NXP uses a fixed 100-byte payload even when the request sets one value. */
	uint32_t payload[25] = {IMX952_SCMI_MISC_AUDMIX, 1U, IMX952_AUDMIX_BYPASS};
	int32_t status;
	struct scmi_message msg = {
		.hdr = SCMI_MESSAGE_HDR_MAKE(IMX952_SCMI_MISC_CONTROL_SET, SCMI_COMMAND,
					     IMX952_SCMI_MISC_ID, 0),
		.len = sizeof(payload),
		.content = payload,
	};
	struct scmi_message reply = {
		.hdr = msg.hdr,
		.len = sizeof(status),
		.content = &status,
	};
	int ret;

	ret = scmi_send_message(&SCMI_PROTOCOL_NAME(IMX952_SCMI_MISC_ID), &msg, &reply, true);

	return ret < 0 ? ret : scmi_status_to_errno(status);
}
#endif

#ifdef CONFIG_I2S_MCUX_SAI
static int audio_clock_set_rate(struct scmi_protocol *proto, uint32_t id, uint32_t rate)
{
	struct scmi_clock_rate_config cfg = {
		.clk_id = id,
		.flags = SCMI_CLK_RATE_SET_FLAGS_ROUNDS_AUTO,
		.rate = {rate, 0},
	};

	return scmi_clock_rate_set(proto, &cfg);
}

static int audio_pll_enable(struct scmi_protocol *proto, uint32_t id, uint32_t rate)
{
	struct scmi_clock_config cfg = {
		.clk_id = id,
		.attributes = SCMI_CLK_CONFIG_ENABLE_DISABLE(1),
	};
	int ret = audio_clock_set_rate(proto, id, rate);

	return ret != 0 ? ret : scmi_clock_config_set(proto, &cfg);
}

static int sai_clock_setup(struct scmi_protocol *proto, uint32_t id)
{
	int ret = scmi_clock_parent_set(proto, id, IMX952_CLK_AUDIOPLL1);

	return ret != 0 ? ret : audio_clock_set_rate(proto, id, 12288000U);
}

#define SAI_CLOCK_ID(node_id) DT_CLOCKS_CELL(node_id, name),

static int init_sai_clocks(void)
{
	static const uint32_t sai_clock_ids[] = {
		DT_FOREACH_STATUS_OKAY(nxp_mcux_i2s, SAI_CLOCK_ID)
	};
	const struct device *clk_dev = DEVICE_DT_GET(DT_NODELABEL(scmi_clk));
	struct scmi_protocol *proto = clk_dev->data;
	int ret;

	if (!device_is_ready(clk_dev)) {
		return -ENODEV;
	}

	ret = audio_pll_enable(proto, IMX952_CLK_AUDIOPLL1_VCO, 3932160000U);
	if (ret != 0) {
		return ret;
	}

	ret = audio_pll_enable(proto, IMX952_CLK_AUDIOPLL1, 393216000U);
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0; i != ARRAY_SIZE(sai_clock_ids); i++) {
		ret = sai_clock_setup(proto, sai_clock_ids[i]);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_I2S_MCUX_SAI */

#if defined(CONFIG_ETH_NXP_IMX_NETC)
static int init_netc(void)
{
	const struct device *clk_dev = DEVICE_DT_GET(DT_NODELABEL(scmi_clk));
	struct scmi_protocol *proto = clk_dev->data;
	struct scmi_power_state_config power_cfg = {
		.domain_id = IMX952_PD_NETC,
		.power_state = SCMI_POWER_STATE_GENERIC_ON,
	};
	struct scmi_clock_rate_config rate_cfg = {
		.clk_id = IMX952_CLK_ENETREF,
		.flags = SCMI_CLK_RATE_SET_FLAGS_ROUNDS_AUTO,
		.rate = {250000000U, 0},
	};
	struct scmi_clock_config clk_cfg = {
		.clk_id = IMX952_CLK_ENETREF,
		.attributes = SCMI_CLK_CONFIG_ENABLE_DISABLE(1),
	};
	uint32_t state;
	int ret;

	if (!device_is_ready(clk_dev)) {
		return -ENODEV;
	}

	ret = scmi_power_state_set(&power_cfg);
	if (ret != 0) {
		return ret;
	}

	for (int i = 0; i < 1000; i++) {
		ret = scmi_power_state_get(IMX952_PD_NETC, &state);
		if (ret != 0) {
			return ret;
		}
		if (state == SCMI_POWER_STATE_GENERIC_ON) {
			ret = scmi_clock_parent_set(proto, IMX952_CLK_ENETREF,
						    IMX952_CLK_SYSPLL1_PFD0);
			if (ret != 0) {
				return ret;
			}
			ret = scmi_clock_rate_set(proto, &rate_cfg);
			return ret != 0 ? ret : scmi_clock_config_set(proto, &clk_cfg);
		}
		k_busy_wait(10);
	}

	return -ETIMEDOUT;
}
#endif

void soc_early_init_hook(void)
{
#ifdef CONFIG_CACHE_MANAGEMENT
	sys_cache_data_enable();
	sys_cache_instr_enable();
#endif
}

static int soc_init(void)
{
	int ret = 0;

#if defined(CONFIG_NXP_SCMI_CPU_DOMAIN_HELPERS)
	struct scmi_nxp_cpu_sleep_mode_config cpu_cfg = {0};

	/*
	 * SLEEP_HOLD_EN is enabled by default, which gates SysTick.
	 * Set CPU sleep mode to RUN to clear it and allow SysTick to run.
	 */
	cpu_cfg.cpu_id = CPU_IDX_M7P;
	cpu_cfg.sleep_mode = CPU_SLEEP_MODE_RUN;

	ret = scmi_nxp_cpu_sleep_mode_set(&cpu_cfg);
#endif /* CONFIG_NXP_SCMI_CPU_DOMAIN_HELPERS */

#if defined(CONFIG_ETH_NXP_IMX_NETC)
	if (ret == 0) {
		ret = init_netc();
		if (ret != 0) {
			printk("i.MX952 NETC power/clock setup failed: %d\n", ret);
		}
	}
#endif

#ifdef CONFIG_I2S_MCUX_SAI
	if (ret == 0) {
		ret = init_sai_clocks();
		if (ret != 0) {
			printk("i.MX952 SAI clock setup failed: %d\n", ret);
		}
	}
#endif

#if defined(CONFIG_I2S_MCUX_SAI) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sai3_2))
	if (ret == 0) {
		ret = set_sai3_audmix_bypass();
		if (ret != 0) {
			printk("i.MX952 SAI3 AUDMIX bypass failed: %d\n", ret);
		}
	}
#endif

	return ret;
}

/*
 * Because platform is using ARM SCMI, drivers like scmi, mbox etc. are
 * initialized during PRE_KERNEL_1. Common init hooks is not able to use.
 * SoC early init and board early init could be run during PRE_KERNEL_2 instead.
 */
SYS_INIT(soc_init, PRE_KERNEL_2, 0);

#ifdef CONFIG_PM
void pm_state_before(void)
{
	struct scmi_nxp_cpu_pd_lpm_config cpu_pd_lpm_cfg;
	struct scmi_nxp_cpu_irq_mask_config cpu_irq_mask_cfg;

	/*
	 * 1. Set M7 mix as power on state in suspend mode
	 * 2. Keep wakeupmix power on whatever low power mode, as lpuart3(console) in there.
	 * To do: in order to reduce power consumption, the M7 core in the i.MX952
	 * should be powered down during suspend.
	 * However, after being woken up by a wakeup source, the M7 CPU will restart
	 * execution from the vector table address, which is not the desired behavior.
	 * Instead, the vector value should be set to the address where the CPU
	 * was before entering suspend, and the CPU state should be restored to
	 * what it was prior to suspend.
	 */

	cpu_pd_lpm_cfg.cpu_id = CPU_IDX_M7P;
	cpu_pd_lpm_cfg.num_cfg = 2;
	cpu_pd_lpm_cfg.cfgs[0].domain_id = PWR_MIX_SLICE_IDX_M7;
	cpu_pd_lpm_cfg.cfgs[0].lpm_setting = SCMI_CPU_LPM_SETTING_ON_ALWAYS;
	cpu_pd_lpm_cfg.cfgs[0].ret_mask = 1U << PWR_MEM_SLICE_IDX_M7;
	cpu_pd_lpm_cfg.cfgs[1].domain_id = PWR_MIX_SLICE_IDX_WAKEUP;
	cpu_pd_lpm_cfg.cfgs[1].lpm_setting = SCMI_CPU_LPM_SETTING_ON_ALWAYS;
	cpu_pd_lpm_cfg.cfgs[1].ret_mask = 0;

	scmi_nxp_cpu_pd_lpm_set(&cpu_pd_lpm_cfg);

	/* Set wakeup mask */
	uint32_t wake_mask[GPC_CMC_IRQ_WAKEUP_MASK_COUNT] = {
		[0 ... GPC_CMC_IRQ_WAKEUP_MASK_COUNT - 1]  = 0xFFFFFFFFU
	};

	/* IRQs enabled at NVIC level become GPC wake sources */
	for (uint32_t idx = 0; idx < 8; idx++) {
		wake_mask[idx] = ~(NVIC->ISER[idx]);
	}

	cpu_irq_mask_cfg.cpu_id = CPU_IDX_M7P;
	cpu_irq_mask_cfg.mask_idx = 0;
	cpu_irq_mask_cfg.num_mask = GPC_CMC_IRQ_WAKEUP_MASK_COUNT;

	for (uint8_t val = 0; val < GPC_CMC_IRQ_WAKEUP_MASK_COUNT; val++) {
		cpu_irq_mask_cfg.mask[val] = wake_mask[val];
	}

	scmi_nxp_cpu_set_irq_mask(&cpu_irq_mask_cfg);
}

static void enter_low_power(struct scmi_nxp_cpu_sleep_mode_config *cpu_cfg)
{
	unsigned int key;

	scmi_nxp_cpu_sleep_mode_set(cpu_cfg);
	key = arch_pm_state_set_prepare();
	__DSB();
	__WFI();
	arch_pm_state_set_finish(key);
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	struct scmi_nxp_cpu_sleep_mode_config cpu_cfg = {0};

	pm_state_before();

	switch (state) {
	case PM_STATE_RUNTIME_IDLE:
		cpu_cfg.cpu_id = CPU_IDX_M7P;
		cpu_cfg.sleep_mode = CPU_SLEEP_MODE_WAIT;
		enter_low_power(&cpu_cfg);
		break;
	case PM_STATE_SUSPEND_TO_IDLE:
		cpu_cfg.cpu_id = CPU_IDX_M7P;
		cpu_cfg.sleep_mode = CPU_SLEEP_MODE_STOP;
		enter_low_power(&cpu_cfg);
		break;
	case PM_STATE_STANDBY:
		cpu_cfg.cpu_id = CPU_IDX_M7P;
		cpu_cfg.sleep_mode = CPU_SLEEP_MODE_SUSPEND;
		enter_low_power(&cpu_cfg);
		break;
	default:
		break;
	}
}

/* Handle SOC specific activity after Low Power Mode Exit */
void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);

	struct scmi_nxp_cpu_irq_mask_config cpu_irq_mask_cfg;

	/* Restore scmi cpu wake mask */
	uint32_t wake_mask[GPC_CMC_IRQ_WAKEUP_MASK_COUNT] = {
		[0 ... GPC_CMC_IRQ_WAKEUP_MASK_COUNT - 1] = 0x0U
	};

	cpu_irq_mask_cfg.cpu_id = CPU_IDX_M7P;
	cpu_irq_mask_cfg.mask_idx = 0;
	cpu_irq_mask_cfg.num_mask = GPC_CMC_IRQ_WAKEUP_MASK_COUNT;

	for (uint8_t val = 0; val < GPC_CMC_IRQ_WAKEUP_MASK_COUNT; val++) {
		cpu_irq_mask_cfg.mask[val] = wake_mask[val];
	}

	scmi_nxp_cpu_set_irq_mask(&cpu_irq_mask_cfg);

	struct scmi_nxp_cpu_sleep_mode_config cpu_cfg = {0};
	/* restore M7 core state into ACTIVE. */
	cpu_cfg.cpu_id = CPU_IDX_M7P;
	cpu_cfg.sleep_mode = CPU_SLEEP_MODE_RUN;
	scmi_nxp_cpu_sleep_mode_set(&cpu_cfg);
}

#endif /* CONFIG_PM */
