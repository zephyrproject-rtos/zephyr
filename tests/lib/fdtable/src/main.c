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
#define CLOSE_LATER_DELAY      K_MSEC(100)
#define POLL_TIMEOUT_MS        300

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

static struct zvfs_fd_ref *fd_get(int fd)
{
	struct zvfs_fd_ref *ref = zvfs_fd_get(fd);

	if (ref != NULL) {
		fd_refs_held[fd]++;
	}

	return ref;
}

static void fd_put(int fd, struct zvfs_fd_ref *ref)
{
	fd_refs_held[fd]--;
	zvfs_fd_put(ref);
}

static int close_later_fd;
static int close_later_res;

static void close_later_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	close_later_res = zvfs_close(close_later_fd);
}

static K_WORK_DELAYABLE_DEFINE(close_later_work, close_later_cb);

static void close_later(int fd, k_timeout_t delay)
{
	close_later_fd = fd;
	close_later_res = -1;
	zassert_equal(k_work_schedule(&close_later_work, delay), 1);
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
	struct k_work_sync sync;

	ARG_UNUSED(fixture);

	(void)k_work_cancel_delayable_sync(&close_later_work, &sync);

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		for (; fd_refs_held[fd] > 0; fd_refs_held[fd]--) {
			zvfs_free_fd(fd);
		}

		while (!fd_open_before[fd] && fd_is_open(fd)) {
			zvfs_free_fd(fd);
		}
	}

	if (fd_thread_started && (k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT) != 0)) {
		k_thread_abort(&fd_thread);
	}
	fd_thread_started = false;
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

static struct k_poll_signal poll_sig[3];
static int prepare_calls;
static int prepare_result;
static int update_calls;
static int update_again;
static int offload_calls;
static bool open_in_prepare;
static int opened_fd = -1;
static const struct fd_op_vtable *opened_vtable;
static int close_in_prepare = -1;
static bool offload_wait;
static K_SEM_DEFINE(offload_sem, 0, 1);
static bool close_saw_poller;

static int poll_prepare(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev,
			struct k_poll_event *pev_end)
{
	ARG_UNUSED(pfd);

	prepare_calls++;
	if (open_in_prepare) {
		open_in_prepare = false;
		opened_fd = zvfs_reserve_fd();
		zvfs_finalize_fd(opened_fd, &poll_sig[1], opened_vtable);
	}
	if ((close_in_prepare >= 0) && (prepare_calls == 2)) {
		zassert_equal(zvfs_close(close_in_prepare), 0);
		close_in_prepare = -1;
	}
	if (prepare_result != 0) {
		return prepare_result;
	}
	if (*pev == pev_end) {
		return -ENOMEM;
	}
	k_poll_event_init(*pev, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, obj);
	(*pev)++;
	return 0;
}

static int poll_update(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	ARG_UNUSED(obj);

	update_calls++;
	if (update_again > 0) {
		update_again--;
		(*pev)++;
		return -EAGAIN;
	}
	if ((*pev)->state != K_POLL_STATE_NOT_READY) {
		pfd->revents |= ZVFS_POLLIN;
	}
	(*pev)++;
	return 0;
}

static int poll_offload(void *obj, struct zvfs_pollfd *fds, int nfds, int timeout)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(fds);
	ARG_UNUSED(nfds);
	ARG_UNUSED(timeout);

	offload_calls++;
	if (offload_wait) {
		zassert_ok(k_sem_take(&offload_sem, K_SECONDS(1)));
	}
	return 0;
}

static int poll_close(void *obj)
{
	struct k_poll_signal *sig = obj;

	close_saw_poller = !sys_dlist_is_empty(&sig->poll_events);

	return counting_close(obj);
}

static const struct fd_op_vtable poll_vtable = {
	.close = poll_close,
	.poll_prepare = poll_prepare,
	.poll_update = poll_update,
	.poll_offload = poll_offload,
};

static void poll_reset(void)
{
	prepare_calls = 0;
	prepare_result = 0;
	update_calls = 0;
	update_again = 0;
	offload_calls = 0;
	open_in_prepare = false;
	opened_fd = -1;
	close_in_prepare = -1;
	offload_wait = false;
	k_sem_reset(&offload_sem);
	close_saw_poller = false;
	close_calls = 0;
	k_poll_signal_init(&poll_sig[0]);
	k_poll_signal_init(&poll_sig[1]);
	k_poll_signal_init(&poll_sig[2]);
}

