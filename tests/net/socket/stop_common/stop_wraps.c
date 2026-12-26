/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/fdtable.h>

#include "stop_wraps.h"

int __real_z_impl_zsock_socket(int family, int type, int proto);
int __real_z_impl_zsock_bind(int sock, const struct net_sockaddr *addr, net_socklen_t addrlen);
int __real_z_impl_zsock_accept(int sock, struct net_sockaddr *addr,
			       net_socklen_t *addrlen);
ssize_t __real_z_impl_zsock_recvfrom(int sock, void *buf, size_t max_len, int flags,
				     struct net_sockaddr *src_addr, net_socklen_t *addrlen);
ssize_t __real_z_impl_zsock_sendto(int sock, const void *buf, size_t len, int flags,
				   const struct net_sockaddr *dest_addr, net_socklen_t addrlen);
ssize_t __real_z_impl_zsock_sendmsg(int sock, const struct net_msghdr *msg, int flags);
int __real_z_impl_zsock_shutdown(int sock, int how);
int __real_zvfs_close(int fd);
k_tid_t __real_z_impl_k_thread_create(struct k_thread *new_thread, k_thread_stack_t *stack,
				      size_t stack_size, k_thread_entry_t entry,
				      void *p1, void *p2, void *p3, int prio, uint32_t options,
				      k_timeout_t delay);
void __real_z_impl_k_wakeup(k_tid_t thread);
int __real_z_impl_k_thread_join(struct k_thread *thread, k_timeout_t timeout);

static k_tid_t test_thread;
static atomic_t in_flight[STOP_CALLS];
static atomic_t entered[STOP_CALLS];
static atomic_t hold[STOP_CALLS];
static k_tid_t held_thread[STOP_CALLS];
static atomic_t held_joined[STOP_CALLS];
static atomic_t park[STOP_CALLS];
static k_tid_t park_by[STOP_CALLS];
static k_tid_t parked[STOP_CALLS];
static k_tid_t created;
static atomic_t hold_bind;
static int fail_bind_family = -1;
static int refused = -1;
static atomic_t accepted_shutdowns;

/* A thread has at most one socket call in flight */
static struct {
	k_tid_t thread;
	int fd;
} calls[32];
static struct k_spinlock calls_lock;

static atomic_t hold_close;
static uint32_t close_delay_ms;
static k_tid_t late_close_thread;
static bool late_close_returned;
static bool late_join_gave_up;
static atomic_t close_needs_join;
static atomic_t close_joined;
static int reused;

static ATOMIC_DEFINE(sockets, ZVFS_OPEN_SIZE);
static ATOMIC_DEFINE(open_sockets, ZVFS_OPEN_SIZE);
static atomic_t bad_closes;
static atomic_t live_closes;

void stop_wraps_init(void)
{
	test_thread = k_current_get();
}

void stop_wraps_hold(enum stop_call call)
{
	(void)atomic_set(&hold[call], 1);
}

void stop_wraps_park(enum stop_call call, k_tid_t thread)
{
	park_by[call] = thread;
	(void)atomic_set(&park[call], 1);
}

k_tid_t stop_wraps_parked(enum stop_call call)
{
	return parked[call];
}

void stop_wraps_hold_bind(void)
{
	(void)atomic_set(&hold_bind, 1);
}

void stop_wraps_release_bind(void)
{
	(void)atomic_set(&hold_bind, 0);
}

void stop_wraps_fail_bind(int family)
{
	fail_bind_family = family;
}

void stop_wraps_refuse_shutdown(k_tid_t thread, int accepted)
{
	(void)atomic_set(&accepted_shutdowns, accepted);

	ARRAY_FOR_EACH(calls, i) {
		if (calls[i].thread == thread) {
			refused = calls[i].fd;
		}
	}

	__ASSERT_NO_MSG(refused >= 0);
}

k_tid_t stop_wraps_held(enum stop_call call)
{
	return held_thread[call];
}

void stop_wraps_hold_close(uint32_t delay_ms, bool until_joined)
{
	close_delay_ms = delay_ms;
	late_close_returned = false;
	late_join_gave_up = false;
	(void)atomic_set(&close_needs_join, until_joined);
	(void)atomic_set(&close_joined, 0);
	(void)atomic_set(&hold_close, 1);
}

