/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/zvfs/eventfd.h>
#include <errno.h>

/* The thread will test that the refcounting of fd object will
 * work as expected.
 */
static struct k_thread fd_thread;
static int shared_fd;

static struct fd_op_vtable fd_vtable = { 0 };

#define VTABLE_INIT (&fd_vtable)

K_THREAD_STACK_DEFINE(fd_thread_stack, CONFIG_ZTEST_STACK_SIZE +
		      CONFIG_TEST_EXTRA_STACK_SIZE);

ZTEST(fdtable, test_zvfs_reserve_fd)
{
	int fd = zvfs_reserve_fd(); /* function being tested */

	zassert_true(fd >= 0, "fd < 0");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_get_fd_obj_and_vtable)
{
	const struct fd_op_vtable *vtable;

	int fd = zvfs_reserve_fd();
	zassert_true(fd >= 0, "fd < 0");

	int *obj;
	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable,
				      NULL); /* function being tested */

	zassert_is_null(obj, "obj is not NULL");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_get_fd_obj)
{
	int fd = zvfs_reserve_fd();
	zassert_true(fd >= 0, "fd < 0");

	int err = -1;
	const struct fd_op_vtable *vtable = 0;
	const struct fd_op_vtable *vtable2 = vtable+1;

	int *obj = zvfs_get_fd_obj(fd, vtable, err); /* function being tested */

	/* take branch -- if (_check_fd(fd) < 0) */
	zassert_is_null(obj, "obj not is NULL");

	obj = (void *)1;
	vtable = NULL;

	/* This will set obj and vtable properly */
	zvfs_finalize_fd(fd, obj, vtable);

	obj = zvfs_get_fd_obj(-1, vtable, err); /* function being tested */

	zassert_equal_ptr(obj, NULL, "obj is not NULL when fd < 0");
	zassert_equal(errno, EBADF, "fd: out of bounds error");

	/* take branch -- if (vtable != NULL && fd_entry->vtable != vtable) */
	obj = zvfs_get_fd_obj(fd, vtable2, err); /* function being tested */

	zassert_equal_ptr(obj, NULL, "obj is not NULL - vtable doesn't match");
	zassert_equal(errno, err, "vtable matches");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_finalize_fd)
{
	const struct fd_op_vtable *vtable;

	int fd = zvfs_reserve_fd();
	zassert_true(fd >= 0);

	int *obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);

	const struct fd_op_vtable *original_vtable = vtable;
	int *original_obj = obj;

	zvfs_finalize_fd(fd, obj, vtable); /* function being tested */

	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);

	zassert_equal_ptr(obj, original_obj, "obj is different after finalizing");
	zassert_equal_ptr(vtable, original_vtable, "vtable is different after finalizing");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_alloc_fd)
{
	const struct fd_op_vtable *vtable = NULL;
	int *obj = NULL;

	int fd = zvfs_alloc_fd(obj, vtable); /* function being tested */
	zassert_true(fd >= 0);

	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);

	zassert_equal_ptr(obj, NULL, "obj is different after allocating");
	zassert_equal_ptr(vtable, NULL, "vtable is different after allocating");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_free_fd)
{
	const struct fd_op_vtable *vtable = NULL;

	int fd = zvfs_reserve_fd();
	zassert_true(fd >= 0);

	zvfs_free_fd(fd); /* function being tested */

	int *obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);

	zassert_equal_ptr(obj, NULL, "obj is not NULL after freeing");
}

static void test_cb(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int fd = POINTER_TO_INT(p1);
	const struct fd_op_vtable *vtable;
	int *obj;

	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);

	zassert_not_null(obj, "obj is null");
	zassert_not_null(vtable, "vtable is null");

	zvfs_free_fd(fd);

	obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);
	zassert_is_null(obj, "obj is still there");
	zassert_equal(errno, EBADF, "fd was found");
}

