/*
 * Copyright (c) 2018-2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* The event prepare pipeline uses only the ULL prepare queue and the ticker,
 * so the LLL implementations share it rather than each keeping a copy.
 */

#include <stdint.h>
#include <stdbool.h>
#include <errno.h>

#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>
#include <zephyr/devicetree.h>

#include "hal/ccm.h"
#include "hal/radio.h"
#include "hal/ticker.h"

#include "util/mem.h"
#include "util/memq.h"
#include "util/mayfly.h"

#include "ticker/ticker.h"

#include "lll.h"
#include "lll/lll_vendor.h"
#include "lll_clock.h"
#include "lll/lll_internal.h"

#include "hal/debug.h"

#if defined(HAL_IRQ_PRIO_MAX)
BUILD_ASSERT((CONFIG_BT_CTLR_LLL_PRIO <= HAL_IRQ_PRIO_MAX) &&
	     (CONFIG_BT_CTLR_ULL_HIGH_PRIO <= HAL_IRQ_PRIO_MAX) &&
	     (CONFIG_BT_CTLR_ULL_LOW_PRIO <= HAL_IRQ_PRIO_MAX),
	     "Controller IRQ priority exceeds the CPU's maximum priority level");
#endif /* HAL_IRQ_PRIO_MAX */

static struct {
	struct {
		void              *param;
		lll_is_abort_cb_t is_abort_cb;
		lll_abort_cb_t    abort_cb;
		uint32_t          ticks_at_expire;
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER)
		uint32_t          ticks_drift;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER
	*/
		uint32_t          remainder;
		uint16_t          lazy;
		uint8_t           has_margin:1;
	} curr;

#if defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
	struct {
		uint8_t volatile lll_count;
		uint8_t          ull_count;
	} done;
#endif /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
} event;

static inline bool is_done_sync(void);
#if defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
static inline void done_inc(void);
#else /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
static void mfy_ull_prepare_dequeue(void *param);
#endif /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
static inline bool is_ready_yield(const struct lll_event *ready);
static inline struct lll_event *prepare_dequeue_iter_ready_get(void **idx);
static inline struct lll_event *resume_enqueue(lll_is_abort_cb_t is_abort_cb,
					       lll_abort_cb_t abort_cb, lll_prepare_cb_t resume_cb,
					       void *param, uint32_t ticks_at_expire);

#if !defined(CONFIG_BT_CTLR_LOW_LAT)
static uint32_t preempt_ticker_start(struct lll_event *first,
				     struct lll_event *prev,
				     struct lll_event *next);
static uint32_t preempt_ticker_stop(void);
static void preempt_ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
			      uint32_t remainder, uint16_t lazy, uint8_t force,
			      void *param);
static void preempt(void *param);
#else /* CONFIG_BT_CTLR_LOW_LAT */
#if (CONFIG_BT_CTLR_LLL_PRIO == CONFIG_BT_CTLR_ULL_LOW_PRIO)
static void mfy_ticker_job_idle_get(void *param);
static void ticker_op_job_disable(uint32_t status, void *op_context);
#endif
#endif /* CONFIG_BT_CTLR_LOW_LAT */

void lll_prepare_pipeline_init(void)
{
	event.curr.abort_cb = NULL;
}

void lll_disable(void *param)
{
	/* LLL disable of current event, done is generated */
	if (!param || (param == event.curr.param)) {
		if (event.curr.abort_cb && event.curr.param) {
			event.curr.abort_cb(NULL, event.curr.param);
		} else {
			LL_ASSERT_ERR(!param);
		}
	}
	{
		struct lll_event *next;
		void *idx;

		idx = NULL;
		next = ull_prepare_dequeue_iter(&idx);
		while (next) {
			if (!next->is_aborted &&
			    (!param || (param == next->prepare_param.param))) {
				next->is_aborted = 1;
				next->abort_cb(&next->prepare_param, NULL);

#if !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
				/* NOTE: abort_cb called lll_done which modifies
				 *       the prepare pipeline hence re-iterate
				 *       through the prepare pipeline.
				 */
				idx = NULL;
#endif /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
			} else if (!idx) {
				break;
			}

			next = ull_prepare_dequeue_iter(&idx);
		}
	}
}

int lll_prepare_done(void *param)
{
#if defined(CONFIG_BT_CTLR_LOW_LAT) && \
	    (CONFIG_BT_CTLR_LLL_PRIO == CONFIG_BT_CTLR_ULL_LOW_PRIO)
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, mfy_ticker_job_idle_get};
	uint32_t ret;

	ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_ULL_LOW,
			     1, &mfy);
	if (ret) {
		return -EFAULT;
	}

	return 0;
#else
	return 0;
#endif /* CONFIG_BT_CTLR_LOW_LAT */
}

#if !defined(CONFIG_BT_CTLR_LOW_LAT) && !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
/* Prepares are being cancelled while the current event is being aborted */
static bool is_done_dequeue_defer;
#endif /* !CONFIG_BT_CTLR_LOW_LAT && !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */

