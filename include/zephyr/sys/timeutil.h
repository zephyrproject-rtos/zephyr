/*
 * Copyright (c) 2019 Peter Bigot Consulting, LLC
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Utilities supporting operation on time data structures.
 *
 * POSIX defines gmtime() to convert from time_t to struct tm, but all
 * inverse transformations are non-standard or require access to time
 * zone information.  timeutil_timegm() implements the functionality
 * of the GNU extension timegm() function, but changes the error value
 * as @c EOVERFLOW is not a standard C error identifier.
 *
 * timeutil_timegm64() is provided to support full precision
 * conversion on platforms where @c time_t is limited to 32 bits.
 */

#ifndef ZEPHYR_INCLUDE_SYS_TIMEUTIL_H_
#define ZEPHYR_INCLUDE_SYS_TIMEUTIL_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <zephyr/sys/clock.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum and minimum value TIME_T can hold */
#define SYS_TIME_T_MAX ((((time_t)1 << (8 * sizeof(time_t) - 2)) - 1) * 2 + 1)
#define SYS_TIME_T_MIN (-SYS_TIME_T_MAX - 1)

/* Converts ticks to seconds, discarding any fractional seconds */
#define SYS_TICKS_TO_SECS(ticks)                                                                   \
	(((uint64_t)(ticks) >= (uint64_t)K_TICKS_FOREVER) ? SYS_TIME_T_MAX                         \
							  : k_ticks_to_sec_floor64(ticks))

/* Converts ticks to nanoseconds, modulo NSEC_PER_SEC */
#define SYS_TICKS_TO_NSECS(ticks)                                                                  \
	(((uint64_t)(ticks) >= (uint64_t)K_TICKS_FOREVER)                                          \
		 ? (NSEC_PER_SEC - 1)                                                              \
		 : k_ticks_to_ns_floor64((uint64_t)(ticks) % CONFIG_SYS_CLOCK_TICKS_PER_SEC))

/* Define a timespec */
#define SYS_TIMESPEC(sec, nsec)                                                                    \
	((struct timespec){                                                                        \
		.tv_sec = (time_t)CLAMP((int64_t)(sec), SYS_TIME_T_MIN, SYS_TIME_T_MAX),           \
		.tv_nsec = (long)(nsec),                                                           \
	})

/* Initialize a struct timespec object from a tick count */
#define SYS_TICKS_TO_TIMESPEC(ticks) SYS_TIMESPEC(SYS_TICKS_TO_SECS(ticks), \
						  SYS_TICKS_TO_NSECS(ticks))

/* The semantic equivalent of K_NO_WAIT but expressed as a timespec object*/
#define SYS_TIMESPEC_NO_WAIT SYS_TICKS_TO_TIMESPEC(0)

/* The semantic equivalent of K_TICK_MIN but expressed as a timespec object */
#define SYS_TIMESPEC_MIN SYS_TICKS_TO_TIMESPEC(K_TICK_MIN)

/* The semantic equivalent of K_TICK_MAX but expressed as a timespec object */
#define SYS_TIMESPEC_MAX SYS_TICKS_TO_TIMESPEC(K_TICK_MAX)

/* The semantic equivalent of K_FOREVER but expressed as a timespec object*/
#define SYS_TIMESPEC_FOREVER SYS_TIMESPEC(SYS_TIME_T_MAX, NSEC_PER_SEC - 1)

/**
 * @defgroup timeutil_apis Time Utility APIs
 * @since 2.0
 * @version 1.0.0
 * @ingroup utilities
 * @defgroup timeutil_repr_apis Time Representation APIs
 * @ingroup timeutil_apis
 * @{
 */

/* Base Year value use in calculations in "timeutil_timegm64" API */
#define TIME_UTILS_BASE_YEAR 1900

/**
 * @brief Convert broken-down time to a POSIX epoch offset in seconds.
 *
 * @param tm pointer to broken down time.
 *
 * @return the corresponding time in the POSIX epoch time scale.
 *
 * @see http://man7.org/linux/man-pages/man3/timegm.3.html
 */
int64_t timeutil_timegm64(const struct tm *tm);