ZTEST(fdtable, test_z_fd_multiple_access)
{
	const struct fd_op_vtable *vtable = VTABLE_INIT;
	void *obj = (void *)vtable;

	shared_fd = zvfs_reserve_fd();
	zassert_true(shared_fd >= 0, "fd < 0");

	zvfs_finalize_fd(shared_fd, obj, vtable);

	k_thread_create(&fd_thread, fd_thread_stack,
			K_THREAD_STACK_SIZEOF(fd_thread_stack),
			test_cb,
			INT_TO_POINTER(shared_fd), NULL, NULL,
			CONFIG_ZTEST_THREAD_PRIORITY, 0, K_NO_WAIT);

	k_thread_join(&fd_thread, K_FOREVER);

	/* should be null since freed in the other thread */
	obj = zvfs_get_fd_obj_and_vtable(shared_fd, &vtable, NULL);
	zassert_is_null(obj, "obj is still there");
	zassert_equal(errno, EBADF, "fd was found");
}

ZTEST(fdtable, test_select_nfds)
{
	const struct timespec timeout = {0};
	struct zvfs_fd_set readfds;
	int fd = zvfs_eventfd(1, ZVFS_EFD_NONBLOCK);
	int zero_nfds, excluded, included;
	bool ready;

	zassert_true(fd >= 0, "Failed to create eventfd: %d", errno);
	ZVFS_FD_ZERO(&readfds);
	ZVFS_FD_SET(fd, &readfds);
	zero_nfds = zvfs_select(0, &readfds, NULL, NULL, &timeout, NULL);

	ZVFS_FD_SET(fd, &readfds);
	excluded = zvfs_select(fd, &readfds, NULL, NULL, &timeout, NULL);

	ZVFS_FD_SET(fd, &readfds);
	included = zvfs_select(fd + 1, &readfds, NULL, NULL, &timeout, NULL);
	ready = ZVFS_FD_ISSET(fd, &readfds);
	zassert_ok(zvfs_close(fd));

	zexpect_equal(zero_nfds, 0, "nfds=0 returned %d", zero_nfds);
	zexpect_equal(excluded, 0, "Excluded fd %d returned %d", fd, excluded);
	zexpect_equal(included, 1, "Included fd %d returned %d", fd, included);
	zexpect_true(ready, "Included fd was not reported ready");
}

static int close_calls;

static int counting_close(void *obj)
{
	ARG_UNUSED(obj);

	close_calls++;

	return 0;
}

static int read_calls;

static ssize_t counting_read(void *obj, void *buf, size_t sz)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(buf);
	ARG_UNUSED(sz);

	read_calls++;

	return 0;
}

static const struct fd_op_vtable closing_vtable = {
	.read = counting_read,
	.close = counting_close,
};

#define FD_THREAD_JOIN_TIMEOUT K_MSEC(100)

static bool fd_open_before[ZVFS_OPEN_SIZE];
static int fd_refs_held[ZVFS_OPEN_SIZE];
static bool fd_thread_started;

static bool fd_is_open(int fd)
{
	const struct fd_op_vtable *vtable;

	errno = 0;

	return (zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL) != NULL) || (errno == 0);
}

static struct zvfs_fd_ref *fd_get_locked(int fd, void **obj, const struct fd_op_vtable **vtable)
{
	struct zvfs_fd_ref *ref = zvfs_fd_get_locked(fd, obj, vtable);

	if (ref != NULL) {
		fd_refs_held[fd]++;
	}

	return ref;
}

static void fd_unlock_put(int fd, struct zvfs_fd_ref *ref)
{
	fd_refs_held[fd]--;
	zvfs_fd_unlock_put(ref);
}

static void start_fd_thread(k_thread_entry_t entry, void *p1, void *p2)
{
	fd_thread_started = true;
	(void)k_thread_create(&fd_thread, fd_thread_stack, K_THREAD_STACK_SIZEOF(fd_thread_stack),
			      entry, p1, p2, NULL, k_thread_priority_get(k_current_get()) - 1, 0,
			      K_NO_WAIT);
}