int lll_done(void *param)
{
	struct lll_event *next;
	struct ull_hdr *ull;
	void *evdone;

	/* Assert if param supplied without a pending prepare to cancel. */
	next = ull_prepare_dequeue_get();
	LL_ASSERT_ERR(!param || next);

	/* check if current LLL event is done */
	if (param == NULL) {
		/* Reset current event instance */
		LL_ASSERT_ERR(event.curr.abort_cb);
		event.curr.abort_cb = NULL;

		/* Reset current event param */
		param = event.curr.param;
		event.curr.param = NULL;

		/* Resume events will have set event.curr.param to NULL, these
		 * should not generate done events.
		 */
		if (param) {
			ull = HDR_LLL2ULL(param);
		} else {
			ull = NULL;
		}

		if (IS_ENABLED(CONFIG_BT_CTLR_LOW_LAT) &&
		    (CONFIG_BT_CTLR_LLL_PRIO == CONFIG_BT_CTLR_ULL_LOW_PRIO)) {
			mayfly_enable(TICKER_USER_ID_LLL,
				      TICKER_USER_ID_ULL_LOW,
				      1);
		}

		DEBUG_RADIO_CLOSE(0);
	} else {
		ull = HDR_LLL2ULL(param);
	}

#if !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, mfy_ull_prepare_dequeue};
	bool is_dequeue = true;

#if !defined(CONFIG_BT_CTLR_LOW_LAT)
	/* A prepare cancelled while the current event is being aborted is dequeued when the
	 * aborted current event is done, a dequeue before that would only place the ready
	 * prepare back in the pipeline.
	 */
	is_dequeue = !is_done_dequeue_defer || (event.curr.abort_cb == NULL);
#endif /* !CONFIG_BT_CTLR_LOW_LAT */

	if (is_dequeue) {
		(void)mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, 1U, &mfy);
	}
#else /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
	done_inc();
#endif /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */

#if defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
	struct event_done_extra *extra;
	uint8_t result;

	/* TODO: Pass from calling function */
	result = DONE_COMPLETED;

	lll_done_score(param, result);

	extra = ull_event_done_extra_get();
	LL_ASSERT_ERR(extra);

	/* Set result in done extra data - type was set by the role */
	extra->result = result;
#endif /* CONFIG_BT_CTLR_JIT_SCHEDULING */

	/* Let ULL know about LLL event done */
	evdone = ull_event_done(ull);
	LL_ASSERT_ERR(evdone);

	return 0;
}

#if defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
void lll_done_ull_inc(void)
{
	LL_ASSERT_ERR(event.done.ull_count != event.done.lll_count);
	event.done.ull_count++;
}
#endif /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */

bool lll_is_done(void *param, bool *is_resume)
{
	/* NOTE: Current radio event when preempted could put itself in resume
	 *       into the prepare pipeline in which case event.curr.param would
	 *       be set to NULL.
	 */
	*is_resume = (param != event.curr.param);

	return !event.curr.abort_cb;
}

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER)
/* Enqueue the current event back into the prepare pipeline, as a deferred event or as a
 * resume event, to be resumed using resume_cb after the pending events in the pipeline
 * have used the radio. The ticks_at_expire is set to ticks_resume after the event anchor,
 * i.e. ticks_at_expire less ticks_drift, and accounted as drift, placing the deferred event
 * in the pipeline in the order of its resume time. The caller is responsible for closing
 * the radio use of the current event, the current event does not generate a done event.
 *
 * With is_yield set, the event is enqueued as a normal prepare that a resume prepare in the
 * pipeline is dequeued before, and the preempt timeout of the event preempts the resume
 * prepare at the resume time.
 */
void lll_defer(lll_prepare_cb_t resume_cb, uint8_t is_resume, uint8_t is_yield,
	       uint32_t ticks_resume)
{
	struct lll_prepare_param prepare_param;
	struct lll_event *next;

	prepare_param.ticks_at_expire = (event.curr.ticks_at_expire - event.curr.ticks_drift +
					 ticks_resume) & HAL_TICKER_CNTR_MASK;
	prepare_param.ticks_drift = ticks_resume;
	prepare_param.remainder = event.curr.remainder;
	prepare_param.lazy = event.curr.lazy;
	prepare_param.force = 0U;
	prepare_param.defer = (is_yield == 0U) ? 1U : 0U;
	prepare_param.param = event.curr.param;

	/* Remove parameter assignment from currently active radio event so that done event
	 * is not generated.
	 */
	event.curr.param = NULL;

	/* Enqueue as deferred, resume or yielded event */
	next = ull_prepare_enqueue(event.curr.is_abort_cb, event.curr.abort_cb,
				   &prepare_param, resume_cb, is_resume);
	LL_ASSERT_ERR(next);

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	next->is_yield = is_yield;
#else /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
	LL_ASSERT_DBG(is_yield == 0U);
#endif /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER
	*/

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
/* Check if the preempt timeout of an event is later than the current ticks plus a margin */
static bool is_preempt_after(const struct lll_event *e, uint32_t ticks_margin)
{
	uint32_t ticks_at_preempt;
	uint32_t ticks_diff;
	uint32_t ticks_now;

	ticks_at_preempt = e->prepare_param.ticks_at_expire +
			   HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US) -
			   HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_PREEMPT_MIN_US);
	ticks_now = ticker_ticks_now_get() + ticks_margin;

	ticks_diff = ticker_ticks_diff_get(ticks_at_preempt & HAL_TICKER_CNTR_MASK,
					   ticks_now & HAL_TICKER_CNTR_MASK);

	return (ticks_diff != 0U) && ((ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U);
}