/**
 * @brief Convert broken-down time to a POSIX epoch offset in seconds.
 *
 * @param tm pointer to broken down time.
 *
 * @return the corresponding time in the POSIX epoch time scale.  If
 * the time cannot be represented then @c (time_t)-1 is returned and
 * @c errno is set to @c ERANGE.
 *
 * @see http://man7.org/linux/man-pages/man3/timegm.3.html
 */
time_t timeutil_timegm(const struct tm *tm);

/**
 * @}
 * @defgroup timeutil_sync_apis Time Synchronization APIs
 * @ingroup timeutil_apis
 * @{
 */

/**
 * @brief Immutable state for synchronizing two clocks.
 *
 * Values required to convert durations between two time scales.
 *
 * @note The accuracy of the translation and calculated skew between sources
 * depends on the resolution of these frequencies.  A reference frequency with
 * microsecond or nanosecond resolution would produce the most accurate
 * tracking when the local reference is the Zephyr tick counter.  A reference
 * source like an RTC chip with 1 Hz resolution requires a much larger
 * interval between sampled instants to detect relative clock drift.
 */
struct timeutil_sync_config {
	/** The nominal instance counter rate in Hz.
	 *
	 * This value is assumed to be precise, but may drift depending on
	 * the reference clock source.
	 *
	 * The value must be positive.
	 */
	uint32_t ref_Hz;

	/** The nominal local counter rate in Hz.
	 *
	 * This value is assumed to be inaccurate but reasonably stable.  For
	 * a local clock driven by a crystal oscillator an error of 25 ppm is
	 * common; for an RC oscillator larger errors should be expected.  The
	 * timeutil_sync infrastructure can calculate the skew between the
	 * local and reference clocks and apply it when converting between
	 * time scales.
	 *
	 * The value must be positive.
	 */
	uint32_t local_Hz;
};

/**
 * @brief Representation of an instant in two time scales.
 *
 * Capturing the same instant in two time scales provides a
 * registration point that can be used to convert between those time
 * scales.
 */
struct timeutil_sync_instant {
	/** An instant in the reference time scale.
	 *
	 * This must never be zero in an initialized timeutil_sync_instant
	 * object.
	 */
	uint64_t ref;

	/** The corresponding instance in the local time scale.
	 *
	 * This may be zero in a valid timeutil_sync_instant object.
	 */
	uint64_t local;
};

/**
 * @brief State required to convert instants between time scales.
 *
 * This state in conjunction with functions that manipulate it capture
 * the offset information necessary to convert between two timescales
 * along with information that corrects for skew due to inaccuracies
 * in clock rates.
 *
 * State objects should be zero-initialized before use.
 */
struct timeutil_sync_state {
	/** Pointer to reference and local rate information. */
	const struct timeutil_sync_config *cfg;

	/** The base instant in both time scales. */
	struct timeutil_sync_instant base;

	/** The most recent instant in both time scales.
	 *
	 * This is captured here to provide data for skew calculation.
	 */
	struct timeutil_sync_instant latest;

	/** The scale factor used to correct for clock skew.
	 *
	 * The nominal rate for the local counter is assumed to be
	 * inaccurate but stable, i.e. it will generally be some
	 * parts-per-million faster or slower than specified.
	 *
	 * A duration in observed local clock ticks must be multiplied by
	 * this value to produce a duration in ticks of a clock operating at
	 * the nominal local rate.
	 *
	 * A zero value indicates that the skew has not been initialized.
	 * If the value is zero when #base is initialized the skew will be
	 * set to 1.  Otherwise the skew is assigned through
	 * timeutil_sync_state_set_skew().
	 */
	float skew;
};

/**
 * @brief Record a new instant in the time synchronization state.
 *
 * Note that this updates only the latest persisted instant.  The skew
 * is not adjusted automatically.
 *
 * @param tsp pointer to a timeutil_sync_state object.
 *
 * @param inst the new instant to be recorded.  This becomes the base
 * instant if there is no base instant, otherwise the value must be
 * strictly after the base instant in both the reference and local
 * time scales.
 *
 * @retval 0 if installation succeeded in providing a new base
 * @retval 1 if installation provided a new latest instant
 * @retval -EINVAL if the new instant is not compatible with the base instant
 */
