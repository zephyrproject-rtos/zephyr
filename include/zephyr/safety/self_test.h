/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Self-Test subsystem API
 *
 * Framework for registering and executing hardware and software self-tests at boot time and at
 * runtime.
 */

#ifndef ZEPHYR_INCLUDE_SAFETY_SELF_TEST_H_
#define ZEPHYR_INCLUDE_SAFETY_SELF_TEST_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup self_test_api Self-Test
 * @since 4.6
 * @version 0.1.0
 * @ingroup os_services
 * @{
 */

/** @brief Result of a self-test */
enum self_test_result {
	/** Did not execute. Zeroed RAM reads as this value */
	SELF_TEST_RESULT_NOT_RUN = 0,
	/** Executed and detected no fault */
	SELF_TEST_RESULT_PASS,
	/** Executed and detected fault */
	SELF_TEST_RESULT_FAIL,
	/** Not executed because the test was not permitted. Reported by a run call, never stored */
	SELF_TEST_RESULT_SKIP,
};

/** @brief Self-test categories */
enum self_test_category {
	/** CPU tests */
	SELF_TEST_CAT_CPU = 0,
	/** RAM tests */
	SELF_TEST_CAT_RAM,
	/** Flash tests */
	SELF_TEST_CAT_FLASH,
	/** Clock tests */
	SELF_TEST_CAT_CLOCK,
	/** Stack tests */
	SELF_TEST_CAT_STACK,
	/** Watchdog tests */
	SELF_TEST_CAT_WATCHDOG,
	/** Digital Pin tests */
	SELF_TEST_CAT_GPIO,
	/** Communication Link tests */
	SELF_TEST_CAT_COMM,
	/** Analog input tests */
	SELF_TEST_CAT_ADC,
	/** Miscellaneous tests */
	SELF_TEST_CAT_OTHER,
	/** Max categories. Do not add anything below this */
	SELF_TEST_CAT_COUNT,
};

/**
 * @brief Category bit, used to build mask for self_test_run_category()
 *
 * @code
 * self_test_run_category(SELF_TEST_CAT_BIT(SELF_TEST_CAT_RAM) |
 *				SELF_TEST_CAT_BIT(SELF_TEST_CAT_FLASH), &stats);
 * @endcode
 * @param _cat Category (@ref self_test_category).
 */
#define SELF_TEST_CAT_BIT(_cat) BIT(_cat)

/** @brief Initialization levels */
enum self_test_init_level {
	/** Runs before logging is usable, failure here can give no console logs. */
	SELF_TEST_LEVEL_EARLY = 0,
	/** Before the kernel starts. Timers are not running yet. */
	SELF_TEST_LEVEL_PRE_KERNEL_1,
	/** After the system timer is up, where logging works */
	SELF_TEST_LEVEL_PRE_KERNEL_2,
	/** Kernel services are available, so a test may use them */
	SELF_TEST_LEVEL_POST_KERNEL,
	/** The last boot level, after drivers and services are initialised */
	SELF_TEST_LEVEL_APPLICATION,
};

/**
 * @brief Report if logging is usable at a given init level.
 *
 * Below SELF_TEST_LEVEL_PRE_KERNEL_2 the system timer has not started, and log core
 * timestamps every message from it, so a log there results in faults.
 *
 * @param level Init level, from @ref self_test_context.init_level.
 * @return true when a log call is safe.
 */
static inline bool self_test_can_log(enum self_test_init_level level)
{
	return level >= SELF_TEST_LEVEL_PRE_KERNEL_2;
}

/** @brief What the system should do after a critical test fails */
enum self_test_action {
	/** Stop the CPU. Nothing runs after this */
	SELF_TEST_ACTION_HALT = 0,
	/** Reboot the system. */
	SELF_TEST_ACTION_RESET,
	/** Carry on. (refused when CONFIG_SELF_TEST_STRICT_CRITICAL is set) */
	SELF_TEST_ACTION_CONTINUE,
};

/** @brief Test will run automatically at boot. */
#define SELF_TEST_FLAG_BOOT_OK BIT(0)
/** @brief Test can be invoked at runtime. */
#define SELF_TEST_FLAG_RUNTIME_OK BIT(1)
/** @brief Test disturbs system state and does not restore it. */
#define SELF_TEST_FLAG_DESTRUCTIVE BIT(2)
/** @brief Failure of this test must reach a safe state. */
#define SELF_TEST_FLAG_CRITICAL BIT(3)
/**
 * @brief Run the test with locked interrupts.
 *
 * The subsystem locks interrupt around the test function. Completion hooks, the safe-state
 * handler and logging run without it. USE ONLY FOR SHORT TESTS.
 * The duration budget is needed when using this flag. Keep the budget below the period
 * of the system timer, otherwise some timers lose time.
 */
#define SELF_TEST_FLAG_IRQ_LOCK BIT(4)
/** @brief Permit a SELF_TEST_FLAG_DESTRUCTIVE test to execute. */
#define SELF_TEST_OPT_ALLOW_DESTRUCTIVE BIT(16)

/** @brief Every defined SELF_TEST_OPT_*. */
#define SELF_TEST_OPT_MASK (SELF_TEST_OPT_ALLOW_DESTRUCTIVE)

struct self_test;

/** @brief Execution context given to a test function */
struct self_test_context {
	/**
	 * Level at which self-test is invoked. If the test is invoked at runtime
	 * then it will report SELF_TEST_LEVEL_APPLICATION, not the level it is registered for
	 */
	enum self_test_init_level init_level;
	/** The descriptor being executed */
	const struct self_test *test;
	/** The descriptor's @ref self_test.user_data */
	const void *user_data;
};

/**
 * @brief Self-test entry point.
 *
 * When interrupts are locked, the test must not block, sleep or log. It must restore what it
 * changed before they are unlocked, also when a fault is found.
 *
 * The lock does not stop zero-latency interrupts, DMA, or code on another CPU. They should be
 * stopped by other means.
 *
 * A vendor routine may mask interrupts by itself. Check the documentation for how long.
 *
 * @param ctx Execution context
 * @return 0 if no fault was detected otherwise negative errno values.
 */
typedef int (*self_test_fn)(const struct self_test_context *ctx);

/** @brief Outcome of the most recent execution of a test */
struct self_test_result_record {
	/** Return value of self test function */
	int error_code;
	/**
	 * Wall time spent inside the test function, saturating at UINT32_MAX. Targets without
	 * @kconfig{CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER} measure this with a 32-bit counter,
	 * which can only be accurate up to one wrap.
	 */
	uint32_t duration_us;
	/**
	 * Finished runs of the test since boot, passed or failed. A skipped run does not count.
	 * The counter also wraps.
	 */
	uint32_t run_counter;
	/** Outcome: NOT_RUN, PASS or FAIL. A skipped run is not stored. */
	enum self_test_result result;
	/** Test ran longer than its budget */
	bool over_budget;
};

/**
 * @brief Self-test descriptor.
 *
 * Lives in Read Only Memory.
 */
struct self_test {
	/** Stable identity, generated by SELF_TEST_DEFINE() */
	const char *name;
	/** Description of the test */
	const char *description;
	/** Entry point */
	self_test_fn test_fn;
	/** Opaque pointer handed to the test through its context. Can also be NULL */
	const void *user_data;
	/** Result of this test. Cannot be NULL */
	struct self_test_result_record *result;
	/**
	 * Duration budget in microseconds, 0 to disable. Not checked for a run at
	 * EARLY or PRE_KERNEL_1, where the timer may not be running yet.
	 * Wall time duration, so interrupts and preemptions during the test are also accounted,
	 * unless SELF_TEST_FLAG_IRQ_LOCK is used.
	 */
	uint32_t max_duration_us;
	/** Category */
	enum self_test_category category;
	/** Level at which the test runs automatically, if SELF_TEST_FLAG_BOOT_OK is set. */
	enum self_test_init_level init_level;
	/** Bitwise OR of SELF_TEST_FLAG_*. */
	uint8_t flags;
	/** Order within a level. Lower runs first */
	uint8_t priority;
};

/**
 * @brief Test outcomes. Enough for 65535 tests
 *
 * total is always passed + failed + not_run.
 */
struct self_test_stats {
	/** Tests counted. */
	uint16_t total;
	/** Tests that passed. */
	uint16_t passed;
	/** Tests that failed */
	uint16_t failed;
	/**
	 * Tests counted without a pass or a fail. In a sweep, the tests it did not run. In a
	 * summary, the tests with no finished run since boot.
	 */
	uint16_t not_run;
	/** Tests that ran longer than budget. */
	uint16_t over_budget;
};

/** @brief Global and per-category stats */
struct self_test_summary {
	/** Every registered test. */
	struct self_test_stats global;
	/** Indexed by @ref self_test_category. */
	struct self_test_stats categories[SELF_TEST_CAT_COUNT];
};

/**
 * @brief Completion callback.
 *
 * Invoked once every finished run of a test, with the final result. Not invoked for skipped run.
 * For failing tests it runs before safe state handler. To act only on a failure, check
 * rec->result. It runs in the context that ran the test, which at boot can be before the kernel
 * starts.
 *
 * It may block, for example to write the failure to flash. Other callers that want to run a
 * test wait until it returns. Reading result is not affected.
 * It must not run a test. Below SELF_TEST_LEVEL_PRE_KERNEL_2, do not log.
 *
 * @param ctx The test that ran.
 * @param rec Its result (already stored).
 */
typedef void (*self_test_completion_fn)(const struct self_test_context *ctx,
					const struct self_test_result_record *rec);

/** @brief Completion hook descriptor. Registered with SELF_TEST_COMPLETION_HOOK_DEFINE(). */
struct self_test_completion_hook {
	/** Callback */
	self_test_completion_fn fn;
};

/**
 * @brief Iteration callback
 *
 * @param test Current descriptor
 * @param user_data Opaque value passed to self_test_foreach().
 * @return true to continue iterating, false to stop.
 */
typedef bool (*self_test_cb_t)(const struct self_test *test, void *user_data);

/** @cond INTERNAL_HIDDEN */
#define Z_SELF_TEST_NAME(_name) _CONCAT(__self_test_, _name)
#define Z_SELF_TEST_RESULT(_name) _CONCAT(__self_test_result_, _name)

#define Z_SELF_TEST_LVL_EARLY_SELF_TEST_LEVEL_EARLY 1
#define Z_SELF_TEST_LVL_PRE_KERNEL_1_SELF_TEST_LEVEL_PRE_KERNEL_1 1
#define Z_SELF_TEST_LVL_PRE_KERNEL_2_SELF_TEST_LEVEL_PRE_KERNEL_2 1
#define Z_SELF_TEST_LVL_POST_KERNEL_SELF_TEST_LEVEL_POST_KERNEL 1
#define Z_SELF_TEST_LVL_APPLICATION_SELF_TEST_LEVEL_APPLICATION 1

/* Anything other than SELF_TEST_LEVEL_* name is a compiler error */
#define Z_SELF_TEST_LEVEL_ORD(_level)                                                              \
	COND_CASE_1(Z_SELF_TEST_LVL_EARLY_##_level, (0),                                           \
		    Z_SELF_TEST_LVL_PRE_KERNEL_1_##_level, (1),                                    \
		    Z_SELF_TEST_LVL_PRE_KERNEL_2_##_level, (2),                                    \
		    Z_SELF_TEST_LVL_POST_KERNEL_##_level, (3),                                     \
		    Z_SELF_TEST_LVL_APPLICATION_##_level, (4),                                     \
		    (ZERO_OR_COMPILE_ERROR(0)))

#define Z_SELF_TEST_PRIO_DIGITS(_prio) ((_prio) < 10 ? 1 : ((_prio) < 100 ? 2 : 3))

/* The linker sorts by this name. "0_20" is priority 20 at EARLY */
#define Z_SELF_TEST_SORT_NAME(_level, _prio)                                                       \
	_CONCAT(_CONCAT(Z_SELF_TEST_LEVEL_ORD(_level), _), _prio)

#define Z_SELF_TEST_STARTUP(_name) _CONCAT(__self_test_startup_, _name)

#define Z_SELF_TEST_STARTUP_CHECK(_error_code) ((uint32_t)(_error_code) ^ 0xa501a858U)

struct z_self_test_startup_report {
	int error_code;
	uint32_t check;
};

int z_self_test_startup_read(const struct self_test_context *ctx);
/** @endcond */

/**
 * @brief Register a self-test by specifying all fields.
 *
 * @param _name C identifier. Also becomes the test's stable name string
 * @param _cat Category (@ref self_test_category)
 * @param _level Init level (@ref self_test_init_level). A boot test at SELF_TEST_LEVEL_EARLY
 *		 does not build without @kconfig{CONFIG_SELF_TEST_EARLY_TESTS}.
 * @param _flags Bitwise OR of SELF_TEST_FLAG_*. At least one of SELF_TEST_FLAG_BOOT_OK and
 *		 SELF_TEST_FLAG_RUNTIME_OK is required.
 * @param _fn Entry point (@ref self_test_fn).
 * @param _desc Description string.
 * @param _user_data User data handed to the test. It can be NULL.
 * @param _max_duration_us Duration budget in us. 0 to disable. Must if SELF_TEST_FLAG_IRQ_LOCK
 *			   is enabled.
 */
#define SELF_TEST_DEFINE_EX(_name, _cat, _level, _prio, _flags, _fn, _desc, _user_data,            \
			    _max_duration_us)                                                      \
	BUILD_ASSERT((unsigned int)(_cat) < SELF_TEST_CAT_COUNT,                                   \
		     "self-test: category out of range");                                          \
	BUILD_ASSERT(Z_SELF_TEST_LEVEL_ORD(_level) == (_level),                                    \
		     "self-test: init level must be a SELF_TEST_LEVEL_* name");                    \
	BUILD_ASSERT((unsigned int)(_level) <= SELF_TEST_LEVEL_APPLICATION,                        \
		     "self-test: init level out of range");                                        \
	BUILD_ASSERT(sizeof(STRINGIFY(_prio)) - 1 == Z_SELF_TEST_PRIO_DIGITS(_prio),               \
		     "self-test: priority must be a plain decimal number");                        \
	BUILD_ASSERT((unsigned int)(_prio) <= UINT8_MAX,                                           \
		     "self-test: priority must be 0-255");                                         \
	BUILD_ASSERT(((_flags) & (SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_RUNTIME_OK)) != 0,       \
		     "self-test can never run: set BOOT_OK and/or RUNTIME_OK");                    \
	BUILD_ASSERT(IS_ENABLED(CONFIG_SELF_TEST_EARLY_TESTS) ||                                   \
			(_level) != SELF_TEST_LEVEL_EARLY ||                                       \
			((_flags) & SELF_TEST_FLAG_BOOT_OK) == 0,                                  \
			"self-test: a boot test at EARLY needs CONFIG_SELF_TEST_EARLY_TESTS");     \
	BUILD_ASSERT(((_flags) & SELF_TEST_FLAG_IRQ_LOCK) == 0 || (_max_duration_us) != 0,         \
		     "self-test: SELF_TEST_FLAG_IRQ_LOCK needs a duration budget");                \
	static struct self_test_result_record Z_SELF_TEST_RESULT(_name);                           \
	extern const struct self_test Z_SELF_TEST_NAME(_name);                                     \
	const STRUCT_SECTION_ITERABLE_NAMED(self_test, Z_SELF_TEST_SORT_NAME(_level, _prio),       \
					    Z_SELF_TEST_NAME(_name)) = {                           \
		.name = STRINGIFY(_name),                                                          \
		.description = _desc,                                                              \
		.test_fn = (_fn),                                                                  \
		.user_data = (_user_data),                                                         \
		.result = &Z_SELF_TEST_RESULT(_name),                                              \
		.max_duration_us = (_max_duration_us),                                             \
		.category = (_cat),                                                                \
		.init_level = (_level),                                                            \
		.flags = (_flags),                                                                 \
		.priority = (_prio),                                                               \
	}