static void fdtable_before(void *fixture)
{
	ARG_UNUSED(fixture);

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		fd_open_before[fd] = fd_is_open(fd);
	}
}

static void fdtable_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (fd_thread_started && (k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT) != 0)) {
		k_thread_abort(&fd_thread);
	}
	fd_thread_started = false;

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		for (; fd_refs_held[fd] > 0; fd_refs_held[fd]--) {
			zvfs_free_fd(fd);
		}

		while (!fd_open_before[fd] && fd_is_open(fd)) {
			zvfs_free_fd(fd);
		}
	}
}

ZTEST(fdtable, test_zvfs_fd_get_locked_live)
{
	const struct fd_op_vtable *vtable = NULL;
	const struct fd_op_vtable *ignored;
	struct k_mutex *lock = NULL;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&fd_vtable;
	void *got = NULL;

	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0, "fd < 0");

	zvfs_finalize_fd(fd, obj, &fd_vtable);
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &ignored, &lock), obj);

	ref = zvfs_fd_get_locked(fd, &got, &vtable);
	zassert_not_null(ref, "no handle");
	zassert_equal_ptr(got, obj, "wrong obj");
	zassert_equal_ptr(vtable, &fd_vtable, "wrong vtable");
	zassert_equal_ptr(lock->owner, k_current_get(), "lock not taken");

	zvfs_fd_unlock_put(ref);

	zassert_is_null(lock->owner, "lock not released");
	zassert_equal_ptr(zvfs_get_fd_obj(fd, NULL, 0), obj, "fd freed by put");

	zvfs_free_fd(fd);
}

ZTEST(fdtable, test_zvfs_fd_get_locked_free_slot)
{
	const struct fd_op_vtable *vtable;
	void *obj;

	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0, "fd < 0");

	zvfs_free_fd(fd);

	errno = 0;
	zassert_is_null(zvfs_fd_get_locked(fd, &obj, &vtable), "free slot referenced");
	zassert_equal(errno, EBADF);

	int fd2 = zvfs_reserve_fd();

	zassert_equal(fd2, fd, "free slot was resurrected");

	zvfs_free_fd(fd2);
}

ZTEST(fdtable, test_zvfs_fd_get_locked_out_of_range)
{
	const struct fd_op_vtable *vtable;
	void *obj;

	errno = 0;
	zassert_is_null(zvfs_fd_get_locked(-1, &obj, &vtable));
	zassert_equal(errno, EBADF);

	errno = 0;
	zassert_is_null(zvfs_fd_get_locked(ZVFS_OPEN_SIZE, &obj, &vtable));
	zassert_equal(errno, EBADF);
}