int timeutil_sync_state_update(struct timeutil_sync_state *tsp,
			       const struct timeutil_sync_instant *inst);

/**
 * @brief Update the state with a new skew and possibly base value.
 *
 * Set the skew from a value retrieved from persistent storage, or
 * calculated based on recent skew estimations including from
 * timeutil_sync_estimate_skew().
 *
 * Optionally update the base timestamp.  If the base is replaced the
 * latest instant will be cleared until timeutil_sync_state_update() is
 * invoked.
 *
 * @param tsp pointer to a time synchronization state.
 *
 * @param skew the skew to be used.  The value must be positive and
 * shouldn't be too far away from 1.
 *
 * @param base optional new base to be set.  If provided this becomes
 * the base timestamp that will be used along with skew to convert
 * between reference and local timescale instants.  Setting the base
 * clears the captured latest value.
 *
 * @return 0 if skew was updated
 * @return -EINVAL if skew was not valid
 */
int timeutil_sync_state_set_skew(struct timeutil_sync_state *tsp, float skew,
				 const struct timeutil_sync_instant *base);

/**
 * @brief Estimate the skew based on current state.
 *
 * Using the base and latest syncpoints from the state determine the
 * skew of the local clock relative to the reference clock.  See
 * timeutil_sync_state::skew.
 *
 * @param tsp pointer to a time synchronization state.  The base and latest
 * syncpoints must be present and the latest syncpoint must be after
 * the base point in the local time scale.
 *
 * @return the estimated skew, or zero if skew could not be estimated.
 */
float timeutil_sync_estimate_skew(const struct timeutil_sync_state *tsp);

/**
 * @brief Interpolate a reference timescale instant from a local
 * instant.
 *
 * @param tsp pointer to a time synchronization state.  This must have a base
 * and a skew installed.
 *
 * @param local an instant measured in the local timescale.  This may
 * be before or after the base instant.
 *
 * @param refp where the corresponding instant in the reference
 * timescale should be stored.  A negative interpolated reference time
 * produces an error.  If interpolation fails the referenced object is
 * not modified.
 *
 * @note Clock skews are only applied with @kconfig{CONFIG_TIMEUTIL_APPLY_SKEW}
 *
 * @retval 0 if interpolated using a skew of 1
 * @retval 1 if interpolated using a skew not equal to 1
 * @retval -EINVAL
 *   * the times synchronization state is not adequately initialized
 *   * @p refp is null
 * @retval -ERANGE the interpolated reference time would be negative
 */
int timeutil_sync_ref_from_local(const struct timeutil_sync_state *tsp,
				 uint64_t local, uint64_t *refp);

/**
 * @brief Interpolate a local timescale instant from a reference
 * instant.
 *
 * @param tsp pointer to a time synchronization state.  This must have a base
 * and a skew installed.
 *
 * @param ref an instant measured in the reference timescale.  This
 * may be before or after the base instant.
 *
 * @param localp where the corresponding instant in the local
 * timescale should be stored.  An interpolated value before local
 * time 0 is provided without error.  If interpolation fails the
 * referenced object is not modified.
 *
 * @note Clock skews are only applied with @kconfig{CONFIG_TIMEUTIL_APPLY_SKEW}
 *
 * @retval 0 if successful with a skew of 1
 * @retval 1 if successful with a skew not equal to 1
 * @retval -EINVAL
 *   * the time synchronization state is not adequately initialized
 *   * @p localp is null
 */
int timeutil_sync_local_from_ref(const struct timeutil_sync_state *tsp,
				 uint64_t ref, int64_t *localp);

/**
 * @brief Convert from a skew to an error in parts-per-billion.
 *
 * A skew of 1.0 has zero error.  A skew less than 1 has a positive
 * error (clock is faster than it should be).  A skew greater than one
 * has a negative error (clock is slower than it should be).
 *
 * Note that due to the limited precision of @c float compared with @c
 * double the smallest error that can be represented is about 120 ppb.
 * A "precise" time source may have error on the order of 2000 ppb.
 *
 * A skew greater than 3.14748 may underflow the 32-bit
 * representation; this represents a clock running at less than 1/3
 * its nominal rate.
 *
 * @return skew error represented as parts-per-billion, or INT32_MIN
 * if the skew cannot be represented in the return type.
 */