/**
 * @brief Register a self-test
 *
 * Equivalent to SELF_TEST_DEFINE_EX() with no user data and no duration budget
 */
#define SELF_TEST_DEFINE(_name, _cat, _level, _prio, _flags, _fn, _desc)                           \
	SELF_TEST_DEFINE_EX(_name, _cat, _level, _prio, _flags, _fn, _desc, NULL, 0)

/**
 * @brief Register a test that runs before the C runtime is set up
 *
 * @code
 * SELF_TEST_STARTUP_DEFINE(start_ram, SELF_TEST_CAT_RAM, SELF_TEST_LEVEL_PRE_KERNEL_2, 10,
 *			    SELF_TEST_FLAG_CRITICAL, "Start-up RAM test");
 *
 * int self_test_startup_hook(void)
 * {
 *	int rc = my_ram_test();
 *
 *	if (rc != 0) {
 *		my_outputs_off();
 *		return rc;
 *	}
 *
 *	SELF_TEST_STARTUP_REPORT(start_ram, 0);
 *
 *	return 0;
 * }
 * @endcode
 *
 * Treat a failure in the hook as critical and return an error, as above. Zephyr will not start
 * then. A test with no valid report fails with -ENODATA when it is published.
 *
 * @param _name C identifier. Also becomes the test's stable name string.
 * @param _cat Category
 * @param _level Init level that publishes the result. From SELF_TEST_LEVEL_PRE_KERNEL_2 failure
 *		 can be logged.
 * @param _prio Order within the level, 0-255, lowest executes first.
 * @param _flags SELF_TEST_FLAG_CRITICAL or 0.
 * @param _desc Description of the test.
 */