/* Check if the preempt timeout of a yielded event is later than the overhead to resume
 * another event, i.e. another event can use the radio before the yielded event resumes.
 */
bool lll_is_yield_early(const struct lll_event *e)
{
	return is_preempt_after(e, HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_RESUME_US));
}

/* Check if the preempt timeout of a ready event has expired */
bool lll_is_preempt_expired(const struct lll_event *e)
{
	return !is_preempt_after(e, 0U);
}
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

int lll_prepare_resolve(lll_is_abort_cb_t is_abort_cb, lll_abort_cb_t abort_cb,
			lll_prepare_cb_t prepare_cb,
			struct lll_prepare_param *prepare_param,
			uint8_t is_resume, uint8_t is_dequeue)
{
	struct lll_event *ready_short;
	struct lll_event *ready;
	struct lll_event *next;
	void *idx;
	int err;

	/* Find the ready prepare in the pipeline */
	idx = NULL;
	ready = prepare_dequeue_iter_ready_get(&idx);

	/* Find any short prepare */
	if ((is_resume == 0U) && (ready != NULL)) {
		uint32_t diff;

		diff = ticker_ticks_diff_get(prepare_param->ticks_at_expire,
					     ready->prepare_param.ticks_at_expire);
		if (((is_dequeue == 0U) || (diff != 0U)) &&
		    ((diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U)) {
			ready_short = ready;
		} else {
			ready_short = NULL;
			ready = NULL;
		}
	} else {
		ready_short = NULL;
	}

	/* Current event active or another prepare is ready in the pipeline */
	if (((is_dequeue == 0U) && (is_done_sync() == 0U)) ||
	    (event.curr.abort_cb != NULL) ||
	    (ready_short != NULL) ||
	    ((ready != NULL) && (is_resume != 0U) && !is_ready_yield(ready)) ||
	    ((!IS_ENABLED(CONFIG_BT_CTLR_RADIO_TIMER_ISR) || (ready != NULL)) &&
	     (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN) && (prepare_param->defer == 0U) &&
	      (event.curr.has_margin == 0U) && (is_resume == 0U)))) {
#if defined(CONFIG_BT_CTLR_LOW_LAT)
		lll_prepare_cb_t resume_cb = NULL;
#endif /* CONFIG_BT_CTLR_LOW_LAT */

		if (IS_ENABLED(CONFIG_BT_CTLR_LOW_LAT) && event.curr.param) {
			/* early abort */
			event.curr.abort_cb(NULL, event.curr.param);
		}

		/* Store the next prepare for deferred call */
		next = ull_prepare_enqueue(is_abort_cb, abort_cb, prepare_param,
					   prepare_cb, is_resume);
		LL_ASSERT_ERR(next);

#if !defined(CONFIG_BT_CTLR_LOW_LAT)
		if (is_resume || prepare_param->defer) {
			return -EINPROGRESS;
		}

		if (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN)) {
			if ((event.curr.abort_cb != NULL) && (event.curr.param != NULL)) {
				event.curr.has_margin = 0U;
			}
		}

		/* Find any short prepare */
		if (ready_short) {
			ready = ready_short;
		}

		/* Always start preempt timeout for first prepare in pipeline */
		struct lll_event *first = ready ? ready : next;
		uint32_t ret;

		/* Start the preempt timeout */
		ret  = preempt_ticker_start(first, ready, next);
		LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
			      (ret == TICKER_STATUS_BUSY));

#else /* CONFIG_BT_CTLR_LOW_LAT */
		next = NULL;
		while (ready) {
			if (!ready->is_aborted) {
				if (event.curr.param == ready->prepare_param.param) {
					ready->is_aborted = 1;
					ready->abort_cb(&ready->prepare_param, NULL);
				} else {
					next = ready;
				}
			} else if (!idx) {
				break;
			}

			ready = ull_prepare_dequeue_iter(&idx);
		}

		if (next) {
			/* check if resume requested by curr */
			err = event.curr.is_abort_cb(NULL, event.curr.param,
						     &resume_cb);
			LL_ASSERT_DBG(err);

			if (err == -EAGAIN) {
				void *curr_param;

				/* Remove parameter assignment from currently active radio event so
				 * that done event is not generated.
				 */
				curr_param = event.curr.param;
				event.curr.param = NULL;

				next = resume_enqueue(event.curr.is_abort_cb, event.curr.abort_cb,
						      resume_cb, curr_param,
						      event.curr.ticks_at_expire);
				LL_ASSERT_ERR(next);
			} else {
				LL_ASSERT_ERR(err == -ECANCELED);
			}
		}
