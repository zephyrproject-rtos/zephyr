/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STOP_WRAPS_H_
#define STOP_WRAPS_H_

enum stop_call {
	STOP_ACCEPT,
	STOP_RECV,
	STOP_SENDTO,
	STOP_SENDMSG,
	STOP_BIND,
	STOP_THREAD_CREATE,
	STOP_THREAD_START,
	STOP_CALLS
};

/* Calls made by the calling thread are not tracked from here on. */
void stop_wraps_init(void);

/*
 * Hold the next call of this kind until its thread is joined, and then for
 * CONFIG_NET_SOCKET_MAX_SEND_WAIT more.
 */
void stop_wraps_hold(enum stop_call call);

/*
 * Park the next call of this kind that the thread makes, or any thread with
 * NULL, for good: only an abort ends that thread. A socket call is parked before
 * it runs and k_thread_create() after it returns. STOP_THREAD_START, which needs
 * a thread, parks it after k_thread_start() of the thread it created last.
 */
void stop_wraps_park(enum stop_call call, k_tid_t thread);

/* The thread parked in this kind of call, or NULL */
k_tid_t stop_wraps_parked(enum stop_call call);

/* Hold every bind() from here on until released */
void stop_wraps_hold_bind(void);

void stop_wraps_release_bind(void);

/* Make bind() of this address family fail */
void stop_wraps_fail_bind(int family);

/*
 * Let shutdown() of the socket that this thread waits on succeed `accepted`
 * times, then make it fail
 */
void stop_wraps_refuse_shutdown(k_tid_t thread, int accepted);

/* The thread whose call was held */
k_tid_t stop_wraps_held(enum stop_call call);

/*
 * Make the next close() return delay_ms late. With until_joined, the delay
 * starts once its thread is joined with a timeout.
 */
void stop_wraps_hold_close(uint32_t delay_ms, bool until_joined);

/* Whether the late close() returned and no join of its thread gave up */
bool stop_wraps_late_close_waited_for(void);

int stop_wraps_in_flight(enum stop_call call);

/* Calls made so far, returned or not */
int stop_wraps_entered(enum stop_call call);

/* Socket calls in flight in threads that have not ended */
int stop_wraps_live_calls(void);

/* Closes that failed, or that closed a tracked socket that was not open */
int stop_wraps_bad_closes(void);

/* Closes of a socket that another thread still had a call in flight on */
int stop_wraps_live_closes(void);

int stop_wraps_open_sockets(void);

/*
 * Whether the thread of the late close() received again: 1 after that close
 * returned, -1 before, 0 not at all.
 */
int stop_wraps_reused(void);

#endif /* STOP_WRAPS_H_ */