#define SELF_TEST_STARTUP_DEFINE(_name, _cat, _level, _prio, _flags, _desc)                        \
	BUILD_ASSERT(((_flags) & ~SELF_TEST_FLAG_CRITICAL) == 0,                                   \
		     "self-test: a start-up test takes SELF_TEST_FLAG_CRITICAL or 0");             \
	static __noinit struct z_self_test_startup_report Z_SELF_TEST_STARTUP(_name);              \
	SELF_TEST_DEFINE_EX(_name, _cat, _level, _prio, SELF_TEST_FLAG_BOOT_OK | (_flags),         \
			    z_self_test_startup_read, _desc, &Z_SELF_TEST_STARTUP(_name), 0)

/**
 * @brief Handover the result of startup test.
 *
 * If RAM test overwrites the report, then it will be lost. Keep the result in local
 * variables and report them after RAM test.
 *
 * @param _name Name given to SELF_TEST_STARTUP_DEFINE()
 * @param _error_code 0 if no fault was detected else negative errno values.
 */
#define SELF_TEST_STARTUP_REPORT(_name, _error_code)                                               \
	do {                                                                                       \
		const int _report_rc = (_error_code);                                              \
		                                                                                   \
		Z_SELF_TEST_STARTUP(_name).error_code = _report_rc;                                \
		Z_SELF_TEST_STARTUP(_name).check = Z_SELF_TEST_STARTUP_CHECK(_report_rc);          \
	} while (false)