bool stop_wraps_late_close_waited_for(void)
{
	return late_close_returned && !late_join_gave_up;
}

int stop_wraps_in_flight(enum stop_call call)
{
	return atomic_get(&in_flight[call]);
}

int stop_wraps_entered(enum stop_call call)
{
	return atomic_get(&entered[call]);
}

static bool alive(k_tid_t thread)
{
	return k_thread_join(thread, K_NO_WAIT) != 0;
}

int stop_wraps_live_calls(void)
{
	int count = 0;

	ARRAY_FOR_EACH(calls, i) {
		if (calls[i].thread != NULL && alive(calls[i].thread)) {
			count++;
		}
	}

	return count;
}

int stop_wraps_bad_closes(void)
{
	return atomic_get(&bad_closes);
}

int stop_wraps_live_closes(void)
{
	return atomic_get(&live_closes);
}

int stop_wraps_open_sockets(void)
{
	int count = 0;

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		if (atomic_test_bit(open_sockets, fd)) {
			count++;
		}
	}

	return count;
}

int stop_wraps_reused(void)
{
	return reused;
}

static bool tracked(void)
{
	return k_current_get() != test_thread;
}

static void opened(int fd)
{
	if (fd < 0) {
		return;
	}

	if (tracked()) {
		atomic_set_bit(sockets, fd);
		atomic_set_bit(open_sockets, fd);
	} else {
		atomic_clear_bit(sockets, fd);
	}
}

static void park_if_asked(enum stop_call call)
{
	if ((park_by[call] == NULL || park_by[call] == k_current_get()) &&
	    atomic_cas(&park[call], 1, 0)) {
		parked[call] = k_current_get();
		k_sleep(K_FOREVER);
	}
}

static int enter(enum stop_call call, int fd)
{
	k_spinlock_key_t key = k_spin_lock(&calls_lock);
	int entry = -1;

	ARRAY_FOR_EACH(calls, i) {
		if (calls[i].thread == NULL) {
			calls[i].thread = k_current_get();
			calls[i].fd = fd;
			entry = i;
			break;
		}
	}

	k_spin_unlock(&calls_lock, key);
	__ASSERT_NO_MSG(entry >= 0);

	(void)atomic_inc(&in_flight[call]);
	(void)atomic_inc(&entered[call]);

	if (atomic_cas(&hold[call], 1, 0)) {
		held_thread[call] = k_current_get();
		while (atomic_get(&held_joined[call]) == 0) {
			k_msleep(10);
		}
		k_msleep(CONFIG_NET_SOCKET_MAX_SEND_WAIT);
	}

	park_if_asked(call);

	return entry;
}

static void leave(enum stop_call call, int entry)
{
	(void)atomic_dec(&in_flight[call]);
	calls[entry].thread = NULL;
}

int __wrap_z_impl_zsock_socket(int family, int type, int proto)
{
	int ret = __real_z_impl_zsock_socket(family, type, proto);

	opened(ret);

	return ret;
}

int __wrap_z_impl_zsock_bind(int sock, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	if (tracked() && atomic_get(&hold_bind) != 0) {
		(void)atomic_inc(&in_flight[STOP_BIND]);
		while (atomic_get(&hold_bind) != 0) {
			k_msleep(10);
		}
		(void)atomic_dec(&in_flight[STOP_BIND]);
	}

	if (tracked() && addr->sa_family == fail_bind_family) {
		errno = EADDRINUSE;
		return -1;
	}

	return __real_z_impl_zsock_bind(sock, addr, addrlen);
}

int __wrap_z_impl_zsock_accept(int sock, struct net_sockaddr *addr,
			       net_socklen_t *addrlen)
{
	int entry;
	int ret;

	if (!tracked()) {
		ret = __real_z_impl_zsock_accept(sock, addr, addrlen);
		opened(ret);
		return ret;
	}

	entry = enter(STOP_ACCEPT, sock);
	ret = __real_z_impl_zsock_accept(sock, addr, addrlen);
	opened(ret);
	leave(STOP_ACCEPT, entry);

	return ret;
}

