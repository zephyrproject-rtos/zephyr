/*
 * Copyright (c) 2018 Intel Corporation.
 * Copyright (c) 2021 Nordic Semiconductor ASA.
 * Copyright (c) 2025 HubbleNetwork.
 * Copyright (c) 2025-2026 NXP.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/__assert.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(pm_device, CONFIG_PM_DEVICE_LOG_LEVEL);

#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
#define PM_DOMAIN(_pm) \
	(_pm)->domain
#else
#define PM_DOMAIN(_pm) NULL
#endif

/*
 * Serializes usage and runtime mode changes with the get/put fast paths
 * for devices without the ISR-safe flag.
 */
static struct k_spinlock lock;
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
#ifdef CONFIG_PM_DEVICE_RUNTIME_USE_DEDICATED_WQ
K_KERNEL_STACK_DEFINE(pm_device_runtime_stack, CONFIG_PM_DEVICE_RUNTIME_DEDICATED_WQ_STACK_SIZE);
static struct k_work_q pm_device_runtime_wq;
#endif /* CONFIG_PM_DEVICE_RUNTIME_USE_DEDICATED_WQ */
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */

#define EVENT_STATE_ACTIVE	BIT(PM_DEVICE_STATE_ACTIVE)
#define EVENT_STATE_SUSPENDED	BIT(PM_DEVICE_STATE_SUSPENDED)

#define EVENT_MASK		(EVENT_STATE_ACTIVE | EVENT_STATE_SUSPENDED)

enum runtime_get_type {
	RUNTIME_GET_DEVICE,
	RUNTIME_GET_DOMAIN,
	RUNTIME_GET_DOMAIN_FOR_MODE_SWITCH,
};

static void runtime_acquire_usage(struct pm_device_base *pm, enum runtime_get_type type)
{
	pm->usage++;
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
	if (type != RUNTIME_GET_DEVICE) {
		atomic_inc(&pm->child_refs);
	}
#else
	ARG_UNUSED(type);
#endif
}

static void runtime_drop_child_ref(struct pm_device_base *pm)
{
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
	__ASSERT_NO_MSG(atomic_get(&pm->child_refs) > 0);
	atomic_dec(&pm->child_refs);
#else
	ARG_UNUSED(pm);
#endif
}

static bool runtime_has_child_refs(const struct pm_device_base *pm)
{
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
	return atomic_get(&pm->child_refs) > 0;
#else
	ARG_UNUSED(pm);
	return false;
#endif
}

/* Increment the usage counter of a device under the global lock. */
static void runtime_usecount_inc(struct pm_device *pm)
{
	__ASSERT_NO_MSG(pm != NULL);

	K_SPINLOCK(&lock) {
		pm->base.usage++;
	}
}

static bool runtime_undo_get(struct pm_device *pm, enum runtime_get_type type)
{
	bool last;

	__ASSERT_NO_MSG(pm != NULL);

	K_SPINLOCK(&lock) {
		pm->base.usage--;
		last = pm->base.usage == 0U;
		if (type != RUNTIME_GET_DEVICE) {
			runtime_drop_child_ref(&pm->base);
		}
	}

	return last;
}

static bool runtime_has_users(const struct pm_device_base *pm)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	bool in_use = pm->usage != 0U;

	k_spin_unlock(&lock, key);
	return in_use;
}

/*
 * Complete a put under the global lock if runtime PM is disabled or other
 * references remain. Last-user handling needs the per-device semaphore.
 *
 * @param consumed Set to true if a usage reference was released; may be NULL.
 *
 * @retval true If the put is complete.
 * @retval false If the put needs the slow path.
 */
static bool runtime_usage_put_fast(struct pm_device *pm, bool *consumed)
{
	bool complete = false;

	__ASSERT_NO_MSG(pm != NULL);

	K_SPINLOCK(&lock) {
		if (!atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
			complete = true;
		} else if (pm->base.usage > 1U) {
			pm->base.usage--;
			if (consumed != NULL) {
				*consumed = true;
			}
			complete = true;
		}
	}

	return complete;
}

