/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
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

static int dup2_obj_old;
static int dup2_obj_new;
static int dup2_close_calls;

static int dup2_close_fail(void *obj)
{
	ARG_UNUSED(obj);

	dup2_close_calls++;
	errno = EIO;
	return -1;
}

static const struct fd_op_vtable dup2_failing_close_vtable = {
	.close = dup2_close_fail,
};

/* newfd refers to what oldfd does */
static void zvfs_dup2_expect_shared(int newfd)
{
	const struct fd_op_vtable *vtable = NULL;

	zassert_equal_ptr(zvfs_get_fd_obj_and_vtable(newfd, &vtable, NULL), &dup2_obj_old);
	zassert_equal_ptr(vtable, &fd_vtable);
}

static void zvfs_dup2_unused(int oldfd)
{
	int newfd = zvfs_reserve_fd();

	zassert_true(newfd >= 0);
	zvfs_free_fd(newfd);

	zassert_equal(zvfs_dup2(oldfd, newfd), newfd);
	zvfs_dup2_expect_shared(newfd);
	zvfs_free_fd(newfd);
}

/* the close of the descriptor dup2() replaces fails, and released it all the same */
static void zvfs_dup2_close_fails(int oldfd)
{
	int newfd = zvfs_alloc_fd(&dup2_obj_new, &dup2_failing_close_vtable);

	zassert_true(newfd >= 0);
	dup2_close_calls = 0;

	zassert_equal(zvfs_dup2(oldfd, newfd), newfd);
	zassert_equal(dup2_close_calls, 1);
	zvfs_dup2_expect_shared(newfd);
	zvfs_free_fd(newfd);
}

static void zvfs_dup2_bad_descriptors(int oldfd)
{
	int fd = zvfs_reserve_fd();

	zassert_true(fd >= 0);
	zvfs_free_fd(fd);

	errno = 0;
	zassert_equal(zvfs_dup2(fd, oldfd), -1);
	zassert_equal(errno, EBADF);

	errno = 0;
	zassert_equal(zvfs_dup2(oldfd, -1), -1);
	zassert_equal(errno, EBADF);

	zassert_equal(zvfs_dup2(oldfd, oldfd), oldfd);
}

ZTEST(fdtable, test_zvfs_dup2)
{
	int oldfd = zvfs_alloc_fd(&dup2_obj_old, &fd_vtable);

	zassert_true(oldfd >= 0);

	zvfs_dup2_unused(oldfd);
	zvfs_dup2_close_fails(oldfd);
	zvfs_dup2_bad_descriptors(oldfd);

	zvfs_free_fd(oldfd);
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

ZTEST_SUITE(fdtable, NULL, NULL, NULL, NULL, NULL);