static struct zvfs_pollfd poller_fds[2];
static volatile bool poller_entered;
static volatile bool poller_done;
static int poller_res;

static void poller_cb(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	poller_entered = true;
	poller_res = zvfs_poll(poller_fds, POINTER_TO_INT(p1), POINTER_TO_INT(p2));
	poller_done = true;
}

static void start_poller(int nfds, int timeout_ms)
{
	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	poller_entered = false;
	poller_done = false;

	start_fd_thread(poller_cb, INT_TO_POINTER(nfds), INT_TO_POINTER(timeout_ms));
	k_yield();
	zassert_true(poller_entered, "poller did not run");
	zassert_false(poller_done, "poller did not block");
}

ZTEST(fdtable, test_zvfs_poll_queued_during_close)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	poll_reset();

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock), &poll_sig[0]);
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, 0);

	zassert_equal(zvfs_close(fd), 0);
	zassert_equal(close_calls, 1);

	k_mutex_unlock(lock);
	k_thread_join(&fd_thread, K_FOREVER);

	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);
	zassert_equal(prepare_calls, 0, "poll() queued during close() prepared the closed fd");
	zassert_equal(update_calls, 0);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "poll() kept its reference");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_poll_close_while_waiting)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock_b;
	int fillers[ZVFS_OPEN_SIZE];
	int filled = 0;

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}

	poll_reset();

	int fd_a = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_true(fd_a >= 0 && fd_b >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd_a, .events = ZVFS_POLLIN};
	poller_fds[1] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};
	start_poller(2, -1);
	zassert_equal(prepare_calls, 2);

	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd_b, &vtable, &lock_b), &poll_sig[1]);
	zassert_ok(k_mutex_lock(lock_b, K_FOREVER));

	for (int fd = zvfs_reserve_fd(); fd >= 0; fd = zvfs_reserve_fd()) {
		fillers[filled] = fd;
		filled++;
	}

	zassert_equal(zvfs_close(fd_a), 0);
	zassert_false(poller_done, "poller did not wait for fd_b");

	int again = zvfs_reserve_fd();

	if (again >= 0) {
		zvfs_free_fd(again);
	}
	for (int n = 0; n < filled; n++) {
		zvfs_free_fd(fillers[n]);
	}

	k_mutex_unlock(lock_b);
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

	zassert_equal(again, fd_a, "close() returned with the slot held by poll()");
	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);
	zassert_equal(poller_fds[1].revents, 0, "fd_b read the closed fd's event");
	zassert_equal(update_calls, 1, "poll() updated the closed fd");
	zassert_equal(zvfs_close(fd_b), 0);
}

ZTEST(fdtable, test_zvfs_poll_woken_by_close)
{
	poll_reset();

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, -1);

	zassert_equal(zvfs_close(fd), 0);
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT),
		   "close() did not wake poll()");

	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "poll() kept its reference");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_close_waits_for_poller)
{
	poll_reset();

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, -1);
	zassert_false(sys_dlist_is_empty(&poll_sig[0].poll_events), "poller not registered");

	zassert_equal(zvfs_close(fd), 0);
	zassert_equal(close_calls, 1);
	zassert_false(close_saw_poller, "the object was closed with a poller registered on it");
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT),
		   "close() did not wake poll()");
}

ZTEST(fdtable, test_zvfs_poll_close_reopen_while_waiting)
{
	poll_reset();

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, -1);
	k_thread_priority_set(&fd_thread, k_thread_priority_get(k_current_get()) + 1);

	zassert_equal(zvfs_close(fd), 0);
	zassert_false(poller_done, "poller returned before close() did");

	int again = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_equal(again, fd, "close() returned with the slot held by poll()");
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

	zassert_equal(poller_res, 0);
	zassert_equal(poller_fds[0].revents, 0, "poll() reported the reopened fd");
	zassert_equal(update_calls, 0, "poll() updated the reopened fd");
	zassert_equal(zvfs_close(again), 0);
}