int32_t timeutil_sync_skew_to_ppb(float skew);

/**
 * @}
 */

/**
 * @defgroup timeutil_timespec_apis Timespec Utility APIs
 * @ingroup timeutil_apis
 * @{
 */

/**
 * @brief Check if a timespec is valid.
 *
 * Check if a timespec is valid (i.e. normalized) by ensuring that the `tv_nsec` field is in the
 * range `[0, NSEC_PER_SEC-1]`.
 *
 * @note @p ts must not be `NULL`.
 *
 * @param ts the timespec to check
 *
 * @return `true` if the timespec is valid, otherwise `false`.
 */
static inline bool timespec_is_valid(const struct timespec *ts)
{
	__ASSERT_NO_MSG(ts != NULL);

	return (ts->tv_nsec >= 0) && (ts->tv_nsec < (long)NSEC_PER_SEC);
}

/**
 * @brief Normalize a timespec so that the `tv_nsec` field is in valid range.
 *
 * Normalize a timespec by adjusting the `tv_sec` and `tv_nsec` fields so that the `tv_nsec` field
 * is in the range `[0, NSEC_PER_SEC-1]`. This is achieved by converting nanoseconds to seconds and
 * accumulating seconds in either the positive direction when `tv_nsec` > `NSEC_PER_SEC`, or in the
 * negative direction when `tv_nsec` < 0.
 *
 * In pseudocode, normalization can be done as follows:
 * ```python
 * if ts.tv_nsec >= NSEC_PER_SEC:
 *     sec = ts.tv_nsec / NSEC_PER_SEC
 *     ts.tv_sec += sec
 *     ts.tv_nsec -= sec * NSEC_PER_SEC
 * elif ts.tv_nsec < 0:
 *      # div_round_up(abs(ts->tv_nsec), NSEC_PER_SEC)
 *	    sec = (NSEC_PER_SEC - ts.tv_nsec - 1) / NSEC_PER_SEC
 *	    ts.tv_sec -= sec;
 *	    ts.tv_nsec += sec * NSEC_PER_SEC;
 * ```
 *
 * @note There are two cases where the normalization can result in integer overflow. These can
 * be extrapolated to not simply overflowing the `tv_sec` field by one second, but also by any
 * realizable multiple of `NSEC_PER_SEC`.
 *
 * 1. When `tv_nsec` is negative and `tv_sec` is already most negative.
 * 2. When `tv_nsec` is greater-or-equal to `NSEC_PER_SEC` and `tv_sec` is already most positive.
 *
 * If the operation would result in integer overflow, return value is `false`.
 *
 * @note @p ts must be non-`NULL`.
 *
 * @param ts the timespec to be normalized
 *
 * @return `true` if the operation completes successfully, otherwise `false`.
 */
bool timespec_normalize(struct timespec *ts);

/**
 * @brief Add one timespec to another
 *
 * This function sums the two timespecs pointed to by @p a and @p b and stores the result in the
 * timespce pointed to by @p a.
 *
 * If the operation would result in integer overflow, return value is `false`.
 *
 * @note @p a and @p b must be non-`NULL` and normalized.
 *
 * @param a the timespec which is added to
 * @param b the timespec to be added
 *
 * @return `true` if the operation was successful, otherwise `false`.
 */
static inline bool timespec_add(struct timespec *a, const struct timespec *b)
{
	__ASSERT_NO_MSG((a != NULL) && timespec_is_valid(a));
	__ASSERT_NO_MSG((b != NULL) && timespec_is_valid(b));

	if (a->tv_sec < 0 && b->tv_sec < 0 && a->tv_sec == SYS_TIME_T_MIN - b->tv_sec - 1 &&
	    a->tv_nsec + b->tv_nsec >= (long)NSEC_PER_SEC) {
		a->tv_sec = SYS_TIME_T_MIN;
		a->tv_nsec += b->tv_nsec - (long)NSEC_PER_SEC;
		return true;
	}

#if defined(CONFIG_SPEED_OPTIMIZATIONS) && HAS_BUILTIN(__builtin_add_overflow)

	return !__builtin_add_overflow(a->tv_sec, b->tv_sec, &a->tv_sec) &&
	       !__builtin_add_overflow(a->tv_nsec, b->tv_nsec, &a->tv_nsec) &&
	       timespec_normalize(a);

#else

	if ((a->tv_sec < 0) && (b->tv_sec < 0) && (SYS_TIME_T_MIN - a->tv_sec > b->tv_sec)) {
		/* negative integer overflow would occur */
		return false;
	}

	if ((a->tv_sec > 0) && (b->tv_sec > 0) && (SYS_TIME_T_MAX - a->tv_sec < b->tv_sec)) {
		/* positive integer overflow would occur */
		return false;
	}

	a->tv_sec += b->tv_sec;
	a->tv_nsec += b->tv_nsec;

	return timespec_normalize(a);

#endif
}

