/*
 * Copyright (c) 2024 A Labs GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#ifdef CONFIG_PM
#include <zephyr/pm/policy.h>
#endif

int main(void)
{
#ifdef CONFIG_PM
	/* Keep the console alive: prevent the PM policy from entering deep
	 * sleep states that gate the UART clock. The application (e.g. the
	 * lp shell command) releases the locks when low power is desired.
	 */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif

	return 0;
}