/**
 * @brief Register a completion hook
 *
 * @param _name Unique C identifier for the hook
 * @param _fn Callback (@ref self_test_completion_fn)
 */
#define SELF_TEST_COMPLETION_HOOK_DEFINE(_name, _fn)                                               \
	static const STRUCT_SECTION_ITERABLE(self_test_completion_hook,                            \
					     _CONCAT(__self_test_completion_hook_, _name)) = {     \
		.fn = (_fn),                                                                       \
	}

/**
 * @brief Look up a test by its stable name
 *
 * @param name Test name, as given to SELF_TEST_DEFINE*()
 * @return Descriptor or NULL if no test has that name
 */
const struct self_test *self_test_get(const char *name);

/**
 * @brief Loop over every registered test.
 *
 * @param cb Callback. Iteration stops early if it returns false.
 * @param user_data Passed to the callback
 */
void self_test_foreach(self_test_cb_t cb, void *user_data);

/**
 * @brief Execute a test
 *
 * The return value reports if the call was valid. @p result reports the test result.
 *
 * Works once the system timer runs, which is early in SELF_TEST_LEVEL_PRE_KERNEL_2. Before that
 * only the subsystem itself runs the tests.
 *
 * @note Refused in an ISR. Not because of the subsystem's own locking, but because the test
 *	 function, hooks and the safe state handler are application code that may block.
 *
 * @param test Descriptor from self_test_get()
 * @param opts Bitwise OR of SELF_TEST_OPT_* or 0. Any other bit is -EINVAL.
 * @param result Outcome of the test
 * @return 0 on success. -EINVAL if @p test is NULL, -EALREADY if called from a hook or the
 *	   safe-state handler, -EAGAIN if the system timer does not run yet,
 *	   -EWOULDBLOCK if called from an ISR.
 */