ZTEST(fdtable, test_zvfs_poll_retry_skips_reopened_fd)
{
	poll_reset();
	update_again = 1;

	int fd_a = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[2], &poll_vtable);

	zassert_true(fd_a >= 0 && fd_b >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd_a, .events = ZVFS_POLLIN};
	poller_fds[1] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};
	start_poller(2, -1);
	k_thread_priority_set(&fd_thread, k_thread_priority_get(k_current_get()) + 1);

	zassert_equal(zvfs_close(fd_a), 0);

	int again = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_equal(again, fd_a, "close() returned with the slot held by poll()");

	k_thread_priority_set(&fd_thread, k_thread_priority_get(k_current_get()) - 1);
	k_yield();
	zassert_false(poller_done, "poller did not wait again for fd_b");
	zassert_true(sys_dlist_is_empty(&poll_sig[0].poll_events),
		     "poll() waited again on the closed object");

	zassert_ok(k_poll_signal_raise(&poll_sig[2], 0));
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, 0, "poll() reported the reopened fd");
	zassert_equal(poller_fds[1].revents, ZVFS_POLLIN);
	zassert_equal(zvfs_close(again), 0);
	zassert_equal(zvfs_close(fd_b), 0);
}

ZTEST(fdtable, test_zvfs_poll_close_between_prepare_and_wait)
{
	poll_reset();

	int fd_a = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_true(fd_a >= 0 && fd_b >= 0, "fd < 0");

	close_in_prepare = fd_a;
	poller_fds[0] = (struct zvfs_pollfd){.fd = fd_a, .events = ZVFS_POLLIN};
	poller_fds[1] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};
	start_fd_thread(poller_cb, INT_TO_POINTER(2), INT_TO_POINTER(-1));
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT),
		   "poll() slept on an fd closed before the wait");

	zassert_equal(close_in_prepare, -1, "fd_a was not closed in prepare");
	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);
	zassert_equal(poller_fds[1].revents, 0);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd_a, "poll() kept its reference");
	zvfs_free_fd(again);
	zassert_equal(zvfs_close(fd_b), 0);
}

ZTEST(fdtable, test_zvfs_poll_close_before_wait_reports_ready)
{
	poll_reset();
	zassert_ok(k_poll_signal_raise(&poll_sig[1], 0));

	int fd_a = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_true(fd_a >= 0 && fd_b >= 0, "fd < 0");

	close_in_prepare = fd_a;
	poller_fds[0] = (struct zvfs_pollfd){.fd = fd_a, .events = ZVFS_POLLIN};
	poller_fds[1] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};
	start_fd_thread(poller_cb, INT_TO_POINTER(2), INT_TO_POINTER(-1));
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

	zassert_equal(close_in_prepare, -1, "fd_a was not closed in prepare");
	zassert_equal(poller_res, 2);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);
	zassert_equal(poller_fds[1].revents, ZVFS_POLLIN, "poll() lost the event of fd_b");

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd_a, "poll() kept its reference");
	zvfs_free_fd(again);
	zassert_equal(zvfs_close(fd_b), 0);
}

ZTEST(fdtable, test_zvfs_poll_reopened_fd_not_locked)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	int join_res;

	poll_reset();

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, -1);
	k_thread_priority_set(&fd_thread, k_thread_priority_get(k_current_get()) + 1);

	zassert_equal(zvfs_close(fd), 0);

	int again = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_equal(again, fd, "close() returned with the slot held by poll()");
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(again, &vtable, &lock), &poll_sig[1]);
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	join_res = k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT);
	k_mutex_unlock(lock);
	if (join_res != 0) {
		(void)k_thread_join(&fd_thread, K_FOREVER);
	}

	zassert_ok(join_res, "poll() waited for the lock of the reopened fd");
	zassert_equal(poller_res, 0);
	zassert_equal(poller_fds[0].revents, 0, "poll() reported the reopened fd");
	zassert_equal(zvfs_close(again), 0);
}

