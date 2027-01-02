/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <zephyr/device.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>

#define WAKE_TIMER DT_CHOSEN(zephyr_system_timer_companion)

static struct {
	enum pm_state state;
	uint8_t substate_id;
	bool timer_pending;
} wake;

/*
 * Sample the pending bit before the counter driver handles the alarm.
 * Printing here would keep the console active during the PM transition.
 */
static void on_exit(enum pm_state state, uint8_t substate_id)
{
	wake.state = state;
	wake.substate_id = substate_id;
	wake.timer_pending = k_irq_is_pending(DT_IRQN(WAKE_TIMER));
}

int main(void)
{
	static const struct {
		const char *name;
		struct pm_state_info info;
	} modes[] = {
		{"Wait", PM_STATE_INFO_DT_INIT(DT_NODELABEL(wait))},
		{"Sleep", PM_STATE_INFO_DT_INIT(DT_NODELABEL(sleep))},
		{"Deep Sleep", PM_STATE_INFO_DT_INIT(DT_NODELABEL(deep_sleep))},
	};
	static struct pm_notifier notifier = {
		.report_substate = true,
		.substate_exit = on_exit,
	};
	const struct device *dcdc = DEVICE_DT_GET(DT_NODELABEL(dcdc));
	int32_t run_uv;
	int ret;

	/*
	 * Keep automatic selection disabled for this one-shot demonstration.
	 * Each force request overrides the policy for the next idle entry only.
	 */
	pm_policy_state_all_lock_get();
	if (!device_is_ready(dcdc) || !device_is_ready(DEVICE_DT_GET(WAKE_TIMER))) {
		printk("DCDC or wake timer unavailable\n");
		return 1;
	}

	ret = regulator_get_voltage(dcdc, &run_uv);
	if (ret != 0) {
		printk("Cannot read the Run voltage (%d)\n", ret);
		return 1;
	}

	pm_notifier_register(&notifier);
	ARRAY_FOR_EACH(modes, i) {
		const struct pm_state_info *info = &modes[i].info;
		int32_t restored_uv;

		printk("Run -> %s\n", modes[i].name);
		/* Let the last character leave the UART before requesting standby. */
		k_busy_wait(10000U);

		wake.timer_pending = false;
		if (!pm_state_force(0U, info)) {
			printk("%s unavailable\n", modes[i].name);
			return 1;
		}

		/* The system timer companion owns the VBAT alarm and its wakeup route. */
		k_sleep(K_SECONDS(1));
		if (wake.state != info->state || wake.substate_id != info->substate_id ||
		    !wake.timer_pending) {
			printk("Unexpected wakeup from %s\n", modes[i].name);
			return 1;
		}

		/* This reads the Run target after wakeup, not the voltage during sleep. */
		ret = regulator_get_voltage(dcdc, &restored_uv);
		if (ret != 0 || restored_uv != run_uv) {
			printk("Run voltage check failed after %s (%d)\n", modes[i].name, ret);
			return 1;
		}
		printk("%s -> Run, VBAT LPTMR pending, DCDC %d uV\n", modes[i].name, restored_uv);
	}

	printk("Power mode switch complete\n");
	return 0;
}