int self_test_run(const struct self_test *test, uint32_t opts, enum self_test_result *result);

/**
 * @brief Look up a test by name and execute it.
 *
 * @note Refused in an ISR. See self_test_run().
 *
 * @param name Test name.
 * @param opts Bitwise OR of SELF_TEST_OPT_* or 0. Anything else is -EINVAL.
 * @param result Outcome, may be NULL.
 * @return 0 on success, -ENOENT if no test has the name. -EINVAL if @p name is NULL,
 *         -EALREADY if called from a hook or safe-state handler, -EAGAIN if the system
 *         timer does not run yet, -EWOULDBLOCK if called from an ISR.
 */
int self_test_run_by_name(const char *name, uint32_t opts, enum self_test_result *result);

/**
 * @brief Read a test's most recent result.
 *
 * Callable from any context and at any bootlevel and ISR.
 *
 * @param test Descriptor.
 * @param rec Filled in on success.
 * @return 0 on success, -EINVAL if either argument is NULL.
 */
int self_test_get_result(const struct self_test *test, struct self_test_result_record *rec);

/**
 * @brief Execute every runtime capable test in the categories.
 *
 * Destructive tests are skipped, so run those with self_test_run(). Tests the sweep does not run
 * count as not_run in @p stats.
 * A failing test will lead to safe-state path from the sweep similar to self_test_run(), this can
 * halt or reset the system and in that case @p stats is never written. It is not written on error
 * either.
 *
 * @note Refused in ISR (similar to self_test_run())
 *
 * @param cat_mask Bitwise OR of SELF_TEST_CAT_BIT() values. UINT32_MAX selects every category.
 *		   Do not pass raw @ref self_test_category value.
 * @param stats Context to store stats, it can be NULL.
 * @return 0 on success, -EINVAL if @p cat_mask is 0, -EALREADY if called from a hook or the
 *	   safe-state handler, -EAGAIN if the system timer does not run yet, -EWOULDBLOCK if called
 *	   from ISR.
 */