#endif /* CONFIG_BT_CTLR_LOW_LAT */

		return -EINPROGRESS;
	}

	LL_ASSERT_ERR(!ready || (&ready->prepare_param == prepare_param) ||
		      ((is_resume != 0U) && is_ready_yield(ready)));

	event.curr.param = prepare_param->param;
	event.curr.ticks_at_expire = prepare_param->ticks_at_expire;
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER)
	event.curr.ticks_drift = prepare_param->ticks_drift;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER
	*/
	event.curr.remainder = prepare_param->remainder;
	event.curr.lazy = prepare_param->lazy;
	event.curr.is_abort_cb = is_abort_cb;
	event.curr.abort_cb = abort_cb;

	/* Next prepare needs margin */
	if (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN)) {
		event.curr.has_margin = 0U;
	}

	err = prepare_cb(prepare_param);

	if (!IS_ENABLED(CONFIG_BT_CTLR_ASSERT_OVERHEAD_START) &&
	    (err == -ECANCELED)) {
		err = 0;
	}

#if !defined(CONFIG_BT_CTLR_LOW_LAT)
	uint32_t ret;

	/* NOTE: preempt timeout started prior for the current event that has
	 *       its prepare that is now invoked is not explicitly stopped here.
	 *       If there is a next prepare event in pipeline, then the prior
	 *       preempt timeout if started will be stopped before starting
	 *       the new preempt timeout. Refer to implementation in
	 *       preempt_ticker_start().
	 */

	/* Find next prepare needing preempt timeout to be setup */
	idx = NULL;
	next = prepare_dequeue_iter_ready_get(&idx);
	if (!next) {
		return err;
	}

	/* Start the preempt timeout */
	ret = preempt_ticker_start(next, NULL, next);
	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
		      (ret == TICKER_STATUS_BUSY));
#endif /* !CONFIG_BT_CTLR_LOW_LAT */

	return err;
}

static inline bool is_done_sync(void)
{
#if defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
	return event.done.lll_count == event.done.ull_count;
#else /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
	return true;
#endif /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
}

#if defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
static inline void done_inc(void)
{
	event.done.lll_count++;
	LL_ASSERT_ERR(event.done.lll_count != event.done.ull_count);
}

#else /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
static void mfy_ull_prepare_dequeue(void *param)
{
	ull_prepare_dequeue(TICKER_USER_ID_LLL);
}
#endif /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */

/* A yielded event, until its preempt timeout, does not hold back a resume prepare */
static inline bool is_ready_yield(const struct lll_event *ready)
{
#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	return ready->is_yield != 0U;
#else /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
	ARG_UNUSED(ready);

	return false;
#endif /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
}

static inline struct lll_event *prepare_dequeue_iter_ready_get(void **idx)
{
	struct lll_event *ready;

	ready = ull_prepare_dequeue_iter(idx);
	while ((ready != NULL) && ((ready->is_aborted != 0U) || (ready->is_resume != 0U) ||
				   (ready->prepare_param.defer != 0U))) {
		if (!*idx) {
			ready = NULL;
			break;
		}

		ready = ull_prepare_dequeue_iter(idx);
	}

	return ready;
}

static inline struct lll_event *resume_enqueue(lll_is_abort_cb_t is_abort_cb,
					       lll_abort_cb_t abort_cb, lll_prepare_cb_t resume_cb,
					       void *param, uint32_t ticks_at_expire)
{
	struct lll_prepare_param prepare_param = {0};

	prepare_param.param = param;
	prepare_param.ticks_at_expire = ticks_at_expire;
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER)
	/* Retain the drift of the current event so that the resume can calculate its offset
	 * from the event anchor.
	 */
	prepare_param.ticks_drift = event.curr.ticks_drift;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER
	*/

	return ull_prepare_enqueue(is_abort_cb, abort_cb, &prepare_param, resume_cb, 1U);
}

#if !defined(CONFIG_BT_CTLR_LOW_LAT)
static uint8_t volatile preempt_start_req;
static uint8_t preempt_start_ack;
static uint8_t volatile preempt_stop_req;
static uint8_t preempt_stop_ack;
static uint8_t preempt_req;
static uint8_t volatile preempt_ack;
static uint8_t volatile preempt_start_resched;

/* Start the preempt timeout of the first ready prepare, requested while a preempt timeout
 * ticker start was pending.
 */