ZTEST(fdtable, test_zvfs_poll_unrelated_close_keeps_waiting)
{
	struct zvfs_pollfd pfd = {.events = ZVFS_POLLIN};
	struct k_work_sync sync;
	int64_t start;
	int64_t elapsed;
	int res;

	poll_reset();

	pfd.fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_true(pfd.fd >= 0 && fd_b >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};
	start_poller(1, -1);

	close_later(fd_b, CLOSE_LATER_DELAY);
	start = k_uptime_ticks();
	res = zvfs_poll(&pfd, 1, POLL_TIMEOUT_MS);
	elapsed = k_uptime_ticks() - start;

	zassert_equal(res, 0);
	zassert_equal(pfd.revents, 0);
	zassert_true(elapsed >= (int64_t)k_ms_to_ticks_ceil64(POLL_TIMEOUT_MS),
		     "poll() returned after %lld ticks", (long long)elapsed);

	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT),
		   "close() did not wake the poll() of fd_b");
	(void)k_work_flush_delayable(&close_later_work, &sync);
	zassert_equal(close_later_res, 0);
	zassert_equal(poller_res, 1);
	zassert_equal(poller_fds[0].revents, ZVFS_POLLNVAL);

	zassert_equal(zvfs_close(pfd.fd), 0);
}

ZTEST(fdtable, test_zvfs_poll_unfinalized_does_not_wait)
{
	struct zvfs_pollfd fds[2] = {
		{.events = ZVFS_POLLIN},
		{.events = ZVFS_POLLIN},
	};
	int64_t start;
	int64_t elapsed;
	int res;

	poll_reset();

	fds[0].fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	fds[1].fd = zvfs_reserve_fd();

	zassert_true(fds[0].fd >= 0 && fds[1].fd >= 0, "fd < 0");

	start = k_uptime_ticks();
	res = zvfs_poll(fds, ARRAY_SIZE(fds), POLL_TIMEOUT_MS);
	elapsed = k_uptime_ticks() - start;

	zassert_equal(res, 1);
	zassert_equal(fds[0].revents, 0);
	zassert_equal(fds[1].revents, ZVFS_POLLNVAL);
	zassert_true(elapsed < (int64_t)k_ms_to_ticks_ceil64(POLL_TIMEOUT_MS / 2),
		     "poll() waited %lld ticks for an unfinalized fd", (long long)elapsed);

	zassert_equal(zvfs_close(fds[0].fd), 0);
	zvfs_free_fd(fds[1].fd);
}

ZTEST(fdtable, test_zvfs_poll_full_capacity)
{
	struct zvfs_pollfd fds[CONFIG_ZVFS_POLL_MAX];
	struct k_work_sync sync;
	const int last = CONFIG_ZVFS_POLL_MAX - 1;
	int64_t start;
	int64_t elapsed;
	int res;

	poll_reset();

	int fd_a = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);
	int fd_b = zvfs_alloc_fd(&poll_sig[1], &poll_vtable);

	zassert_true(fd_a >= 0 && fd_b >= 0, "fd < 0");

	for (int n = 0; n < last; n++) {
		fds[n] = (struct zvfs_pollfd){.fd = fd_a, .events = ZVFS_POLLIN};
	}
	fds[last] = (struct zvfs_pollfd){.fd = fd_b, .events = ZVFS_POLLIN};

	close_later(fd_b, CLOSE_LATER_DELAY);
	start = k_uptime_ticks();
	res = zvfs_poll(fds, CONFIG_ZVFS_POLL_MAX, POLL_TIMEOUT_MS);
	elapsed = k_uptime_ticks() - start;
	(void)k_work_flush_delayable(&close_later_work, &sync);

	zassert_equal(res, 1);
	zassert_true(elapsed < (int64_t)k_ms_to_ticks_ceil64(POLL_TIMEOUT_MS),
		     "poll() returned after %lld ticks", (long long)elapsed);
	zassert_equal(prepare_calls, CONFIG_ZVFS_POLL_MAX);
	zassert_equal(close_later_res, 0);
	zassert_equal(fds[last].revents, ZVFS_POLLNVAL);

	for (int n = 0; n < last; n++) {
		zassert_equal(fds[n].revents, 0);
	}

	zassert_equal(zvfs_close(fd_a), 0);
}

ZTEST(fdtable, test_zvfs_poll_offload_does_not_hold)
{
	poll_reset();
	prepare_result = -EXDEV;
	offload_wait = true;

	int fd = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd >= 0, "fd < 0");

	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	start_poller(1, -1);
	zassert_equal(offload_calls, 1);

	zassert_equal(zvfs_close(fd), 0);

	int again = zvfs_reserve_fd();

	k_sem_give(&offload_sem);
	zassert_ok(k_thread_join(&fd_thread, FD_THREAD_JOIN_TIMEOUT));

	zassert_equal(again, fd, "poll() held the fd across the offloaded poll");
	zvfs_free_fd(again);
	zassert_equal(poller_res, 0);
}

