/*
 * Copyright (c) 2024 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_PM_DEVICE_SYSTEM_MANAGED_H_
#define ZEPHYR_SUBSYS_PM_DEVICE_SYSTEM_MANAGED_H_

struct pm_state_info;

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED
bool pm_suspend_devices(const struct pm_state_info *state);
void pm_resume_devices(bool state_entered);

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
bool pm_devices_ready_for_power_loss(const struct pm_state_info *state);
bool pm_device_transition_report_pending(void);
void pm_report_device_transition(void);
#endif
#endif /* CONFIG_PM_DEVICE_SYSTEM_MANAGED */

#endif /* ZEPHYR_SUBSYS_PM_DEVICE_SYSTEM_MANAGED_H_ */