static void preempt_resched(void *param)
{
	struct lll_event *ready;
	uint32_t ret;
	void *idx;

	ARG_UNUSED(param);

	/* Preempt timeout has expired, or a stop or start is pending */
	if ((preempt_req == preempt_ack) || (preempt_start_req != preempt_start_ack) ||
	    (preempt_stop_req != preempt_stop_ack)) {
		return;
	}

	idx = NULL;
	ready = prepare_dequeue_iter_ready_get(&idx);
	if (ready == NULL) {
		return;
	}

	ret = preempt_ticker_start(ready, NULL, ready);
	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) || (ret == TICKER_STATUS_BUSY));
}

static void ticker_stop_op_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	LL_ASSERT_ERR(preempt_stop_req != preempt_stop_ack);
	preempt_stop_ack = preempt_stop_req;

	/* We do not fail on status not being success because under scenarios
	 * where there is ticker_start then ticker_stop and then ticker_start,
	 * the call to ticker_stop will fail and this is acceptable.
	 * Also, the preempt_req and preempt_ack would not be update as the
	 * ticker_start was not processed before ticker_stop. Hence, it is
	 * safe to reset preempt_req and preempt_ack here.
	 */
	if (status == TICKER_STATUS_SUCCESS) {
		LL_ASSERT_ERR(preempt_req != preempt_ack);
	}

	preempt_req = preempt_ack;
}

static void ticker_start_op_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);
	LL_ASSERT_ERR(status == TICKER_STATUS_SUCCESS);

	/* Increase preempt requested count before acknowledging that the
	 * ticker start operation for the preempt timeout has been handled.
	 */
	LL_ASSERT_ERR(preempt_req == preempt_ack);
	preempt_req++;

	/* Increase preempt start ack count, to acknowledge that the ticker
	 * start operation has been handled.
	 */
	LL_ASSERT_ERR(preempt_start_req != preempt_start_ack);
	preempt_start_ack = preempt_start_req;

	/* An earlier preempt timeout was requested while the start was pending */
	if (preempt_start_resched != 0U) {
		static memq_link_t link;
		static struct mayfly mfy = {0, 0, &link, NULL, preempt_resched};
		uint32_t ret;

		preempt_start_resched = 0U;

		ret = mayfly_enqueue(TICKER_USER_ID_ULL_LOW, TICKER_USER_ID_LLL, 0U, &mfy);
		LL_ASSERT_ERR(!ret);
	}
}

static void isr_radio_tmr_cb(void *param, uint8_t chain)
{
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, preempt};
	uint32_t ret;

	LL_ASSERT_ERR(preempt_ack != preempt_req);
	preempt_ack = preempt_req;

	mfy.param = param;
	ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, chain, &mfy);
	LL_ASSERT_ERR(!ret || chain);
}

static uint32_t preempt_ticker_start(struct lll_event *first,
				     struct lll_event *prev,
				     struct lll_event *next)
{
	const struct lll_prepare_param *p;
	static uint32_t ticks_at_preempt;
	uint32_t ticks_at_preempt_new;
	uint32_t preempt_anchor;
	struct ull_hdr *ull;
	uint32_t preempt_to;
	uint32_t ret;