int self_test_run_category(uint32_t cat_mask, struct self_test_stats *stats);

/**
 * @brief Summarize the stored results of every registered test.
 *
 * Reports stored state of the test. A skipped invocation does not write the record, so a test
 * without a finished run since boot counts as not_run.
 *
 * Callable from any context including ISR. Interrupts are masked for the duration of the walk so
 * that the result remains consistent.
 *
 * @param summary Filled on success
 * @return 0 on success, -EINVAL if @p summary is NULL
 */
int self_test_get_summary(struct self_test_summary *summary);

/**
 * @brief Report if every critical boot test passed.
 *
 * A test that was not executed counts as not passed. Having no critical boot tests returns -ENOENT
 * and it is not a failure. Both should not be treated the same.
 *
 * Callable from any context, including an ISR.
 *
 * @param passed Written only when 0 is returned.
 * @return 0 on success, -EINVAL if @p passed is NULL, -ENOENT if no test carries both
 *         SELF_TEST_FLAG_BOOT_OK and SELF_TEST_FLAG_CRITICAL.
 */
int self_test_boot_passed(bool *passed);

/**
 * @brief Transition the system to a safe state after a critical test fails.
 *
 * Bound at link time because:
 * 1. It works at PRE_KERNEL_1, where no application code has run yet and a registration based hook
 *    would be NULL.
 * 2. It lives in flash, so there is no RAM function pointer to corrupt in a subsystem whose purpose
 *    is detecting corruption
 * 3. Statically analyzable
 *
 * Application can override it by defining a function of the exact same signature. The built in
 * implementation is a weak function and returns action selected by
 * @kconfig{CONFIG_SELF_TEST_DEFAULT_ACTION_HALT},
 * @kconfig{CONFIG_SELF_TEST_DEFAULT_ACTION_RESET} or
 * @kconfig{CONFIG_SELF_TEST_DEFAULT_ACTION_CONTINUE}.
 *
 * It is invoked after all completion hooks and only for test carrying SELF_TEST_FLAG_CRITICAL.
 * Not invoked when a test crashes the CPU, the kernel calls k_sys_fatal_error_handler() then.
 * An application that has to switch an output off must do so in both functions.
 *
 * May get called before the kernel runs, so it must not block or use kernel services.
 * It is always invoked with the lock that serializes test execution held (during booting and
 * runtime calls). IT MUST NOT CALL self_test_run(), self_test_run_by_name() or
 * self_test_run_category(). Such a call returns -EALREADY.
 *
 * @param ctx Execution context of the failed test.
 * @param rec Its result record
 * @return What the subsystem should do next.
 */
enum self_test_action self_test_safe_state(const struct self_test_context *ctx,
					   const struct self_test_result_record *rec);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SAFETY_SELF_TEST_H_ */