/**
 * @brief Negate a timespec object
 *
 * Negate the timespec object pointed to by @p ts and store the result in the same
 * memory location.
 *
 * If the operation would result in integer overflow, return value is `false`.
 *
 * @param ts The timespec object to negate.
 *
 * @return `true` of the operation is successful, otherwise `false`.
 */
static inline bool timespec_negate(struct timespec *ts)
{
	__ASSERT_NO_MSG((ts != NULL) && timespec_is_valid(ts));

	if ((ts->tv_sec == SYS_TIME_T_MIN) && (ts->tv_nsec > 0)) {
		ts->tv_sec = SYS_TIME_T_MAX;
		ts->tv_nsec = (long)NSEC_PER_SEC - ts->tv_nsec;
		return true;
	}

#if defined(CONFIG_SPEED_OPTIMIZATIONS) && HAS_BUILTIN(__builtin_sub_overflow)

	return !__builtin_sub_overflow(0LL, ts->tv_sec, &ts->tv_sec) &&
	       !__builtin_sub_overflow(0L, ts->tv_nsec, &ts->tv_nsec) && timespec_normalize(ts);

#else

	if (ts->tv_sec == SYS_TIME_T_MIN) {
		/* -SYS_TIME_T_MIN > SYS_TIME_T_MAX, so positive integer overflow would occur */
		return false;
	}

	ts->tv_sec = -ts->tv_sec;
	ts->tv_nsec = -ts->tv_nsec;

	return timespec_normalize(ts);

#endif
}

/**
 * @brief Subtract one timespec from another
 *
 * This function subtracts the timespec pointed to by @p b from the timespec pointed to by @p a and
 * stores the result in the timespce pointed to by @p a.
 *
 * If the operation would result in integer overflow, return value is `false`.
 *
 * @note @p a and @p b must be non-`NULL`.
 *
 * @param a the timespec which is subtracted from
 * @param b the timespec to be subtracted
 *
 * @return `true` if the operation is successful, otherwise `false`.
 */
static inline bool timespec_sub(struct timespec *a, const struct timespec *b)
{
	__ASSERT_NO_MSG(a != NULL);
	__ASSERT_NO_MSG(b != NULL);

	struct timespec neg = *b;

	return timespec_negate(&neg) && timespec_add(a, &neg);
}

/**
 * @brief Compare two timespec objects
 *
 * This function compares two timespec objects pointed to by @p a and @p b.
 *
 * @note @p a and @p b must be non-`NULL` and normalized.
 *
 * @param a the first timespec to compare
 * @param b the second timespec to compare
 *
 * @return -1, 0, or +1 if @a a is less than, equal to, or greater than @a b, respectively.
 */
static inline int timespec_compare(const struct timespec *a, const struct timespec *b)
{
	__ASSERT_NO_MSG((a != NULL) && timespec_is_valid(a));
	__ASSERT_NO_MSG((b != NULL) && timespec_is_valid(b));

	return (((a->tv_sec == b->tv_sec) && (a->tv_nsec < b->tv_nsec)) * -1) +
	       (((a->tv_sec == b->tv_sec) && (a->tv_nsec > b->tv_nsec)) * 1) +
	       ((a->tv_sec < b->tv_sec) * -1) + ((a->tv_sec > b->tv_sec));
}

/**
 * @brief Check if two timespec objects are equal
 *
 * This function checks if the two timespec objects pointed to by @p a and @p b are equal.
 *
 * @note @p a and @p b must be non-`NULL` are not required to be normalized.
 *
 * @param a the first timespec to compare
 * @param b the second timespec to compare
 *
 * @return true if the two timespec objects are equal, otherwise false.
 */