/*
 * Release one usage reference under the global lock, with the per-device
 * semaphore held by the caller.
 *
 * @retval 1 If this was the last reference.
 * @retval 0 If other references remain and nothing else has to be done.
 * @retval -EALREADY If the usage counter was already zero.
 */
static int runtime_usage_put(struct pm_device *pm)
{
	int ret = 0;

	__ASSERT_NO_MSG(pm != NULL);
	/* Caller must hold the per-device semaphore, except in pre-kernel
	 * mode where it is never taken (single-threaded boot).
	 */
	__ASSERT(k_is_pre_kernel() || (k_sem_count_get(&pm->lock) == 0),
		 "pm lock not owned");

	K_SPINLOCK(&lock) {
		if (pm->base.usage == 0U) {
			ret = -EALREADY;
		} else {
			pm->base.usage--;
			ret = (pm->base.usage == 0U) ? 1 : 0;
		}
	}

	return ret;
}

/* The public get API reports zero for both successful outcomes. */
enum runtime_get_result {
	RUNTIME_GET_NOOP,
	RUNTIME_GET_ACQUIRED,
};

static int runtime_get(const struct device *dev, enum runtime_get_type type);
static int runtime_put(const struct device *dev, bool mode_switch, bool *consumed);

static bool runtime_domain_lock_compatible(const struct pm_device_base *pm,
					   const struct device *domain)
{
	return !atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_ISR_SAFE) ||
	       (domain->pm_base != NULL &&
		atomic_test_bit(&domain->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE));
}

static bool runtime_domain_ready(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;

	return pm->state != PM_DEVICE_STATE_OFF && pm_device_is_powered(dev) &&
	       !atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_TURN_ON_FAILED);
}

static int runtime_release_domain(const struct device *dev, bool rollback)
{
	struct pm_device_base *pm = dev->pm_base;
	const struct device *domain = PM_DOMAIN(pm);
	int ret;

	if (!atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED)) {
		return 0;
	}
	if (domain == NULL) {
		ret = -ENODEV;
	} else if (!runtime_domain_lock_compatible(pm, domain)) {
		ret = -EWOULDBLOCK;
	} else {
		bool consumed;

		ret = runtime_put(domain, rollback, &consumed);
		/* Releasing an ancestor can fail after this domain consumed its reference. */
		if (consumed) {
			runtime_drop_child_ref(domain->pm_base);
			atomic_clear_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED);
			return ret;
		}
	}
	if (ret < 0) {
		LOG_ERR("%s: failed to release power domain (%d)", dev->name, ret);
	}

	return ret;
}

static int runtime_claim_domain(const struct device *dev, const struct device *domain,
				bool mode_switch)
{
	struct pm_device_base *pm = dev->pm_base;
	int ret;

	if (mode_switch && !pm_device_runtime_is_enabled(domain)) {
		return domain->pm_base != NULL && runtime_domain_ready(dev) ? 0 : -EAGAIN;
	}

	if (!runtime_domain_lock_compatible(pm, domain)) {
		return -EWOULDBLOCK;
	}
	ret = runtime_get(domain, mode_switch ? RUNTIME_GET_DOMAIN_FOR_MODE_SWITCH :
					      RUNTIME_GET_DOMAIN);
	if (ret < 0) {
		return ret;
	}
	if (ret == RUNTIME_GET_NOOP) {
		return atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_TURN_ON_FAILED) ? -EAGAIN : 0;
	}

	atomic_set_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED);
	if (mode_switch ? !runtime_domain_ready(dev) :
			  atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_TURN_ON_FAILED)) {
		(void)runtime_release_domain(dev, true);
		return -EAGAIN;
	}

	return 0;
}

static int runtime_mode_suspend(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;
	bool was_active = pm->state == PM_DEVICE_STATE_ACTIVE;
	int ret;

	if (pm->state == PM_DEVICE_STATE_SUSPENDING) {
		return -EBUSY;
	}
	if (was_active) {
		ret = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
		if (ret < 0) {
			return ret;
		}
	}

	ret = runtime_release_domain(dev, true);
	if (ret < 0 && was_active && pm->state == PM_DEVICE_STATE_SUSPENDED &&
	    runtime_domain_ready(dev)) {
		int err = pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);

		if (err < 0) {
			LOG_ERR("%s: failed to roll back suspend (%d)", dev->name, err);
		}
	}

	return ret;
}