static void poll_and_close(int fd, int nfds, int expected)
{
	poller_fds[0] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	poller_fds[1] = (struct zvfs_pollfd){.fd = fd, .events = ZVFS_POLLIN};
	zassert_equal(zvfs_poll(poller_fds, nfds, 0), expected);
	zassert_equal(zvfs_close(fd), 0);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "poll() kept its reference");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_poll_drops_references)
{
	poll_reset();
	zassert_ok(k_poll_signal_raise(&poll_sig[0], 0));

	poll_and_close(zvfs_alloc_fd(&poll_sig[0], &poll_vtable), 2, 2);
	zassert_equal(update_calls, 2);

	poll_reset();
	prepare_result = -EINVAL;
	poll_and_close(zvfs_alloc_fd(&poll_sig[0], &poll_vtable), 1, -1);
	zassert_equal(prepare_calls, 1);

	poll_reset();
	prepare_result = -EXDEV;
	poll_and_close(zvfs_alloc_fd(&poll_sig[0], &poll_vtable), 1, 0);
	zassert_equal(offload_calls, 1);
}

ZTEST(fdtable, test_zvfs_poll_duplicate_opened_during_prepare)
{
	struct zvfs_pollfd fds[3];

	poll_reset();
	zassert_ok(k_poll_signal_raise(&poll_sig[0], 0));

	int fd_x = zvfs_reserve_fd();
	int fd_y = zvfs_alloc_fd(&poll_sig[0], &poll_vtable);

	zassert_true(fd_x >= 0 && fd_y >= 0, "fd < 0");
	zvfs_free_fd(fd_x);

	open_in_prepare = true;
	opened_vtable = &poll_vtable;
	fds[0] = (struct zvfs_pollfd){.fd = fd_x, .events = ZVFS_POLLIN};
	fds[1] = (struct zvfs_pollfd){.fd = fd_y, .events = ZVFS_POLLIN};
	fds[2] = (struct zvfs_pollfd){.fd = fd_x, .events = ZVFS_POLLIN};

	zassert_equal(zvfs_poll(fds, 3, 0), 3);
	zassert_equal(opened_fd, fd_x, "fd_x was not opened during poll()");
	zassert_equal(fds[0].revents, ZVFS_POLLNVAL);
	zassert_equal(fds[1].revents, ZVFS_POLLIN, "fd_y read another entry's event");
	zassert_equal(fds[2].revents, ZVFS_POLLNVAL);
	zassert_equal(prepare_calls, 1, "fd_x was prepared");
	zassert_equal(update_calls, 1, "fd_x was updated");

	zassert_equal(zvfs_close(fd_x), 0);
	zassert_equal(zvfs_close(fd_y), 0);
}

ZTEST(fdtable, test_zvfs_poll_out_of_range)
{
	struct zvfs_pollfd pfd = {.fd = ZVFS_OPEN_SIZE, .events = ZVFS_POLLIN};

	poll_reset();

	zassert_equal(zvfs_poll(&pfd, 1, 0), 1);
	zassert_equal(pfd.revents, ZVFS_POLLNVAL);
	zassert_equal(prepare_calls, 0);
	zassert_equal(update_calls, 0);
}

ZTEST(fdtable, test_zvfs_poll_keeps_errno)
{
	struct zvfs_pollfd pfd = {.events = ZVFS_POLLIN};

	poll_reset();

	pfd.fd = zvfs_reserve_fd();
	zassert_true(pfd.fd >= 0, "fd < 0");

	errno = ENOENT;
	zassert_equal(zvfs_poll(&pfd, 1, 0), 1);
	zassert_equal(pfd.revents, ZVFS_POLLNVAL);
	zassert_equal(errno, ENOENT, "poll() returned events and set errno %d", errno);

	zvfs_free_fd(pfd.fd);
}