ZTEST(fdtable, test_zvfs_close_while_ref_held)
{
	const struct fd_op_vtable *vtable;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;

	close_calls = 0;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	ref = fd_get_locked(fd, &got, &vtable);
	zassert_not_null(ref);
	zassert_equal_ptr(got, obj);

	zassert_equal(zvfs_close(fd), 0);
	zassert_equal(close_calls, 1);

	errno = 0;
	zassert_is_null(zvfs_get_fd_obj(fd, NULL, 0), "closed fd found");
	zassert_equal(errno, EBADF);

	errno = 0;
	zassert_is_null(fd_get_locked(fd, &got, &vtable), "closing fd referenced");
	zassert_equal(errno, EBADF);

	int other = zvfs_reserve_fd();

	zassert_true(other >= 0, "other < 0");
	zassert_not_equal(other, fd, "slot reused while a reference is held");
	zvfs_free_fd(other);

	fd_unlock_put(fd, ref);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed by the last put");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_free_fd_while_ref_held)
{
	const struct fd_op_vtable *vtable;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;

	close_calls = 0;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	ref = fd_get_locked(fd, &got, &vtable);
	zassert_not_null(ref);
	zassert_equal_ptr(got, obj);

	zvfs_free_fd(fd);
	zassert_equal(close_calls, 0, "free closed the object");

	errno = 0;
	zassert_is_null(zvfs_get_fd_obj(fd, NULL, 0), "freed fd found");
	zassert_equal(errno, EBADF);

	errno = 0;
	zassert_is_null(fd_get_locked(fd, &got, &vtable), "freed fd referenced");
	zassert_equal(errno, EBADF);

	int other = zvfs_reserve_fd();

	zassert_true(other >= 0, "other < 0");
	zassert_not_equal(other, fd, "slot reused while a reference is held");
	zvfs_free_fd(other);

	fd_unlock_put(fd, ref);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed by the last put");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_ref_does_not_leak)
{
	const struct fd_op_vtable *vtable;
	void *obj = (void *)&closing_vtable;
	void *got;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	for (int i = 0; i < 100; i++) {
		struct zvfs_fd_ref *ref = zvfs_fd_get_locked(fd, &got, &vtable);

		zassert_not_null(ref);
		zvfs_fd_unlock_put(ref);
	}

	zassert_equal(zvfs_close(fd), 0);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "reference leaked");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_fd_get_locked_unfinalized)
{
	const struct fd_op_vtable *vtable = &closing_vtable;
	void *obj = (void *)&fd_vtable;
	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0, "fd < 0");

	errno = 0;
	zassert_is_null(zvfs_fd_get_locked(fd, &obj, &vtable));
	zassert_equal(errno, EBADF);
	zassert_equal_ptr(obj, &fd_vtable, "failed call wrote obj");
	zassert_equal_ptr(vtable, &closing_vtable, "failed call wrote vtable");

	zvfs_free_fd(fd);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "failed lookup leaked a reference");
	zvfs_free_fd(again);
}

static volatile bool closer_entered;
static volatile bool closer_done;
static int closer_res;
static int closer_errno;

static void closer_cb(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	closer_entered = true;
	closer_res = zvfs_close(POINTER_TO_INT(p1));
	closer_errno = errno;
	closer_done = true;
}

ZTEST(fdtable, test_zvfs_close_waiter_holds_slot)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *obj = (void *)&closing_vtable;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	close_calls = 0;
	closer_entered = false;
	closer_done = false;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock), obj);
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	start_fd_thread(closer_cb, INT_TO_POINTER(fd), NULL);
	k_yield();
	zassert_true(closer_entered, "closer did not run");
	zassert_false(closer_done, "closer did not block on the entry lock");

	zassert_equal(zvfs_close(fd), 0);
	zassert_equal(close_calls, 1);

	int other = zvfs_reserve_fd();

	zassert_true(other >= 0, "other < 0");
	zassert_not_equal(other, fd, "slot reused while a close() waits on its lock");
	zvfs_free_fd(other);

	k_mutex_unlock(lock);
	k_thread_join(&fd_thread, K_FOREVER);

	zassert_equal(closer_res, -1);
	zassert_equal(closer_errno, EBADF);
	zassert_equal(close_calls, 1, "fd closed twice");

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed after the second close()");
	zvfs_free_fd(again);

	errno = 0;
	zassert_equal(zvfs_close(fd), -1);
	zassert_equal(errno, EBADF);
}

ZTEST(fdtable, test_zvfs_read_after_close_while_ref_held)
{
	const struct fd_op_vtable *vtable;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;
	char buf[1];

	read_calls = 0;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	ref = fd_get_locked(fd, &got, &vtable);
	zassert_not_null(ref);
	zassert_equal_ptr(got, obj);
	zassert_equal(zvfs_close(fd), 0);

	errno = 0;
	zassert_equal(zvfs_read(fd, buf, sizeof(buf), NULL), -1);
	zassert_equal(errno, EBADF);
	zassert_equal(read_calls, 0, "read() ran on a closed fd");

	fd_unlock_put(fd, ref);
}