static int runtime_recover_domain_claim(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;
	int ret;

	if (!atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED) || runtime_domain_ready(dev)) {
		return 0;
	}

	if (runtime_has_users(pm)) {
		return -EAGAIN;
	}

	/* Release the unusable claim before trying to power the device back on. */
	ret = runtime_release_domain(dev, true);
	if (ret < 0) {
		return ret;
	}

	return runtime_claim_domain(dev, PM_DOMAIN(pm), true);
}

/**
 * @brief Suspend a device
 *
 * @note Asynchronous operations are not supported when in pre-kernel mode. In
 * this case, the async flag will be always forced to be false, and so the
 * function will be blocking.
 *
 * @pre_kernel_ok
 *
 * @param dev Device instance.
 * @param async Perform operation asynchronously.
 * @param delay Period to delay the asynchronous operation.
 * @param mode_switch Retain the reference on a domain release failure.
 * @param consumed Optional result for synchronous puts, set to true if the
 * usage decrement was not rolled back.
 *
 * @retval 0 If device has been suspended or queued for suspend.
 * @retval -EALREADY If there is no usage reference to release.
 * @retval -EBUSY If the device is busy.
 * @retval -errno Other negative errno, result of the action callback.
 */
static int runtime_suspend(const struct device *dev, bool async,
			   k_timeout_t delay, bool mode_switch, bool *consumed)
{
	int ret = 0;
	struct pm_device *pm = dev->pm;

	if (runtime_usage_put_fast(pm, consumed)) {
		return 0;
	}

	if (k_is_pre_kernel()) {
		async = false;
	} else {
		ret = k_sem_take(&pm->lock, k_is_in_isr() ? K_NO_WAIT : K_FOREVER);
		if (ret < 0) {
			return -EBUSY;
		}
	}

	if (!pm_device_runtime_is_enabled(dev)) {
		goto unlock;
	}

	ret = runtime_usage_put(pm);
	if (ret < 0) {
		LOG_WRN("Unbalanced suspend: %s", dev->name);
		goto unlock;
	}
	if (ret == 0) {
		goto finish;
	}
	ret = 0;

	if (mode_switch) {
		ret = runtime_mode_suspend(dev);
		goto finish;
	}

	if (async) {
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
		if (pm->base.state == PM_DEVICE_STATE_SUSPENDED) {
			if (!atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_PD_CLAIMED)) {
				goto unlock;
			}
			atomic_set_bit(&pm->base.flags, PM_DEVICE_FLAG_ASYNC_ALREADY_SUSPENDED);
		}
		pm->base.state = PM_DEVICE_STATE_SUSPENDING;
#ifdef CONFIG_PM_DEVICE_RUNTIME_USE_SYSTEM_WQ
		(void)k_work_schedule(&pm->work, delay);
#else
		(void)k_work_schedule_for_queue(&pm_device_runtime_wq, &pm->work, delay);
#endif /* CONFIG_PM_DEVICE_RUNTIME_USE_SYSTEM_WQ */
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */
		goto unlock;
	}

	if (pm->base.state != PM_DEVICE_STATE_SUSPENDED) {
		ret = pm->base.action_cb(pm->dev, PM_DEVICE_ACTION_SUSPEND);
		if (ret < 0) {
			goto finish;
		}
		pm->base.state = PM_DEVICE_STATE_SUSPENDED;
	}

	(void)runtime_release_domain(dev, false);

finish:
	if (ret < 0) {
		runtime_usecount_inc(pm);
	} else if (consumed != NULL) {
		*consumed = true;
	}

unlock:
	if (!k_is_pre_kernel()) {
		k_sem_give(&pm->lock);
	}

	return ret;
}

#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
static bool runtime_cancel_suspend(struct pm_device *pm)
{
	bool already_suspended;

	if ((k_work_cancel_delayable(&pm->work) & K_WORK_RUNNING) != 0) {
		return false;
	}

	already_suspended = atomic_test_and_clear_bit(&pm->base.flags,
						     PM_DEVICE_FLAG_ASYNC_ALREADY_SUSPENDED);
	pm->base.state = already_suspended ? PM_DEVICE_STATE_SUSPENDED : PM_DEVICE_STATE_ACTIVE;
	return true;
}