	/* Do not request to start preempt timeout if already requested.
	 *
	 * Check if there is pending preempt timeout start requested or if
	 * preempt timeout ticker has already been scheduled.
	 */
	if ((preempt_start_req != preempt_start_ack) ||
	    (preempt_req != preempt_ack)) {
		uint32_t diff;

		/* Calc the preempt timeout */
		p = &next->prepare_param;
		ull = HDR_LLL2ULL(p->param);
		preempt_anchor = p->ticks_at_expire;
		preempt_to = HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US) -
			     HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_PREEMPT_MIN_US);

		ticks_at_preempt_new = preempt_anchor + preempt_to;
		ticks_at_preempt_new &= HAL_TICKER_CNTR_MASK;

		/* Check for short preempt timeouts */
		diff = ticker_ticks_diff_get(ticks_at_preempt_new,
					     ticks_at_preempt);
		if ((!IS_ENABLED(CONFIG_BT_CTLR_RADIO_TIMER_ISR) || (diff != 0U)) &&
		    ((diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U)) {
			return TICKER_STATUS_SUCCESS;
		}

		if (IS_ENABLED(CONFIG_BT_CTLR_RADIO_TIMER_ISR)) {
			LL_ASSERT_ERR(preempt_ack != preempt_req);
			preempt_ack = preempt_req;
		} else if (preempt_start_req != preempt_start_ack) {
			/* A pending preempt ticker start cannot be stopped, ticker_job processes
			 * stop operations before start operations. Start the earlier preempt
			 * timeout when the pending start has been handled.
			 */
			preempt_start_resched = 1U;

			return TICKER_STATUS_SUCCESS;
		} else {
			/* Stop any scheduled preempt ticker */
			ret = preempt_ticker_stop();
			LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
				      (ret == TICKER_STATUS_BUSY));
		}

		/* Schedule short preempt timeout */
		first = next;
	} else {
		/* Calc the preempt timeout */
		p = &first->prepare_param;
		ull = HDR_LLL2ULL(p->param);
		preempt_anchor = p->ticks_at_expire;
		preempt_to = HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US) -
			     HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_PREEMPT_MIN_US);

		ticks_at_preempt_new = preempt_anchor + preempt_to;
		ticks_at_preempt_new &= HAL_TICKER_CNTR_MASK;
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_RADIO_TIMER_ISR)) {
		uint32_t ticks_at_start = radio_tmr_start_get();
		uint32_t ticks_offset;

		ticks_at_preempt = ticks_at_preempt_new;

		LL_ASSERT_ERR(preempt_req == preempt_ack);
		preempt_req++;

		ticks_offset = ticker_ticks_diff_get(ticks_at_preempt_new, ticks_at_start);
		if ((ticks_offset & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U) {
			uint32_t offset_us;
			uint32_t start_us;

			offset_us = HAL_TICKER_TICKS_TO_US(ticks_offset);
			start_us = radio_tmr_isr_set(offset_us, isr_radio_tmr_cb,
						     first->prepare_param.param);
			ARG_UNUSED(start_us);
		} else {
			(void)radio_tmr_isr_clear(NULL);

			isr_radio_tmr_cb(first->prepare_param.param, 1U);
		}

		return TICKER_STATUS_SUCCESS;
	}

	preempt_start_req++;

	ticks_at_preempt = ticks_at_preempt_new;

	/* Setup pre empt timeout */
	ret = ticker_start(TICKER_INSTANCE_ID_CTLR,
			   TICKER_USER_ID_LLL,
			   TICKER_ID_LLL_PREEMPT,
			   preempt_anchor,
			   preempt_to,
			   TICKER_NULL_PERIOD,
			   TICKER_NULL_REMAINDER,
			   TICKER_NULL_LAZY,
			   TICKER_NULL_SLOT,
			   preempt_ticker_cb, first->prepare_param.param,
			   ticker_start_op_cb, NULL);

	return ret;
}

static uint32_t preempt_ticker_stop(void)
{
	uint32_t ret;

	/* Do not request to stop preempt timeout if already requested or
	 * has expired
	 */
	if ((preempt_stop_req != preempt_stop_ack) ||
	    (preempt_req == preempt_ack)) {
		return TICKER_STATUS_SUCCESS;
	}

	preempt_stop_req++;

	ret = ticker_stop(TICKER_INSTANCE_ID_CTLR,
			  TICKER_USER_ID_LLL,
			  TICKER_ID_LLL_PREEMPT,
			  ticker_stop_op_cb, NULL);

	return ret;
}

static void preempt_ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
			      uint32_t remainder, uint16_t lazy, uint8_t force,
			      void *param)
{
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, preempt};
	uint32_t ret;

	LL_ASSERT_ERR(preempt_ack != preempt_req);
	preempt_ack = preempt_req;

	mfy.param = param;
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH, TICKER_USER_ID_LLL, 0U, &mfy);
	LL_ASSERT_ERR(!ret);
}