static volatile bool reader_entered;
static volatile bool reader_done;
static ssize_t reader_res;
static int reader_errno;

static void reader_cb(void *p1, void *p2, void *p3)
{
	char buf[1];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	reader_entered = true;
	reader_res = zvfs_read(POINTER_TO_INT(p1), buf, sizeof(buf), NULL);
	reader_errno = errno;
	reader_done = true;
}

ZTEST(fdtable, test_zvfs_read_queued_during_close)
{
	const struct fd_op_vtable *vtable;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	read_calls = 0;
	reader_entered = false;
	reader_done = false;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	ref = fd_get_locked(fd, &got, &vtable);
	zassert_not_null(ref);
	zassert_equal_ptr(got, obj);

	start_fd_thread(reader_cb, INT_TO_POINTER(fd), NULL);
	k_yield();
	zassert_true(reader_entered, "reader did not run");
	zassert_false(reader_done, "reader did not block on the entry lock");

	zassert_equal(zvfs_close(fd), 0);

	fd_unlock_put(fd, ref);
	k_thread_join(&fd_thread, K_FOREVER);

	zassert_equal(reader_res, -1);
	zassert_equal(reader_errno, EBADF);
	zassert_equal(read_calls, 0, "read() queued during close() ran on the closed fd");

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed after the last reference");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_obj_lookup_skips_closed_fd)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock_b;
	struct k_mutex *lock = NULL;
	struct k_condvar *cond = NULL;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;

	int fd_a = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd_a >= 0, "fd_a < 0");

	ref = fd_get_locked(fd_a, &got, &vtable);
	zassert_not_null(ref);
	zassert_equal_ptr(got, obj);
	zassert_equal(zvfs_close(fd_a), 0);

	int fd_b = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd_b > fd_a, "fd_b %d did not follow fd_a %d", fd_b, fd_a);
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd_b, &vtable, &lock_b), obj);

	zassert_true(zvfs_get_obj_lock_and_cond(obj, &closing_vtable, &lock, &cond),
		     "lookup by object stopped at the closed fd");
	zassert_equal_ptr(lock, lock_b, "lookup by object found the closed fd");

	fd_unlock_put(fd_a, ref);
	zassert_equal(zvfs_close(fd_b), 0);
}

static int reopened_fd = -1;
static struct k_mutex *reopened_lock;
static struct k_mutex *close_lookup[2];

static void reopen_and_close_cb(void *p1, void *p2, void *p3)
{
	const struct fd_op_vtable *vtable;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)zvfs_get_fd_obj_and_vtable(reopened_fd, &vtable, &reopened_lock);
	(void)zvfs_close(POINTER_TO_INT(p1));
}

static int reopen_close(void *obj)
{
	const struct fd_op_vtable *vtable = obj;

	if (close_calls++ > 0) {
		(void)zvfs_get_obj_lock_and_cond(obj, vtable, &close_lookup[1], NULL);
		return 0;
	}

	if (reopened_fd >= 0) {
		zvfs_finalize_fd(reopened_fd, obj, vtable);
	} else {
		reopened_fd = zvfs_alloc_fd(obj, vtable);
	}
	start_fd_thread(reopen_and_close_cb, INT_TO_POINTER(reopened_fd), NULL);
	(void)k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT);
	(void)zvfs_get_obj_lock_and_cond(obj, vtable, &close_lookup[0], NULL);

	return 0;
}

static const struct fd_op_vtable reopen_vtable = {
	.close = reopen_close,
};

static void obj_lookup_during_two_closes(bool reopen_below)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *obj = (void *)&reopen_vtable;

	close_calls = 0;
	reopened_lock = NULL;
	close_lookup[0] = NULL;
	close_lookup[1] = NULL;
	reopened_fd = reopen_below ? zvfs_reserve_fd() : -1;

	int fd = zvfs_alloc_fd(obj, &reopen_vtable);

	zassert_true(fd >= 0, "fd < 0");
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock), obj);
	zassert_equal(zvfs_close(fd), 0);

	zassert_equal(close_calls, 2);
	zassert_equal(reopened_fd < fd, reopen_below, "fd %d, reopened as %d", fd, reopened_fd);
	zexpect_equal_ptr(close_lookup[0], lock, "close() of fd %d did not find it", fd);
	zexpect_equal_ptr(close_lookup[1], reopened_lock, "close() of fd %d did not find it",
			  reopened_fd);
}

