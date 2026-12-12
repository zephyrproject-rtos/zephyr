/*
 * Copyright (c) 2012-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the Power Management API.
 * @ingroup subsys_pm
 */

#ifndef ZEPHYR_INCLUDE_PM_PM_H_
#define ZEPHYR_INCLUDE_PM_PM_H_

#include <zephyr/types.h>
#include <zephyr/sys/slist.h>
#include <zephyr/pm/state.h>
#include <zephyr/toolchain.h>
#include <errno.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief System and device power management
 * @defgroup subsys_pm Power Management (PM)
 * @since 1.2
 * @ingroup os_services
 * @{
 * @}
 */

/**
 * @brief System Power Management API
 * @defgroup subsys_pm_sys System
 * @since 1.2
 * @version 1.0.0
 * @ingroup subsys_pm
 * @{
 */

/**
 * Power management notifier struct
 *
 * This struct contains callbacks that are called when the target enters and
 * exits power states.
 *
 * As currently implemented the entry callback is invoked when
 * transitioning from PM_STATE_ACTIVE to another state, and the exit
 * callback is invoked when transitioning from a non-active state to
 * PM_STATE_ACTIVE. This behavior may change in the future.
 *
 * @note These callbacks can be called from the ISR of the event
 *       that caused the kernel exit from idling.
 *
 * @note If the selected state uses system-managed device PM, entry callbacks
 *       run after the device suspend sweep. Any hardware access in an entry
 *       callback requires the device and its suppliers to be available.
 *       The PM core does not resume them for the callback.
 *
 * @note It is not allowed to call @ref pm_notifier_unregister or
 *       @ref pm_notifier_register from these callbacks because they are called
 *       with the spin locked in those functions.
 */
struct pm_notifier {
	sys_snode_t _node;
	/**
	 * Callbacks to be invoked on power state entry and exit. Set either
	 * the plain variants or the substate reporting ones, and select
	 * between them with the report_substate field.
	 */
	union {
		struct {
			/**
			 * Application defined function for doing any target specific operations
			 * for power state entry.
			 */
			void (*state_entry)(enum pm_state state);
			/**
			 * Application defined function for doing any target specific operations
			 * for power state exit.
			 */
			void (*state_exit)(enum pm_state state);
		};
		struct {
			/**
			 * Application defined function for doing any target specific operations
			 * for power state entry. Reports the substate id additionally.
			 */
			void (*substate_entry)(enum pm_state state, uint8_t substate_id);
			/**
			 * Application defined function for doing any target specific operations
			 * for power state exit. Reports the substate id additionally.
			 */
			void (*substate_exit)(enum pm_state state, uint8_t substate_id);
		};
	};
	/**
	 * True if the substate reporting callbacks are set. False, the default
	 * for backwards compatibility, selects the callbacks that do not report
	 * the substate id.
	 */
	bool report_substate;
};

#if defined(CONFIG_PM) || defined(__DOXYGEN__)
/**
 * @brief Force usage of given power state.
 *
 * This function overrides decision made by PM policy forcing
 * usage of given power state upon next entry of the idle thread.
 *
 * @note This function can only run in thread context
 *
 * @param cpu CPU index.
 * @param info Power state which should be used in the ongoing
 *	suspend operation.
 */
bool pm_state_force(uint8_t cpu, const struct pm_state_info *info);

/**
 * @brief Register a power management notifier
 *
 * Register the given notifier from the power management notification
 * list.
 *
 * @param notifier pm_notifier object to be registered.
 */
void pm_notifier_register(struct pm_notifier *notifier);

/**
 * @brief Unregister a power management notifier
 *
 * Remove the given notifier from the power management notification
 * list. After that this object callbacks will not be called.
 *
 * @param notifier pm_notifier object to be unregistered.
 *
 * @return 0 on success, negative errno value on failure.
 */
int pm_notifier_unregister(struct pm_notifier *notifier);

/**
 * @brief Gets the next power state that will be used.
 *
 * This function returns the next power state that will be used by the
 * SoC.
 *
 * @param cpu CPU index.
 *
 * @return Next pm_state_info that will be used.
 */
const struct pm_state_info *pm_state_next_get(uint8_t cpu);

/**
 * @brief Notify exit from kernel sleep.
 *
 * This function would notify exit from kernel idling if a corresponding
 * pm_system_suspend() notification was handled and did not return
 * PM_STATE_ACTIVE.
 *
 * This function should be called from the ISR context of the event
 * that caused the exit from kernel idling.
 *
 * This is required for cpu power states that would require
 * interrupts to be enabled while entering low power states. e.g. C1 in x86. In
 * those cases, the ISR would be invoked immediately after the event wakes up
 * the CPU, before code following the CPU wait, gets a chance to execute. This
 * can be ignored if no operation needs to be done at the wake event
 * notification.
 */