static void runtime_wait_for_suspend(struct pm_device *pm)
{
	k_event_clear(&pm->event, EVENT_MASK);
	k_sem_give(&pm->lock);
	k_event_wait(&pm->event, EVENT_MASK, false, K_FOREVER);
	(void)k_sem_take(&pm->lock, K_FOREVER);
}

static void runtime_suspend_work(struct k_work *work)
{
	int ret = 0;
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pm_device *pm = CONTAINER_OF(dwork, struct pm_device, work);
	bool release_domain = false;

	if (!atomic_test_and_clear_bit(&pm->base.flags, PM_DEVICE_FLAG_ASYNC_ALREADY_SUSPENDED)) {
		ret = pm->base.action_cb(pm->dev, PM_DEVICE_ACTION_SUSPEND);
	}

	(void)k_sem_take(&pm->lock, K_FOREVER);
	if (ret < 0) {
		runtime_usecount_inc(pm);
		pm->base.state = PM_DEVICE_STATE_ACTIVE;
	} else {
		pm->base.state = PM_DEVICE_STATE_SUSPENDED;
		release_domain = (pm->base.usage == 0U) &&
				 atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_PD_CLAIMED);
	}
	k_event_set(&pm->event, BIT(pm->base.state));

	/*
	 * On async put, we have to suspend the domain when the device
	 * finishes its operation, unless a get arrived while the suspend was
	 * running and restored the device usage.
	 */
	if (release_domain) {
		(void)runtime_release_domain(pm->dev, false);
	}
	k_sem_give(&pm->lock);

	__ASSERT(ret == 0, "Could not suspend device (%d)", ret);
}
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */

static int get_sync_locked(const struct device *dev, enum runtime_get_type type)
{
	int ret;
	struct pm_device_isr *pm = dev->pm_isr;

	/* A failed rollback can leave a suspended device with existing users. */
	if (pm->base.usage == 0U || pm->base.state != PM_DEVICE_STATE_ACTIVE) {
		ret = runtime_recover_domain_claim(dev);
		if (ret < 0) {
			return ret;
		}

		if (!atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_PD_CLAIMED)) {
			const struct device *domain = PM_DOMAIN(&pm->base);

			if (domain != NULL) {
				ret = runtime_claim_domain(
					dev, domain, type == RUNTIME_GET_DOMAIN_FOR_MODE_SWITCH);
				if (ret < 0) {
					return ret;
				}
			}
		}

		ret = pm->base.action_cb(dev, PM_DEVICE_ACTION_RESUME);
		if (ret < 0) {
			if (pm->base.usage == 0U) {
				(void)runtime_release_domain(dev, true);
			}
			return ret;
		}
		pm->base.state = PM_DEVICE_STATE_ACTIVE;
	}

	runtime_acquire_usage(&pm->base, type);

	return RUNTIME_GET_ACQUIRED;
}