ZTEST(fdtable, test_zvfs_obj_lookup_during_two_closes)
{
	obj_lookup_during_two_closes(false);
	obj_lookup_during_two_closes(true);
}

static volatile bool getter_entered;
static volatile bool getter_done;
static struct zvfs_fd_ref *getter_res;
static int getter_errno;

static void getter_cb(void *p1, void *p2, void *p3)
{
	const struct fd_op_vtable *vtable;
	void *obj;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	getter_entered = true;
	getter_res = fd_get_locked(POINTER_TO_INT(p1), &obj, &vtable);
	getter_errno = errno;
	getter_done = true;
}

ZTEST(fdtable, test_zvfs_fd_get_locked_queued_during_close)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *obj = (void *)&closing_vtable;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	getter_entered = false;
	getter_done = false;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");

	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock), obj);
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	start_fd_thread(getter_cb, INT_TO_POINTER(fd), NULL);
	k_yield();
	zassert_true(getter_entered, "caller did not run");
	zassert_false(getter_done, "caller did not block on the entry lock");

	zassert_equal(zvfs_close(fd), 0);

	k_mutex_unlock(lock);
	k_thread_join(&fd_thread, K_FOREVER);

	zassert_is_null(getter_res, "fd closed while waiting for its lock was returned");
	zassert_equal(getter_errno, EBADF);
	zassert_is_null(lock->owner, "failed call kept the lock");

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "failed call kept its reference");
	zvfs_free_fd(again);
}

int zvfs_fsync(int fd);
int zvfs_ftruncate(int fd, off_t length);
off_t zvfs_lseek(int fd, off_t offset, int whence);
int zvfs_fcntl(int fd, int cmd, va_list args);
int zvfs_ioctl(int fd, unsigned long request, va_list args);

enum slot_call {
	SLOT_READ,
	SLOT_WRITE,
	SLOT_LSEEK,
	SLOT_FTRUNCATE,
	SLOT_CLOSE,
	SLOT_FSTAT,
	SLOT_FSYNC,
	SLOT_FCNTL,
	SLOT_IOCTL,
	SLOT_CALLS,
};

#define SLOT_LOCKED_CALLS (SLOT_CLOSE + 1)

static int slot_fd;
static int slot_reused_by;
static int slot_op_calls;

static int slot_op(bool closed)
{
	int other;

	slot_op_calls++;

	if (!closed && (zvfs_close(slot_fd) != 0)) {
		return -1;
	}

	other = zvfs_reserve_fd();
	slot_reused_by = other;
	if (other >= 0) {
		zvfs_free_fd(other);
	}

	return 0;
}

static ssize_t slot_read(void *obj, void *buf, size_t sz)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(buf);
	ARG_UNUSED(sz);

	return slot_op(false);
}

static ssize_t slot_write(void *obj, const void *buf, size_t sz)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(buf);
	ARG_UNUSED(sz);

	return slot_op(false);
}

static int slot_ioctl(void *obj, unsigned int request, va_list args)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(args);

	if (request == ZFD_IOCTL_SET_LOCK) {
		return 0;
	}

	return slot_op(false);
}

static int slot_close(void *obj)
{
	ARG_UNUSED(obj);

	return slot_op(true);
}

static const struct fd_op_vtable slot_vtable = {
	.read = slot_read,
	.write = slot_write,
	.ioctl = slot_ioctl,
};

static const struct fd_op_vtable slot_close_vtable = {
	.close = slot_close,
};