void pm_system_resume(void);

/**
 * @}
 */

/**
 * @brief System Power Management Hooks
 * @defgroup subsys_pm_sys_hooks Hooks
 * @ingroup subsys_pm_sys
 * @{
 */

/**
 * @brief Put processor into a power state.
 *
 * This function implements the SoC specific details necessary
 * to put the processor into available power states. Implementations that select
 * CONFIG_PM_STATE_SET_IRQ_UNLOCKED may still follow the legacy behavior of
 * unmasking interrupts from this hook. Other implementations must not unmask
 * interrupts or otherwise dispatch pending wake-source ISRs from this hook.
 * Architecture helpers may adjust interrupt state immediately around the
 * low-power instruction, but the kernel idle path restores the original
 * interrupt state after PM resume housekeeping is complete.
 *
 * @note When system PM keeps interrupts locked across resume, the locked-resume
 *       ordering guarantee covers only interrupts that arch_irq_lock() can mask.
 *       A zero-latency interrupt (IRQ_ZERO_LATENCY) is outside this ordering and
 *       must be PM-wake-safe, or its interrupt source must be masked or disabled
 *       while the system state does not allow the ISR to execute.
 *
 * @param state Power state.
 * @param substate_id Power substate id.
 */
void pm_state_set(enum pm_state state, uint8_t substate_id);

/**
 * @brief Attempt to enter a power state and report the outcome.
 *
 * Platforms with @kconfig{CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS}
 * implement this hook instead of @ref pm_state_set. Interrupt dispatch
 * must stay locked until system PM has completed recovery.
 *
 * A successful return means entry completed and each domain mapped to the
 * selected state and substate lost context and has power again. On failure,
 * the hook must undo its entry changes before returning, with no loss of
 * device context. The core will unwind device suspension and balance the
 * state notifications, but will not run the SoC exit hook on failure.
 *
 * @param state Power state.
 * @param substate_id Power substate id.
 *
 * @retval 0 The system entered and returned from the power state.
 * @retval -errno The system did not enter the state.
 */
int pm_state_set_with_result(enum pm_state state, uint8_t substate_id);

/**
 * @brief Do any SoC or architecture specific post ops after sleep state exits.
 *
 * This function is a place holder to do any operations that may be needed after
 * a sleep state exits. By default, it is called after system-managed devices
 * have been resumed, before PM exit notifications and system clock idle-exit
 * accounting, and while interrupts are still locked.
 *
 * With CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME, this hook runs before system clock
 * idle-exit accounting and system-managed device resume. Platforms enabling
 * this experimental sequence must ensure this hook does not depend on devices
 * having been resumed, for example when releasing I/O retention or isolation.
 *
 * Implementations that do not select CONFIG_PM_STATE_SET_IRQ_UNLOCKED must use
 * this hook for hardware resume operations only. They must not unmask interrupts
 * or otherwise dispatch pending wake-source ISRs from this hook; the kernel idle
 * path restores the original interrupt state after PM resume housekeeping is
 * complete.
 *
 * @note The system timer has not been restarted when this hook runs in either
 *       sequence. If the low-power state stopped it, code that waits on that
 *       timer, such as a timer-based k_busy_wait(), may never return.
 *
 * @note As with @ref pm_state_set, when system PM keeps interrupts locked
 *       across resume, this ordering covers only interrupts that
 *       arch_irq_lock() can mask. A zero-latency interrupt (IRQ_ZERO_LATENCY)
 *       may run during the resume window before this hook completes and must be
 *       PM-wake-safe (see @ref pm_state_set).
 *
 * @param state Power state.
 * @param substate_id Power substate id.
 */
void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id);

/**
 * @}
 */

#else /* CONFIG_PM */

static inline void pm_notifier_register(struct pm_notifier *notifier)
{
	ARG_UNUSED(notifier);
}

static inline int pm_notifier_unregister(struct pm_notifier *notifier)
{
	ARG_UNUSED(notifier);

	return -ENOSYS;
}

static inline const struct pm_state_info *pm_state_next_get(uint8_t cpu)
{
	ARG_UNUSED(cpu);

	return NULL;
}

static inline void pm_system_resume(void)
{
}

#endif /* CONFIG_PM */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_PM_PM_H_ */