static int runtime_get(const struct device *dev, enum runtime_get_type type)
{
	bool mode_switch = type == RUNTIME_GET_DOMAIN_FOR_MODE_SWITCH;
	int disabled_ret = mode_switch ? -EAGAIN : RUNTIME_GET_NOOP;
	int ret = 0;
	struct pm_device *pm = dev->pm;

	if (pm == NULL) {
		return disabled_ret;
	}

	SYS_PORT_TRACING_FUNC_ENTER(pm, device_runtime_get, dev);

	/*
	 * Early return if device runtime is not enabled.
	 */
	if (!atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
		ret = disabled_ret;
		goto end;
	}

	if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE)) {
		struct pm_device_isr *pm_sync = dev->pm_isr;
		k_spinlock_key_t k = k_spin_lock(&pm_sync->lock);

		ret = pm_device_runtime_is_enabled(dev) ? get_sync_locked(dev, type) : disabled_ret;
		k_spin_unlock(&pm_sync->lock, k);
		goto end;
	}

	if (!k_is_pre_kernel()) {
		bool early_exit = false;

		K_SPINLOCK(&lock) {
			if (!pm_device_runtime_is_enabled(dev)) {
				ret = disabled_ret;
				early_exit = true;
			} else if (pm->base.usage > 0U &&
				   pm->base.state == PM_DEVICE_STATE_ACTIVE) {
				runtime_acquire_usage(&pm->base, type);
				ret = RUNTIME_GET_ACQUIRED;
				early_exit = true;
			}
		}

		if (early_exit == true) {
			goto end;
		}

		ret = k_sem_take(&pm->lock, k_is_in_isr() ? K_NO_WAIT : K_FOREVER);
		if (ret < 0) {
			ret = -EWOULDBLOCK;
			goto end;
		}
	}

	if (!pm_device_runtime_is_enabled(dev)) {
		ret = disabled_ret;
		goto unlock;
	}

	if (k_is_in_isr() && (pm->base.state == PM_DEVICE_STATE_SUSPENDING)) {
		ret = -EWOULDBLOCK;
		goto unlock;
	}

	/*
	 * If the device is under a power domain, the domain has to be get
	 * first.
	 */
	const struct device *domain = PM_DOMAIN(&pm->base);

	if (domain != NULL) {
		ret = runtime_recover_domain_claim(dev);
		if (ret < 0) {
			goto unlock;
		}
	}

	if (domain != NULL && !atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_CLAIMED)) {
		ret = runtime_claim_domain(dev, domain, mode_switch);
		if (ret < 0) {
			goto unlock;
		}
	}

	K_SPINLOCK(&lock) {
		runtime_acquire_usage(&pm->base, type);
	}
	ret = RUNTIME_GET_ACQUIRED;

#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
	/*
	 * Check if the device has a pending suspend operation (not started
	 * yet) and cancel it. This way we avoid unnecessary operations because
	 * the device is actually active.
	 */
	if (pm->base.state == PM_DEVICE_STATE_SUSPENDING && runtime_cancel_suspend(pm) &&
	    pm->base.state == PM_DEVICE_STATE_ACTIVE) {
		goto unlock;
	}

	if (!k_is_pre_kernel()) {
		/*
		 * If the device is already suspending there is
		 * nothing else we can do but wait until it finishes.
		 */
		while (pm->base.state == PM_DEVICE_STATE_SUSPENDING) {
			runtime_wait_for_suspend(pm);
			if (!pm_device_runtime_is_enabled(dev)) {
				ret = disabled_ret;
				goto unlock;
			}
		}
	}
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */

	if ((pm->base.usage > 1U) && (pm->base.state == PM_DEVICE_STATE_ACTIVE)) {
		goto unlock;
	}

	ret = pm->base.action_cb(pm->dev, PM_DEVICE_ACTION_RESUME);
	if (ret < 0) {
		if (runtime_undo_get(pm, type)) {
			(void)runtime_release_domain(dev, true);
		}
		goto unlock;
	}

	pm->base.state = PM_DEVICE_STATE_ACTIVE;
	ret = RUNTIME_GET_ACQUIRED;

unlock:
	if (!k_is_pre_kernel()) {
		k_sem_give(&pm->lock);
	}

end:
	SYS_PORT_TRACING_FUNC_EXIT(pm, device_runtime_get, dev, ret < 0 ? ret : 0);

	return ret;
}

int pm_device_runtime_get(const struct device *dev)
{
	int ret = runtime_get(dev, RUNTIME_GET_DEVICE);

	return ret < 0 ? ret : 0;
}

static int put_sync_locked(const struct device *dev, bool mode_switch, bool *consumed)
{
	int ret = 0;
	struct pm_device_isr *pm = dev->pm_isr;

	if (!pm_device_runtime_is_enabled(dev)) {
		return 0;
	}

	if (pm->base.usage == 0U) {
		return -EALREADY;
	}

	pm->base.usage--;
	if (pm->base.usage == 0U) {
		if (mode_switch) {
			ret = runtime_mode_suspend(dev);
		} else if (pm->base.state != PM_DEVICE_STATE_SUSPENDED) {
			ret = pm->base.action_cb(dev, PM_DEVICE_ACTION_SUSPEND);
			if (ret >= 0) {
				pm->base.state = PM_DEVICE_STATE_SUSPENDED;
			}
		}

		if (ret < 0) {
			pm->base.usage++;
			return ret;
		}

		if (!mode_switch) {
			ret = runtime_release_domain(dev, false);
		}
	}

	if (consumed != NULL) {
		*consumed = true;
	}
	return ret;
}

