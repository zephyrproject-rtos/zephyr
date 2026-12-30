/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/ztest.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/zvfs/eventfd.h>

#define ADD_SIZE_SUM (CONFIG_ZVFS_EVENTFD_ADD_SIZE_TEST_A + CONFIG_ZVFS_EVENTFD_ADD_SIZE_TEST_B)

#ifdef CONFIG_ZVFS_EVENTFD_IGNORE_MIN
#define EXPECTED_EVENTFD_SIZE CONFIG_ZVFS_EVENTFD_MAX
#else
#define EXPECTED_EVENTFD_SIZE MAX(CONFIG_ZVFS_EVENTFD_MAX, ADD_SIZE_SUM)
#endif

BUILD_ASSERT(ZVFS_EVENTFD_SIZE == EXPECTED_EVENTFD_SIZE,
	     "ZVFS_EVENTFD_SIZE does not match the expected eventfd count");

/* The eventfd count drives the size of the file descriptor table, so the table
 * must be large enough to hold exactly the configured number of eventfds.
 */
ZTEST(zvfs_eventfd_size, test_eventfd_size_matches_kconfig)
{
	zassert_equal(ZVFS_EVENTFD_SIZE, EXPECTED_EVENTFD_SIZE,
		      "Unexpected ZVFS_EVENTFD_SIZE: %d", ZVFS_EVENTFD_SIZE);
}

ZTEST(zvfs_eventfd_size, test_eventfd_exhaustion)
{
	int fds[ZVFS_EVENTFD_SIZE];
	int extra;

	/* All eventfd slots should be allocatable. */
	for (int i = 0; i < ZVFS_EVENTFD_SIZE; i++) {
		fds[i] = zvfs_eventfd(0, ZVFS_EFD_NONBLOCK);
		zassert_true(fds[i] >= 0, "Failed to allocate eventfd %d (errno %d)", i, errno);
	}

	/* The next allocation must fail once all eventfds are in use. */
	errno = 0;
	extra = zvfs_eventfd(0, ZVFS_EFD_NONBLOCK);
	zassert_equal(extra, -1, "Allocated more eventfds than configured");
	zassert_equal(errno, ENOMEM, "Unexpected errno: %d", errno);

	for (int i = 0; i < ZVFS_EVENTFD_SIZE; i++) {
		zassert_ok(zvfs_close(fds[i]), "Failed to close eventfd %d", i);
	}
}

ZTEST_SUITE(zvfs_eventfd_size, NULL, NULL, NULL, NULL, NULL);

#define READER_JOIN_TIMEOUT K_MSEC(100)

K_THREAD_STACK_DEFINE(reader_stack, CONFIG_ZTEST_STACK_SIZE + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread reader_thread;
static volatile bool reader_entered;
static volatile bool reader_done;
static int reader_res;
static int reader_errno;
static zvfs_eventfd_t reader_value;
static bool reader_started;
static bool fd_open_before[ZVFS_OPEN_SIZE];

enum reader_call {
	CALL_EVENTFD_READ,
	CALL_EVENTFD_WRITE,
	CALL_READ,
};

static void reader_cb(void *p1, void *p2, void *p3)
{
	int fd = POINTER_TO_INT(p1);

	ARG_UNUSED(p3);

	reader_entered = true;
	switch (POINTER_TO_INT(p2)) {
	case CALL_EVENTFD_WRITE:
		reader_res = zvfs_eventfd_write(fd, 1);
		break;
	case CALL_READ:
		reader_res = zvfs_read(fd, &reader_value, sizeof(reader_value), NULL);
		break;
	default:
		reader_res = zvfs_eventfd_read(fd, &reader_value);
		break;
	}
	reader_errno = errno;
	reader_done = true;
}

static void start_reader(int fd, enum reader_call call, int prio_offset)
{
	reader_entered = false;
	reader_done = false;
	reader_value = 0;
	reader_started = true;

	(void)k_thread_create(&reader_thread, reader_stack, K_THREAD_STACK_SIZEOF(reader_stack),
			      reader_cb, INT_TO_POINTER(fd), INT_TO_POINTER(call), NULL,
			      k_thread_priority_get(k_current_get()) + prio_offset, 0, K_NO_WAIT);
}

static bool fd_is_open(int fd, struct k_mutex **lock)
{
	const struct fd_op_vtable *vtable;

	errno = 0;

	return (zvfs_get_fd_obj_and_vtable(fd, &vtable, lock) != NULL) || (errno == 0);
}

static void before(void *fixture)
{
	struct k_mutex *lock;

	ARG_UNUSED(fixture);

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		fd_open_before[fd] = fd_is_open(fd, &lock);
	}

	if (arch_num_cpus() > 1) {
		ztest_test_skip();
	}
}