static int slot_fcntl(int fd, int cmd, ...)
{
	va_list args;
	int ret;

	va_start(args, cmd);
	ret = zvfs_fcntl(fd, cmd, args);
	va_end(args);

	return ret;
}

static int slot_ioctl_call(int fd, unsigned long request, ...)
{
	va_list args;
	int ret;

	va_start(args, request);
	ret = zvfs_ioctl(fd, request, args);
	va_end(args);

	return ret;
}

static int slot_do_call(int fd, enum slot_call call)
{
	struct zvfs_stat st;
	char buf[1] = {0};

	switch (call) {
	case SLOT_READ:
		return zvfs_read(fd, buf, sizeof(buf), NULL);
	case SLOT_WRITE:
		return zvfs_write(fd, buf, sizeof(buf), NULL);
	case SLOT_LSEEK:
		return zvfs_lseek(fd, 0, 0);
	case SLOT_FTRUNCATE:
		return zvfs_ftruncate(fd, 0);
	case SLOT_CLOSE:
		return zvfs_close(fd);
	case SLOT_FSTAT:
		return zvfs_fstat(fd, &st);
	case SLOT_FSYNC:
		return zvfs_fsync(fd);
	case SLOT_FCNTL:
		return slot_fcntl(fd, 0);
	default:
		return slot_ioctl_call(fd, 0);
	}
}

static int slot_open(enum slot_call call)
{
	const struct fd_op_vtable *vtable = (call == SLOT_CLOSE) ? &slot_close_vtable
								 : &slot_vtable;

	slot_op_calls = 0;
	slot_reused_by = -1;
	slot_fd = zvfs_alloc_fd((void *)vtable, vtable);
	zassert_true(slot_fd >= 0, "fd < 0");

	return slot_fd;
}

ZTEST(fdtable, test_zvfs_every_call_holds_slot)
{
	for (int call = 0; call < SLOT_CALLS; call++) {
		int fd = slot_open(call);
		int again;

		zassert_equal(slot_do_call(fd, call), 0, "call %d failed (%d)", call, errno);
		zassert_equal(slot_op_calls, 1, "call %d ran %d times", call, slot_op_calls);
		zassert_true(slot_reused_by >= 0, "call %d: no free slot", call);
		zassert_not_equal(slot_reused_by, fd, "call %d did not hold its slot", call);

		again = zvfs_reserve_fd();
		zassert_equal(again, fd, "call %d leaked its slot", call);
		zvfs_free_fd(again);
	}
}

static volatile bool slot_thread_done;
static int slot_thread_res;
static int slot_thread_errno;

static void slot_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	slot_thread_res = slot_do_call(POINTER_TO_INT(p1), POINTER_TO_INT(p2));
	slot_thread_errno = errno;
	slot_thread_done = true;
}

ZTEST(fdtable, test_zvfs_locked_calls_queued_during_close)
{
	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	for (int call = 0; call < SLOT_LOCKED_CALLS; call++) {
		const struct fd_op_vtable *vtable;
		struct k_mutex *lock;
		int fd = slot_open(call);
		int calls;

		zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock));
		zassert_ok(k_mutex_lock(lock, K_FOREVER));

		slot_thread_done = false;
		start_fd_thread(slot_thread, INT_TO_POINTER(fd), INT_TO_POINTER(call));
		k_yield();
		zassert_false(slot_thread_done, "call %d did not wait for the lock", call);

		zassert_ok(zvfs_close(fd));
		calls = slot_op_calls;
		zassert_ok(k_mutex_unlock(lock));
		zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

		zassert_equal(slot_thread_res, -1, "call %d ran on a closed fd", call);
		zassert_equal(slot_thread_errno, EBADF, "call %d: errno %d", call,
			      slot_thread_errno);
		zassert_equal(slot_op_calls, calls, "call %d reached the object", call);
	}
}

ZTEST_SUITE(fdtable, NULL, NULL, fdtable_before, fdtable_after, NULL);