static int runtime_put(const struct device *dev, bool mode_switch, bool *consumed)
{
	int ret;

	if (consumed != NULL) {
		*consumed = false;
	}
	if (dev->pm_base == NULL) {
		return 0;
	}

	SYS_PORT_TRACING_FUNC_ENTER(pm, device_runtime_put, dev);

	/*
	 * Early return if device runtime is not enabled.
	 */
	if (!atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
		ret = 0;
	} else if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE)) {
		struct pm_device_isr *pm_sync = dev->pm_isr;
		k_spinlock_key_t k = k_spin_lock(&pm_sync->lock);

		ret = put_sync_locked(dev, mode_switch, consumed);

		k_spin_unlock(&pm_sync->lock, k);
	} else {
		ret = runtime_suspend(dev, false, K_NO_WAIT, mode_switch, consumed);
	}
	SYS_PORT_TRACING_FUNC_EXIT(pm, device_runtime_put, dev, ret);

	return ret;
}

int pm_device_runtime_put(const struct device *dev)
{
	return runtime_put(dev, false, NULL);
}

int pm_device_runtime_put_async(const struct device *dev, k_timeout_t delay)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
	int ret;

	if (dev->pm_base == NULL) {
		return 0;
	}

	SYS_PORT_TRACING_FUNC_ENTER(pm, device_runtime_put_async, dev, delay);

	/*
	 * Early return if device runtime is not enabled.
	 */
	if (!atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
		ret = 0;
	} else if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE)) {
		struct pm_device_isr *pm_sync = dev->pm_isr;
		k_spinlock_key_t k = k_spin_lock(&pm_sync->lock);

		ret = put_sync_locked(dev, false, NULL);

		k_spin_unlock(&pm_sync->lock, k);
	} else {
		ret = runtime_suspend(dev, true, delay, false, NULL);
	}
	SYS_PORT_TRACING_FUNC_EXIT(pm, device_runtime_put_async, dev, delay, ret);

	return ret;
#else
	LOG_WRN("Function not available");
	return -ENOSYS;
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */
}

__boot_func
int pm_device_runtime_auto_enable(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;

	if (!pm) {
		return 0;
	}

	if (!IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE) &&
	    !atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_RUNTIME_AUTO)) {
		return 0;
	}

	return pm_device_runtime_enable(dev);
}

static int runtime_enable_locked(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;
	int ret;

	if (pm_device_runtime_is_enabled(dev)) {
		return 0;
	}

	ret = runtime_mode_suspend(dev);
	if (ret < 0) {
		return ret;
	}

	K_SPINLOCK(&lock) {
		pm->usage = 0U;
		atomic_set_bit(&pm->flags, PM_DEVICE_FLAG_RUNTIME_ENABLED);
	}
	return 0;
}

int pm_device_runtime_enable(const struct device *dev)
{
	int ret = 0;
	struct pm_device *pm = dev->pm;

	SYS_PORT_TRACING_FUNC_ENTER(pm, device_runtime_enable, dev);

	if (pm == NULL) {
		ret = -ENOTSUP;
		goto end;
	}

	if (atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
		goto end;
	}

	if (pm_device_is_busy(dev)) {
		ret = -EBUSY;
		goto end;
	}

	if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE)) {
		struct pm_device_isr *pm_sync = dev->pm_isr;

		K_SPINLOCK(&pm_sync->lock) {
			ret = runtime_enable_locked(dev);
		}
		goto end;
	}

	if (!k_is_pre_kernel()) {
		(void)k_sem_take(&pm->lock, K_FOREVER);
	}

	/* lazy init of PM fields */
	if (pm->dev == NULL) {
		pm->dev = dev;
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
		k_work_init_delayable(&pm->work, runtime_suspend_work);
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */
	}

	ret = runtime_enable_locked(dev);

	if (!k_is_pre_kernel()) {
		k_sem_give(&pm->lock);
	}