static void preempt(void *param)
{
	lll_prepare_cb_t curr_resume_cb;
	struct lll_event *ready;
	uint8_t is_yield;
	int err_yield;
	void *idx;
	int err;

	is_yield = 0U;

	/* No event to abort */
	if (!event.curr.abort_cb || !event.curr.param) {
		/* When a radio event is placed back in the prepare pipeline as
		 * resume prepare and a done event is not to be generated; in
		 * these cases, event.curr.abort_cb is not NULL, but
		 * event.curr.param is NULL. Let us setup the preempt timeout to
		 * ensure the margin for certain.
		 */
		if (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN)) {
			if (event.curr.abort_cb == NULL) {
				/* Previous event is done before the prepare margin for
				 * the event ready in the pipeline when we are here now.
				 */
				LL_ASSERT_DBG(event.curr.has_margin == 0U);
				event.curr.has_margin = 1U;

				/* Execute the enqueued ready LLL prepare callbacks */
				ull_prepare_dequeue(TICKER_USER_ID_LLL);
			}
		}

		return;
	}

	/* Find a prepare that is ready and not a resume */
	idx = NULL;
	ready = prepare_dequeue_iter_ready_get(&idx);
	if (!ready) {
		/* No ready prepare */
		return;
	}

	/* Preemptor not in pipeline */
	if (ready->prepare_param.param != param) {
		uint32_t ret;

		/* Start the preempt timeout for ready event */
		ret = preempt_ticker_start(ready, NULL, ready);
		LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
			      (ret == TICKER_STATUS_BUSY));

		return;
	}

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	/* Yielded event is due, it is no more dequeued after resume prepares */
	is_yield = ready->is_yield;
	ready->is_yield = 0U;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	/* Check if current event want to continue */
	err = event.curr.is_abort_cb(ready->prepare_param.param, event.curr.param, &curr_resume_cb);
	/* A yielded ready event preempts at its next subevent, or is enqueued back as deferred
	 * event when the current event does not want to be cancelled or when the yielded event
	 * does not want to cancel the current event.
	 */
	err_yield = 0;
	if (is_yield != 0U) {
		if ((err == -EBUSY) || (event.curr.param == ready->prepare_param.param)) {
			err_yield = -EAGAIN;
		} else {
			lll_prepare_cb_t yield_resume_cb = ready->prepare_cb;

			err_yield = ready->is_abort_cb(NULL, ready->prepare_param.param,
						       &yield_resume_cb);
			LL_ASSERT_ERR(yield_resume_cb == ready->prepare_cb);
		}

		if ((err_yield == -EAGAIN) && ((err == -ECANCELED) || (err == -EAGAIN))) {
			err = 0;
		}
	}

	if ((err == 0U) || (err == -EBUSY) || (err == -EINPROGRESS)) {
		uint32_t ret;

		/* Returns 0 to continue the current event, -EINPROGRESS to resume after the
		 * preemptor (ready) event. The ready event's prepare callback is passed to its
		 * is_abort_cb, to be retained or replaced when it is enqueued back as deferred.
		 */
		lll_prepare_cb_t ready_resume_cb = ready->prepare_cb;

		/* Check if curr and next ready event are different state/role  */
		if (event.curr.param != ready->prepare_param.param) {
			int err_ready;

			/* Check if ready event want to continue, a yielded event resumes unless the
			 * current event does not want to be cancelled, then the yielded event is
			 * enqueued back as deferred event.
			 */
			if (is_yield != 0U) {
				err_ready = err_yield;
			} else {
				err_ready = ready->is_abort_cb(NULL, ready->prepare_param.param,
							       &ready_resume_cb);
			}
			if ((err_ready == 0U) || (err_ready == -EBUSY) ||
			    (err_ready == -EINPROGRESS)) {
				/* Preemptor (ready) event wants to cancel the current event */
				if (err == -EBUSY) {
					/* Preemptee does not want to be cancelled */
					err = 0U;

					goto preempt_cancel_ready;

				} else if (err == -EINPROGRESS) {
					/* Preemptee wants to continue after the preemptor */
					err = -EINPROGRESS;

				} else {
					/* Preemptee be cancelled before preemptor */
					err = -ECANCELED;
				}

				goto preempt_cancel_curr;
			}

			err = err_ready;
		}

preempt_cancel_ready:
		if (err == -EBUSY) {
			/* Returns -EBUSY when ready is not able to abort current event, but wants
			 * to be deferred.
			 */
			ready->prepare_param.defer = 1U;

			goto preempt_start_ready;

		} else if (err == -EAGAIN) {
			LL_ASSERT_ERR(ready_resume_cb != NULL);

			/* Returns -EAGAIN when ready is not able to abort current event, but wants
			 * to be enqueued back as deferred event.
			 */
			ready->prepare_param.defer = 1U;

			/* We pass both parameters to differentiate between lll_disable and
			 * -ECANCEL related abort_cb() call, versus -EAGAIN related ready being
			 * abort_cb() call.
			 */
			ready->abort_cb(&ready->prepare_param, ready->prepare_param.param);

			/* Retain the ready event in its place in the pipeline as deferred event,
			 * an aborted event is released only when the current event is done, the
			 * pipeline would otherwise exhaust while a long current event defers the
			 * ready events of successive intervals.
			 */
			ready->prepare_cb = ready_resume_cb;

			goto preempt_start_ready;

		} else {
			/* Returns -ECANCELED by ready, -EINPROGRESS or 0 by curr event */
			LL_ASSERT_ERR((err == 0) || (err == -ECANCELED) || (err == -EINPROGRESS));
		}

		/* Let preemptor LLL know about the cancelled prepare */
		ready->is_aborted = 1;
		ready->abort_cb(&ready->prepare_param, NULL);

preempt_start_ready:
		/* Find next prepare that is ready and not a resume */
		ready = prepare_dequeue_iter_ready_get(&idx);
		if (ready == NULL) {
			/* No ready prepare */
			return;
		}

		/* Start the preempt timeout for next ready prepare */
		ret = preempt_ticker_start(ready, NULL, ready);
		LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
			      (ret == TICKER_STATUS_BUSY));

		return;

	} else if (err == -EAGAIN) {
		/* Returns -EAGAIN to be placed back in pipeline as resume event */

	} else {
		/* Returns -ECANCELED to have current event aborted */
		LL_ASSERT_ERR(err == -ECANCELED);
	}