static void after(void *fixture)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	void *obj;

	ARG_UNUSED(fixture);

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		if (!fd_open_before[fd] && fd_is_open(fd, &lock) && (lock->owner == NULL)) {
			if (zvfs_close(fd) != 0) {
				TC_PRINT("%s: close(%d) failed, errno %d\n", __func__, fd, errno);
			}
		}
	}

	if (reader_started && (k_thread_join(&reader_thread, READER_JOIN_TIMEOUT) != 0)) {
		k_thread_abort(&reader_thread);
	}
	reader_started = false;

	for (int fd = 0; fd < ZVFS_OPEN_SIZE; fd++) {
		if (fd_open_before[fd] || !fd_is_open(fd, &lock)) {
			continue;
		}

		obj = zvfs_get_fd_obj_and_vtable(fd, &vtable, NULL);
		if (obj != NULL) {
			if (vtable->close(obj) != 0) {
				TC_PRINT("%s: close of fd %d failed, errno %d\n", __func__, fd,
					 errno);
			}
		}

		while (fd_is_open(fd, &lock)) {
			zvfs_free_fd(fd);
		}
	}
}

static void eventfd_call_queued_during_close(enum reader_call call)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	zvfs_eventfd_t value;

	int fd = zvfs_eventfd(1, 0);

	zassert_true(fd >= 0, "fd < 0");

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock));
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	start_reader(fd, call, -1);
	k_yield();
	zassert_true(reader_entered, "caller did not run");
	zassert_false(reader_done, "caller did not block on the entry lock");

	zassert_ok(zvfs_close(fd));

	int other = zvfs_eventfd(5, 0);

	zassert_true(other >= 0, "other < 0");
	zassert_not_equal(other, fd, "slot reused while a call waits on its lock");

	k_mutex_unlock(lock);
	zassert_ok(k_thread_join(&reader_thread, K_FOREVER));

	zassert_equal(reader_res, -1);
	zassert_equal(reader_errno, EBADF);
	zassert_ok(zvfs_eventfd_read(other, &value));
	zassert_equal(value, 5, "the new eventfd was used");
	zassert_ok(zvfs_close(other));
}

ZTEST(zvfs_eventfd_close, test_eventfd_read_queued_during_close)
{
	eventfd_call_queued_during_close(CALL_EVENTFD_READ);
}

ZTEST(zvfs_eventfd_close, test_eventfd_write_queued_during_close)
{
	eventfd_call_queued_during_close(CALL_EVENTFD_WRITE);
}

static int other_type_close(void *obj)
{
	ARG_UNUSED(obj);

	return 0;
}

static const struct fd_op_vtable other_type_vtable = {
	.close = other_type_close,
};

static void eventfd_call_on_other_type(enum reader_call call)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	bool returned;

	int fd = zvfs_alloc_fd((void *)&other_type_vtable, &other_type_vtable);

	zassert_true(fd >= 0, "fd < 0");

	zassert_not_null(zvfs_get_fd_obj_and_vtable(fd, &vtable, &lock));
	zassert_ok(k_mutex_lock(lock, K_FOREVER));

	start_reader(fd, call, -1);
	k_yield();
	returned = reader_done;

	zassert_ok(k_mutex_unlock(lock));
	zassert_ok(k_thread_join(&reader_thread, READER_JOIN_TIMEOUT));

	zassert_true(returned, "the call waited for the lock of an fd that is no eventfd");
	zassert_equal(reader_res, -1);
	zassert_equal(reader_errno, EBADF);
	zassert_ok(zvfs_close(fd));
}

ZTEST(zvfs_eventfd_close, test_eventfd_read_other_type_does_not_wait)
{
	eventfd_call_on_other_type(CALL_EVENTFD_READ);
}

ZTEST(zvfs_eventfd_close, test_eventfd_write_other_type_does_not_wait)
{
	eventfd_call_on_other_type(CALL_EVENTFD_WRITE);
}

static void reader_woken_by_close(bool posix_read)
{
	zvfs_eventfd_t value;

	int fd = zvfs_eventfd(0, 0);

	zassert_true(fd >= 0, "fd < 0");

	void *obj = zvfs_get_fd_obj(fd, NULL, 0);

	start_reader(fd, posix_read ? CALL_READ : CALL_EVENTFD_READ, 1);
	k_msleep(10);
	zassert_true(reader_entered, "reader did not run");
	zassert_false(reader_done, "reader did not block");

	zassert_ok(zvfs_close(fd));

	int other = zvfs_eventfd(0, 0);

	zassert_true(other >= 0, "other < 0");
	zassert_equal_ptr(zvfs_get_fd_obj(other, NULL, 0), obj, "eventfd object not reused");
	zassert_ok(zvfs_eventfd_write(other, 1));

	zassert_ok(k_thread_join(&reader_thread, READER_JOIN_TIMEOUT));

	zassert_equal(reader_res, -1, "woken reader read the new eventfd");
	zassert_equal(reader_errno, EBADF);
	zassert_ok(zvfs_eventfd_read(other, &value));
	zassert_equal(value, 1);
	zassert_ok(zvfs_close(other));
}

ZTEST(zvfs_eventfd_close, test_eventfd_read_woken_by_close)
{
	reader_woken_by_close(false);
}

ZTEST(zvfs_eventfd_close, test_read_woken_by_close)
{
	reader_woken_by_close(true);
}

ZTEST_SUITE(zvfs_eventfd_close, NULL, NULL, before, after, NULL);
