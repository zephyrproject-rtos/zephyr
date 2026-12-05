/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/toolchain.h>

#include <sl_wifi.h>
#include <sl_si91x_power_manager.h>

#include <siwx91x_nwp.h>

LOG_MODULE_REGISTER(siwx91x_poweroff, CONFIG_SOC_LOG_LEVEL);

/* Prepare the NWP for system poweroff. */
void z_sys_pre_poweroff(void)
{
	sl_wifi_performance_profile_v2_t wifi_profile = {
		.profile = DEEP_SLEEP_WITHOUT_RAM_RETENTION,
	};
	int ret = 0;

	/*
	 * The NWP command requires a round trip over WiseConnect, so issue it
	 * while the scheduler and interrupts are still available.
	 */
	if (k_is_in_isr()) {
		LOG_ERR("NWP commands require thread context");
		k_panic();
		CODE_UNREACHABLE;
	}

	if (!arch_cpu_irqs_are_enabled()) {
		LOG_ERR("NWP commands require interrupts enabled");
		k_panic();
		CODE_UNREACHABLE;
	}

	ret = siwx91x_nwp_apply_power_profile(NULL, &wifi_profile);
	if (ret != 0) {
		LOG_ERR("NWP poweroff request failed: %d", ret);
		k_panic();
		CODE_UNREACHABLE;
	}
}

FUNC_NORETURN void z_sys_poweroff(void)
{
	sl_status_t status;
	const uint8_t *requirement_table = sl_si91x_power_manager_get_requirement_table();

	for (sl_power_state_t ps_req = SL_SI91X_POWER_MANAGER_PS1;
	     ps_req <= SL_SI91X_POWER_MANAGER_PS4; ps_req++) {
		while (requirement_table[ps_req] != 0U) {
			/* all references must be removed to enter poweroff i.e. PS0 state */
			status = sl_si91x_power_manager_remove_ps_requirement(ps_req);
			if (status != SL_STATUS_OK) {
				LOG_ERR("Failed to clear PS%d requirement: 0x%x", ps_req, status);
				k_panic();
				CODE_UNREACHABLE;
			}
		}
	}

	status = sl_si91x_power_manager_add_ps_requirement(SL_SI91X_POWER_MANAGER_PS0);

	/* Only reached if PS0 wasn't entered. */
	LOG_ERR("Failed to request PS0: 0x%x", status);
	k_panic();

	/* z_sys_poweroff() has no error return path and must not return. */
	CODE_UNREACHABLE;
}