ssize_t __wrap_z_impl_zsock_recvfrom(int sock, void *buf, size_t max_len, int flags,
				     struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	ssize_t ret;
	int entry;

	if (!tracked()) {
		return __real_z_impl_zsock_recvfrom(sock, buf, max_len, flags,
						    src_addr, addrlen);
	}

	if (reused == 0 && k_current_get() == late_close_thread) {
		reused = late_close_returned ? 1 : -1;
	}

	entry = enter(STOP_RECV, sock);
	ret = __real_z_impl_zsock_recvfrom(sock, buf, max_len, flags, src_addr, addrlen);
	leave(STOP_RECV, entry);

	return ret;
}

ssize_t __wrap_z_impl_zsock_sendto(int sock, const void *buf, size_t len, int flags,
				   const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	ssize_t ret;
	int entry;

	if (!tracked()) {
		return __real_z_impl_zsock_sendto(sock, buf, len, flags, dest_addr, addrlen);
	}

	entry = enter(STOP_SENDTO, sock);
	ret = __real_z_impl_zsock_sendto(sock, buf, len, flags, dest_addr, addrlen);
	leave(STOP_SENDTO, entry);

	return ret;
}

ssize_t __wrap_z_impl_zsock_sendmsg(int sock, const struct net_msghdr *msg, int flags)
{
	ssize_t ret;
	int entry;

	if (!tracked()) {
		return __real_z_impl_zsock_sendmsg(sock, msg, flags);
	}

	entry = enter(STOP_SENDMSG, sock);
	ret = __real_z_impl_zsock_sendmsg(sock, msg, flags);
	leave(STOP_SENDMSG, entry);

	return ret;
}

int __wrap_z_impl_zsock_shutdown(int sock, int how)
{
	if (sock == refused && atomic_dec(&accepted_shutdowns) <= 0) {
		errno = ENOTSUP;
		return -1;
	}

	return __real_z_impl_zsock_shutdown(sock, how);
}

int __wrap_zvfs_close(int fd)
{
	bool late = false;
	int ret;

	if (!tracked()) {
		return __real_zvfs_close(fd);
	}

	if (fd >= 0 && fd < ZVFS_OPEN_SIZE && atomic_test_bit(sockets, fd) &&
	    !atomic_test_and_clear_bit(open_sockets, fd)) {
		(void)atomic_inc(&bad_closes);
	}

	ARRAY_FOR_EACH(calls, i) {
		if (calls[i].thread != NULL && calls[i].fd == fd &&
		    calls[i].thread != k_current_get() && alive(calls[i].thread)) {
			(void)atomic_inc(&live_closes);
		}
	}

	if (atomic_cas(&hold_close, 1, 0)) {
		late_close_thread = k_current_get();
		late = true;
	}

	ret = __real_zvfs_close(fd);
	if (ret != 0) {
		(void)atomic_inc(&bad_closes);
	}

	if (late) {
		while (atomic_get(&close_needs_join) != 0 && atomic_get(&close_joined) == 0) {
			k_msleep(10);
		}
		k_msleep(close_delay_ms);
		late_close_returned = true;
	}

	return ret;
}

k_tid_t __wrap_z_impl_k_thread_create(struct k_thread *new_thread, k_thread_stack_t *stack,
				      size_t stack_size, k_thread_entry_t entry,
				      void *p1, void *p2, void *p3, int prio, uint32_t options,
				      k_timeout_t delay)
{
	k_tid_t ret = __real_z_impl_k_thread_create(new_thread, stack, stack_size, entry,
						    p1, p2, p3, prio, options, delay);

	if (park_by[STOP_THREAD_START] == k_current_get()) {
		created = ret;
	}

	park_if_asked(STOP_THREAD_CREATE);

	return ret;
}

void __wrap_z_impl_k_wakeup(k_tid_t thread)
{
	__real_z_impl_k_wakeup(thread);

	if (thread == created) {
		park_if_asked(STOP_THREAD_START);
	}
}

int __wrap_z_impl_k_thread_join(struct k_thread *thread, k_timeout_t timeout)
{
	/* A join that only polls releases nothing */
	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		return __real_z_impl_k_thread_join(thread, timeout);
	}

	int ret;

	ARRAY_FOR_EACH(held_thread, i) {
		if (thread == held_thread[i]) {
			(void)atomic_set(&held_joined[i], 1);
		}
	}

	if (thread == late_close_thread) {
		(void)atomic_set(&close_joined, 1);
	}

	ret = __real_z_impl_k_thread_join(thread, timeout);
	if (ret != 0 && thread == late_close_thread) {
		late_join_gave_up = true;
	}

	return ret;
}