end:
	SYS_PORT_TRACING_FUNC_EXIT(pm, device_runtime_enable, dev, ret);
	return ret;
}

static int runtime_disable_locked(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;
	const struct device *domain = PM_DOMAIN(pm);
	bool new_claim = false;
	int ret;

	if (!pm_device_runtime_is_enabled(dev)) {
		return 0;
	}

	if (runtime_has_child_refs(pm)) {
		return -EBUSY;
	}

	ret = runtime_recover_domain_claim(dev);
	if (ret < 0) {
		return ret;
	}
	if (domain != NULL && pm_device_runtime_is_enabled(domain) &&
	    !atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED)) {
		ret = runtime_claim_domain(dev, domain, true);
		if (ret < 0) {
			return ret;
		}
		new_claim = atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_PD_CLAIMED);
	}

	if (pm->state == PM_DEVICE_STATE_SUSPENDED) {
		ret = pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);
		if (ret < 0) {
			if (new_claim || !runtime_has_users(pm)) {
				(void)runtime_release_domain(dev, true);
			}
			return ret;
		}
	}

	/* Serialize the mode change with new references from the get fast path. */
	ret = 0;
	K_SPINLOCK(&lock) {
		if (runtime_has_child_refs(pm)) {
			ret = -EBUSY;
		} else {
			atomic_clear_bit(&pm->flags, PM_DEVICE_FLAG_RUNTIME_ENABLED);
		}
	}
	return ret;
}

int pm_device_runtime_disable(const struct device *dev)
{
	int ret = 0;
	struct pm_device *pm = dev->pm;

	SYS_PORT_TRACING_FUNC_ENTER(pm, device_runtime_disable, dev);

	if (pm == NULL) {
		ret = -ENOTSUP;
		goto end;
	}

	if (!atomic_test_bit(&pm->base.flags, PM_DEVICE_FLAG_RUNTIME_ENABLED)) {
		goto end;
	}

	if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_ISR_SAFE)) {
		struct pm_device_isr *pm_sync = dev->pm_isr;

		K_SPINLOCK(&pm_sync->lock) {
			ret = runtime_disable_locked(dev);
		}
		goto end;
	}

	if (!k_is_pre_kernel()) {
		(void)k_sem_take(&pm->lock, K_FOREVER);
#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
		while (pm->base.state == PM_DEVICE_STATE_SUSPENDING) {
			if (runtime_cancel_suspend(pm)) {
				break;
			}
			runtime_wait_for_suspend(pm);
		}
#endif
	}

	ret = runtime_disable_locked(dev);

	if (!k_is_pre_kernel()) {
		k_sem_give(&pm->lock);
	}

end:
	SYS_PORT_TRACING_FUNC_EXIT(pm, device_runtime_disable, dev, ret);

	return ret;
}

bool pm_device_runtime_is_enabled(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;

	return pm && atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_RUNTIME_ENABLED);
}

int pm_device_runtime_usage(const struct device *dev)
{
	if (!pm_device_runtime_is_enabled(dev)) {
		return -ENOTSUP;
	}

	return dev->pm_base->usage;
}

#ifdef CONFIG_PM_DEVICE_RUNTIME_ASYNC
#ifdef CONFIG_PM_DEVICE_RUNTIME_USE_DEDICATED_WQ

static int pm_device_runtime_wq_init(void)
{
	const struct k_work_queue_config cfg = {.name = "PM DEVICE RUNTIME WQ"};

	k_work_queue_init(&pm_device_runtime_wq);

	k_work_queue_start(&pm_device_runtime_wq, pm_device_runtime_stack,
			   K_KERNEL_STACK_SIZEOF(pm_device_runtime_stack),
			   CONFIG_PM_DEVICE_RUNTIME_DEDICATED_WQ_PRIO, &cfg);

	return 0;
}

SYS_INIT(pm_device_runtime_wq_init, POST_KERNEL,
	CONFIG_PM_DEVICE_RUNTIME_DEDICATED_WQ_INIT_PRIO);

#endif /* CONFIG_PM_DEVICE_RUNTIME_USE_DEDICATED_WQ */
#endif /* CONFIG_PM_DEVICE_RUNTIME_ASYNC */