static inline bool timespec_equal(const struct timespec *a, const struct timespec *b)
{
	__ASSERT_NO_MSG(a != NULL);
	__ASSERT_NO_MSG(b != NULL);

	return (a->tv_sec == b->tv_sec) && (a->tv_nsec == b->tv_nsec);
}

/**
 * @}
 */

/**
 * @ingroup timeutil_repr_apis
 * @{
 */

/**
 * @brief Convert a kernel timeout to a timespec
 *
 * This function converts time durations expressed as Zephyr @ref k_timeout_t
 * objects to `struct timespec` objects.
 *
 * @note This function will assert if assertions are enabled and @p timeout is not relative,
 * (i.e. a timeout generated by `K_TIMEOUT_ABS_TICKS` or similar is used).
 *
 * @param timeout the kernel timeout to convert
 * @param[out] ts the timespec to store the result
 */
static inline void timespec_from_timeout(k_timeout_t timeout, struct timespec *ts)
{
	__ASSERT_NO_MSG(ts != NULL);
	__ASSERT_NO_MSG(Z_IS_TIMEOUT_RELATIVE(timeout) ||
			(IS_ENABLED(CONFIG_TIMEOUT_64BIT) &&
			 K_TIMEOUT_EQ(timeout, (k_timeout_t){K_TICKS_FOREVER})));

	/* equivalent of K_FOREVER without including kernel.h */
	if (K_TIMEOUT_EQ(timeout, (k_timeout_t){K_TICKS_FOREVER})) {
		/* duration == K_TICKS_FOREVER ticks */
		*ts = SYS_TIMESPEC_FOREVER;
		/* equivalent of K_NO_WAIT without including kernel.h */
	} else if (K_TIMEOUT_EQ(timeout, (k_timeout_t){0})) {
		/* duration <= 0 ticks */
		*ts = SYS_TIMESPEC_NO_WAIT;
	} else {
		*ts = SYS_TICKS_TO_TIMESPEC(timeout.ticks);
	}

	__ASSERT_NO_MSG(timespec_is_valid(ts));
}

/**
 * @brief Convert a timespec to a kernel timeout
 *
 * This function converts a time duration, @p req, expressed as a `timespec` object, to a Zephyr
 * @ref k_timeout_t object.
 *
 * If @p req contains a negative duration or if both `tv_sec` and `tv_nsec` fields are zero, this
 * function will return @ref K_NO_WAIT.
 *
 * If @p req contains the maximum representable `timespec`, `{max(time_t), 999999999}`, then this
 * function will return @ref K_FOREVER.
 *
 * If @p req contains a value that is greater than the maximum equivalent tick duration, then this
 * function will return the maximum representable tick duration (i.e. @p req will be rounded-down).
 *
 * Otherwise, this function will return the `k_timeout_t` that is rounded-up to a tick boundary.
 *
 * If @p rem is not `NULL`, it will be set to the remainder of the conversion, i.e. the difference
 * between the requested duration and the converted duration as a `timespec` object, approximately
 * as shown below.
 *
 * ```python
 * rem = requested_duration - converted_duration
 * ```
 *
 * @param req the requested `timespec` to convert
 * @param[out] rem optional pointer to a `timespec` to store the remainder
 * @return the corresponding kernel timeout
 */