ZTEST(fdtable, test_zvfs_fd_lock_live)
{
	const struct fd_op_vtable *vtable;
	const struct fd_op_vtable *ignored;
	struct k_mutex *lock = NULL;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &ignored, &lock), obj);

	ref = fd_get(fd);
	zassert_not_null(ref, "live fd not held");

	for (int i = 0; i < 2; i++) {
		got = NULL;
		vtable = NULL;
		zassert_equal(zvfs_fd_lock(ref, &got, &vtable), 0);
		zassert_equal_ptr(got, obj, "wrong obj");
		zassert_equal_ptr(vtable, &closing_vtable, "wrong vtable");
		zassert_equal_ptr(lock->owner, k_current_get(), "lock not taken");

		zvfs_fd_unlock(ref);
		zassert_is_null(lock->owner, "lock not released");
	}

	fd_put(fd, ref);
	zassert_equal(zvfs_close(fd), 0);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed after the put and close()");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_fd_lock_after_close)
{
	const struct fd_op_vtable *vtable = &fd_vtable;
	const struct fd_op_vtable *ignored;
	struct k_mutex *lock = NULL;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got = (void *)&fd_vtable;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &ignored, &lock), obj);

	ref = fd_get(fd);
	zassert_not_null(ref, "live fd not held");
	zassert_equal(zvfs_close(fd), 0);

	errno = 0;
	zassert_equal(zvfs_fd_lock(ref, &got, &vtable), -1);
	zassert_equal(errno, EBADF);
	zassert_equal_ptr(got, &fd_vtable, "failed call wrote obj");
	zassert_equal_ptr(vtable, &fd_vtable, "failed call wrote vtable");
	zassert_is_null(lock->owner, "failed call kept the lock");

	int other = zvfs_reserve_fd();

	zassert_true(other >= 0, "other < 0");
	zassert_not_equal(other, fd, "slot reused while held");
	zvfs_free_fd(other);

	fd_put(fd, ref);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed by the put");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_fd_lock_after_free)
{
	const struct fd_op_vtable *vtable = &fd_vtable;
	const struct fd_op_vtable *ignored;
	struct k_mutex *lock = NULL;
	struct zvfs_fd_ref *ref;
	void *obj = (void *)&closing_vtable;
	void *got = (void *)&fd_vtable;

	int fd = zvfs_alloc_fd(obj, &closing_vtable);

	zassert_true(fd >= 0, "fd < 0");
	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(fd, &ignored, &lock), obj);

	ref = fd_get(fd);
	zassert_not_null(ref, "live fd not held");
	zvfs_free_fd(fd);

	errno = 0;
	zassert_equal(zvfs_fd_lock(ref, &got, &vtable), -1);
	zassert_equal(errno, EBADF);
	zassert_equal_ptr(got, &fd_vtable, "failed call wrote obj");
	zassert_equal_ptr(vtable, &fd_vtable, "failed call wrote vtable");
	zassert_is_null(lock->owner, "failed call kept the lock");

	fd_put(fd, ref);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed by the put");
	zvfs_free_fd(again);
}

ZTEST(fdtable, test_zvfs_fd_lock_unfinalized)
{
	const struct fd_op_vtable *vtable = &closing_vtable;
	const struct fd_op_vtable *ignored;
	struct k_mutex *lock = NULL;
	struct zvfs_fd_ref *ref;
	void *got = (void *)&fd_vtable;

	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0, "fd < 0");
	zassert_is_null(zvfs_get_fd_obj_and_vtable(fd, &ignored, &lock));
	zassert_not_null(lock);

	ref = fd_get(fd);
	zassert_not_null(ref, "reserved fd not held");

	errno = 0;
	zassert_equal(zvfs_fd_lock(ref, &got, &vtable), -1);
	zassert_equal(errno, EBADF);
	zassert_equal_ptr(got, &fd_vtable, "failed call wrote obj");
	zassert_equal_ptr(vtable, &closing_vtable, "failed call wrote vtable");
	zassert_is_null(lock->owner, "failed call kept the lock");

	fd_put(fd, ref);
	zvfs_free_fd(fd);

	int again = zvfs_reserve_fd();

	zassert_equal(again, fd, "slot not freed after the put and free");
	zvfs_free_fd(again);
}

ZTEST_SUITE(fdtable, NULL, NULL, fdtable_before, fdtable_after, NULL);