preempt_cancel_curr:
	if (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN)) {
		/* Here prepare margin has expired while a previous event is
		 * active, set the flag and proceed with abort.
		 */
		LL_ASSERT_DBG(event.curr.has_margin == 0U);
		event.curr.has_margin = 1U;
	}

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	/* Dequeue the preemptor first when the current event is done, deferred and normal
	 * prepares placed before it would delay it beyond its event overhead.
	 */
	ull_prepare_dequeue_first_set(ready);
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	/* Abort the current event */
	event.curr.abort_cb(NULL, event.curr.param);

	if (err == -EINPROGRESS) {
		struct lll_prepare_param prepare_param;
		struct lll_event *next;

		/* Returns -EINPROGRESS when current is aborted but wants to be enqueued back as
		 * deferred event.
		 */
		prepare_param.ticks_at_expire = ready->prepare_param.ticks_at_expire;
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER) || \
	defined(CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER)
		prepare_param.ticks_drift = event.curr.ticks_drift;
		prepare_param.ticks_drift +=
			ticker_ticks_diff_get(ready->prepare_param.ticks_at_expire,
					      event.curr.ticks_at_expire);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_CENTRAL_ISO_SLOT_WINDOW_JITTER ||
	* CONFIG_BT_CTLR_PERIPHERAL_ISO_SLOT_WINDOW_JITTER
	*/
		prepare_param.remainder = event.curr.remainder;
		prepare_param.lazy = event.curr.lazy;
		prepare_param.force = 0U;
		prepare_param.defer = 1U;
		prepare_param.param = event.curr.param;

		/* Remove parameter assignment from currently active radio event so that done event
		 * is not generated.
		 */
		event.curr.param = NULL;

		/* Enqueue as deferred event */
		next = ull_prepare_enqueue(event.curr.is_abort_cb, event.curr.abort_cb,
					   &prepare_param, curr_resume_cb, 0U);
		LL_ASSERT_ERR(next);

	} else if (err == -EAGAIN) {
		lll_is_abort_cb_t is_abort_cb;
		uint32_t ticks_at_expire;
		lll_abort_cb_t abort_cb;
		struct lll_event *iter;
		void *curr_param;
		void *iter_idx;

		LL_ASSERT_ERR(curr_resume_cb != NULL);

		if (IS_ENABLED(CONFIG_BT_CTLR_LLL_PREPARE_AT_MARGIN)) {
			event.curr.has_margin = 0U;
		}

		/* Remove parameter assignment from currently active radio event so that done event
		 * is not generated.
		 */
		curr_param = event.curr.param;
		event.curr.param = NULL;

		/* backup is_abort_cb, abort_cb and ticks_at_expire */
		is_abort_cb = event.curr.is_abort_cb;
		abort_cb = event.curr.abort_cb;
		ticks_at_expire = event.curr.ticks_at_expire;

		/* Abort any duplicates so that they get dequeued */
#if !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
		is_done_dequeue_defer = true;
#endif /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
		iter_idx = NULL;
		iter = ull_prepare_dequeue_iter(&iter_idx);
		while (iter) {
			if ((iter->is_aborted == 0U) &&
			    (curr_param == iter->prepare_param.param)) {
				iter->is_aborted = 1;
				iter->abort_cb(&iter->prepare_param, NULL);

#if !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
				/* NOTE: abort_cb called lll_done which modifies
				 *       the prepare pipeline hence re-iterate
				 *       through the prepare pipeline.
				 */
				iter_idx = NULL;
#endif /* CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */
			} else if (!iter_idx) {
				break;
			}

			iter = ull_prepare_dequeue_iter(&iter_idx);
		}
#if !defined(CONFIG_BT_CTLR_LOW_LAT_ULL_DONE)
		is_done_dequeue_defer = false;
#endif /* !CONFIG_BT_CTLR_LOW_LAT_ULL_DONE */

		/* Enqueue as resume event */
		iter = resume_enqueue(is_abort_cb, abort_cb, curr_resume_cb, curr_param,
				      ticks_at_expire);
		LL_ASSERT_ERR(iter);
	} else {
		LL_ASSERT_ERR(err == -ECANCELED);
	}
}
#else /* CONFIG_BT_CTLR_LOW_LAT */

#if (CONFIG_BT_CTLR_LLL_PRIO == CONFIG_BT_CTLR_ULL_LOW_PRIO)
static void mfy_ticker_job_idle_get(void *param)
{
	uint32_t ret;

	/* Ticker Job Silence */
	ret = ticker_job_idle_get(TICKER_INSTANCE_ID_CTLR,
				  TICKER_USER_ID_ULL_LOW,
				  ticker_op_job_disable, NULL);
	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
		      (ret == TICKER_STATUS_BUSY));
}

static void ticker_op_job_disable(uint32_t status, void *op_context)
{
	ARG_UNUSED(status);
	ARG_UNUSED(op_context);

	/* FIXME: */
	if (1 /* _radio.state != STATE_NONE */) {
		mayfly_enable(TICKER_USER_ID_ULL_LOW,
			      TICKER_USER_ID_ULL_LOW, 0);
	}
}
#endif

#endif /* CONFIG_BT_CTLR_LOW_LAT */