static inline k_timeout_t timespec_to_timeout(const struct timespec *req, struct timespec *rem)
{
	k_timeout_t timeout;
	struct timespec temp = SYS_TIMESPEC_NO_WAIT;

	__ASSERT_NO_MSG((req != NULL) && timespec_is_valid(req));

	if (timespec_compare(req, &temp) <= 0) {
		if (rem != NULL) {
			*rem = *req;
		}
		/* equivalent of K_NO_WAIT without including kernel.h */
		timeout.ticks = 0;
		return timeout;
	}

	temp = SYS_TIMESPEC_FOREVER;

	if (timespec_compare(req, &temp) == 0) {
		if (rem != NULL) {
			*rem = SYS_TIMESPEC_NO_WAIT;
		}
		/* equivalent of K_FOREVER without including kernel.h */
		timeout.ticks = K_TICKS_FOREVER;
		return timeout;
	}

	temp = SYS_TIMESPEC_MAX;

	if (timespec_compare(req, &temp) >= 0) {
		/* round down to align to max ticks */
		timeout.ticks = K_TICK_MAX;
	} else {
		/* round up to align to next tick boundary */
		timeout.ticks = CLAMP(k_ns_to_ticks_ceil64(req->tv_nsec) +
					      k_sec_to_ticks_ceil64(req->tv_sec),
				      K_TICK_MIN, K_TICK_MAX);
	}

	if (rem != NULL) {
		timespec_from_timeout(timeout, rem);
		timespec_sub(rem, req);
		timespec_negate(rem);
	}

	return timeout;
}

/**
 * @brief Convert an absolute clock timespec to a kernel timepoint
 *
 * In contrast to @ref timespec_to_timeout, which operates on relative time durations, this
 * function converts the absolute time point described by @p abstime to a @ref k_timepoint_t which
 * is currently specified as a number of ticks relative to system boot.
 *
 * @param abstime absolute time to convert
 * @param clock_id clock by which @p abstime is measured
 * @return the equivalent kernel time point
 */
k_timepoint_t timespec_abs_to_timepoint(uint32_t clock_id, const struct timespec *abstime);

/**
 * @brief Convert an absolute realtime clock timespec to a kernel timepoint
 *
 * In contrast to @ref timespec_to_timeout, which operates on relative time durations, this
 * function converts the absolute time point described by @p abstime to a @ref k_timepoint_t which
 * is currently specified as a number of ticks relative to system boot.
 *
 * Furthermore, this function assumes that @p abstime is defined with respect to the "wall clock",
 * @ref SYS_CLOCK_REALTIME, and that it is defined with respect to the epoch, on January 1, 1970
 * at 00:00:00 UTC.
 *
 * @param abstime absolute time to convert
 * @return the equivalent kernel time point
 */
static inline k_timepoint_t timespec_abs_rt_to_timepoint(const struct timespec *abstime)
{
	return timespec_abs_to_timepoint(SYS_CLOCK_REALTIME, abstime);
}

#if defined(CONFIG_TIMEOUT_64BIT) || defined(__DOXYGEN__)
/**
 * @brief Convert an absolute clock timespec directly to an absolute kernel timeout
 *
 * This function converts the absolute time point described by @p abstime, measured against the
 * clock @p clock_id, to an absolute @ref k_timeout_t (as generated by `K_TIMEOUT_ABS_TICKS()`).
 * The result may be passed to any kernel API that accepts a @ref k_timeout_t and expires
 * immediately after the system uptime reaches the deadline. Deadlines already in the past expire
 * immediately.
 *
 * The conversion is performed coherently, in a single step: @ref SYS_CLOCK_MONOTONIC deadlines
 * convert directly to uptime ticks without sampling "now" at all, and @ref SYS_CLOCK_REALTIME
 * deadlines require only one read of the realtime clock offset. Prefer this function for arming
 * absolute timeouts. In particular, do not convert via @ref timespec_abs_to_timepoint followed by
 * `sys_timepoint_timeout()` for that purpose - the latter yields a *relative* timeout by
 * re-sampling the current time, re-introducing conversion variance on every use.
 *
 * @note For @ref SYS_CLOCK_REALTIME deadlines, the realtime clock offset is captured at
 * conversion time; a subsequent `sys_clock_settime()` does not re-target timeouts that were
 * already armed with the returned value.
 *
 * @param clock_id the clock against which @p abstime is measured (@ref SYS_CLOCK_MONOTONIC or
 * @ref SYS_CLOCK_REALTIME)
 * @param abstime the absolute time point to convert (must be a valid timespec)
 * @return the equivalent absolute kernel timeout
 *
 * @kconfig_dep{CONFIG_TIMEOUT_64BIT}
 */
k_timeout_t timespec_abs_to_timeout(uint32_t clock_id, const struct timespec *abstime);
#endif /* defined(CONFIG_TIMEOUT_64BIT) || defined(__DOXYGEN__) */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_TIMEUTIL_H_ */
