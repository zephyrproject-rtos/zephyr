/* future.h - Bluetooth host completion future */

/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_HOST_FUTURE_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_HOST_FUTURE_H_

#include <stdbool.h>

#include <zephyr/kernel.h>

/** @brief One-shot, caller-owned completion object for asynchronous operations.
 *
 *  A future is built on a semaphore rather than a k_poll_signal, so it does
 *  not need @kconfig{CONFIG_POLL}. When k_poll() is available, a caller can
 *  still wait for a future together with other objects, using a
 *  @c K_POLL_TYPE_SEM_AVAILABLE event on @ref sem.
 *
 *  Lifecycle: the caller initializes the future with bt_future_init() and
 *  hands it to an asynchronous operation, which resolves it exactly once with
 *  bt_future_complete(). The caller collects the completion with
 *  bt_future_wait() (or checks for it with bt_future_is_done()). The future
 *  must remain valid until one of them has found it resolved.
 *
 *  The wait status and the operation result are kept apart on purpose:
 *  bt_future_wait() only reports whether the future was resolved within the
 *  given timeout, while the operation result passed to bt_future_complete()
 *  is stored in @ref result, which is only valid once the future has been
 *  resolved. A wait timeout can therefore never be mistaken for an operation
 *  result.
 */
struct bt_future {
	/** Completion semaphore. Given (once) when the future is resolved. */
	struct k_sem sem;

	/** Operation result, valid once the future has been resolved. Its
	 *  meaning is defined by the operation that resolves the future.
	 */
	int result;
};

/* The functions are static inline because each one is only a few lines
 * around the semaphore, and the future has no source file.
 */

/** @brief Initialize a future to the unresolved state.
 *
 *  @param f Future to initialize.
 */
static inline void bt_future_init(struct bt_future *f)
{
	/* Cannot fail: the initial count and the limit are valid */
	(void)k_sem_init(&f->sem, 0U, 1U);
	f->result = 0;
}

/** @brief Wait for a future to be resolved.
 *
 *  Only the wait status is returned. Once this function returns 0, the
 *  operation result is available in @ref bt_future.result.
 *
 *  @param f       Future to wait on.
 *  @param timeout How long to wait for the future to be resolved.
 *
 *  @retval 0       The future has been resolved.
 *  @retval -EAGAIN The future was not resolved within @p timeout.
 */
static inline int bt_future_wait(struct bt_future *f, k_timeout_t timeout)
{
	int err;

	err = k_sem_take(&f->sem, timeout);
	if (err != 0) {
		return -EAGAIN;
	}

	/* Re-arm so that bt_future_is_done() remains true and repeated waits
	 * on an already resolved future do not block.
	 */
	k_sem_give(&f->sem);

	return 0;
}

/** @brief Check whether a future has been resolved.
 *
 *  Only meaningful while no thread waits on the future: a thread blocked in
 *  bt_future_wait() receives the completion directly, and this function
 *  returns false until that thread has run.
 *
 *  @param f Future to check.
 *
 *  @return true if the future has been resolved, false otherwise.
 */
static inline bool bt_future_is_done(struct bt_future *f)
{
	/* Do not just read the count: k_sem_give() raises it before it has
	 * finished with the semaphore. A wait takes the semaphore's lock, so
	 * once this has returned true, k_sem_give() is done with the future
	 * and the future can be released.
	 */
	return bt_future_wait(f, K_NO_WAIT) == 0;
}

/** @brief Resolve a future.
 *
 *  Stores @p result as the operation result and marks the future as resolved,
 *  waking any waiter. Non-blocking and safe to call from any context,
 *  including ISRs. Must be called exactly once per initialized future. The
 *  future belongs to its owner again from the moment this function is
 *  called: the caller must not touch it afterwards, as the owner may release
 *  it as soon as its wait returns, even before this function has returned.
 *
 *  @param f      Future to resolve.
 *  @param result Operation result to store in @ref bt_future.result.
 */
static inline void bt_future_complete(struct bt_future *f, int result)
{
	f->result = result;
	k_sem_give(&f->sem);
}

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_HOST_FUTURE_H_ */
